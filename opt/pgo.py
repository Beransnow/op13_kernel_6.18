#!/usr/bin/env python3
"""opt/pgo.py <src/common> -- Clang instrumented PGO, profile-use side.

Runs from tools/prep_common.sh after tools/perf_tune.py and opt/thinlto.py when
OP13_PGO=use (the workflow's pgo input). It adds the -fprofile-use flags to the
kernel's own KBUILD_CFLAGS and KBUILD_LDFLAGS only: the block sits inside
"ifndef KBUILD_EXTMOD", so the vendor modules built with M= never see them.

The profile is checked up front (-fprofile-use= on a missing file is a build
error much later) and each extra flag is probed with the compiler/linker that
is actually on PATH, so an option the toolchain does not know is left out
instead of failing the build with -Werror=unused-command-line-argument.
"""
import os
import subprocess
import sys
import tempfile

C = os.path.abspath(sys.argv[1])
PROFILE = os.environ.get("OP13_PGO_PROFILE", "")
MARK = "# op13 fork: PGO profile use (opt/pgo.py)"


def clang_ok(*flags):
    r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-x", "c", "-c",
                        "-", "-o", os.devnull, *flags],
                       input=b"int f(int a) { return a + 1; }\n",
                       capture_output=True)
    return r.returncode == 0


def lld_lto_flag_ok(flag_args):
    """Probe an LTO backend option by doing the real thing.

    Compile a tiny ThinLTO bitcode object with clang and relink it with
    "ld.lld -r <flag_args>". "ld.lld --help" only lists driver options, never
    the LLVM backend options forwarded through -mllvm/-plugin-opt, so grepping
    it always reported "no" for -split-machine-functions and the kernel link
    silently lost the cold block splitting.
    """
    with tempfile.TemporaryDirectory(prefix="pgo-probe-") as tmp:
        c_src = os.path.join(tmp, "probe.c")
        obj = os.path.join(tmp, "probe.o")
        out = os.path.join(tmp, "probe.split.o")
        with open(c_src, "w") as f:
            f.write("int pgo_probe(int x) { if (x > 0) return x + 1; return x - 1; }\n")
        r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-O2",
                            "-flto=thin", "-x", "c", "-c", c_src, "-o", obj],
                           capture_output=True, text=True)
        if r.returncode != 0:
            return False
        r = subprocess.run(["ld.lld", "-m", "aarch64linux", "-r", *flag_args,
                            obj, "-o", out], capture_output=True, text=True)
    if r.returncode != 0:
        return False
    err = (r.stdout + r.stderr).lower()
    return not any(w in err for w in ("unknown", "unsupported", "error:"))


def main():
    if os.environ.get("OP13_PGO", "off") != "use":
        print("pgo: OP13_PGO != use, nothing to do")
        return
    if not PROFILE or not os.path.isfile(PROFILE) or os.path.getsize(PROFILE) == 0:
        sys.exit("pgo: OP13_PGO=use but OP13_PGO_PROFILE '%s' is missing or empty" % PROFILE)

    # Value profiling (indirect call targets + memop sizes) is enabled by
    # default to match scripts/Makefile.pgo; set OP13_PGO_DISABLE_VP=1 only
    # when reusing an older pre-VP profdata built with -disable-vp=true.
    # -no-pgo-warn-mismatch: a handful of functions (arch_bpf_stack_walk,
    # __efi_soft_reserve_enabled here) have a CFG hash different from the
    # instrumented image, which the backend turns into a hard error through
    # -Werror,-Wbackend-plugin "function control flow change detected". Their
    # profile counts are zero anyway, so discarding them costs nothing; the
    # rest of the profile still applies.
    cflags = ["-mllvm", "-no-pgo-warn-mismatch",
              "-fprofile-use=" + PROFILE,
              "-Wno-profile-instr-out-of-date",
              "-Wno-profile-instr-unprofiled"]
    if os.environ.get("OP13_PGO_DISABLE_VP", "0") == "1":
        cflags = ["-mllvm", "-disable-vp=true"] + cflags
        print("pgo: value profiling disabled via OP13_PGO_DISABLE_VP=1")
    else:
        print("pgo: value profiling enabled (indirect call promotion + memop specialization)")
    if not clang_ok(*cflags):
        sys.exit("pgo: clang rejects the profile-use flags: %s" % " ".join(cflags))
    if clang_ok(*cflags, "-fsplit-machine-functions"):
        cflags.append("-fsplit-machine-functions")
        print("pgo: -fsplit-machine-functions: accepted by clang")
    else:
        print("pgo: -fsplit-machine-functions: not accepted by clang, left out")

    # The mismatch check runs again in the ThinLTO backend, so silence it there
    # too, where the code is actually generated.
    ldflags = ["-mllvm -no-pgo-warn-mismatch"]
    # Explicit call-graph function ordering (cdsort) from PGO edge weights.
    r_help = subprocess.run(["ld.lld", "--help"], capture_output=True, text=True)
    if r_help.returncode == 0 and "--call-graph-profile-sort" in r_help.stdout:
        ldflags.append("--call-graph-profile-sort=cdsort")
        print("pgo: ld.lld --call-graph-profile-sort=cdsort: enabled")
    # The split itself happens in the LTO backend, so the option has to reach
    # ld.lld; both spellings are equivalent in LLVM 22, prefer the -mllvm one
    # the rest of the fork's LTO flags use.
    for flag_args in (["-mllvm", "-split-machine-functions"],
                      ["-plugin-opt=-split-machine-functions"]):
        if lld_lto_flag_ok(flag_args):
            ldflags.append(" ".join(flag_args))
            print("pgo: LTO backend split-machine-functions: accepted as '%s'"
                  % " ".join(flag_args))
            break
    else:
        print("pgo: LTO backend split-machine-functions: not accepted, left out")

    rel = "Makefile"
    t = open(os.path.join(C, rel), encoding="utf-8", errors="surrogateescape").read()
    if MARK in t:
        print("pgo: Makefile already carries the profile-use flags")
        return
    block = (MARK + "\n"
             "ifndef KBUILD_EXTMOD\n"
             "KBUILD_CFLAGS += " + " ".join(cflags) + "\n"
             + ("KBUILD_LDFLAGS += " + " ".join(ldflags) + "\n" if ldflags else "")
             + "endif\n")
    if not t.endswith("\n"):
        t += "\n"
    with open(os.path.join(C, rel), "w", encoding="utf-8",
              errors="surrogateescape", newline="") as f:
        f.write(t + "\n" + block)
    print("pgo: profile-use flags added for %s%s" %
          (PROFILE, " (+ LTO function splitting)" if ldflags else ""))


main()
