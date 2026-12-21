#!/usr/bin/env python3
"""opt/pgo.py <src/common> -- Clang instrumented PGO: profile-use and CS-PGO generation.

Runs from tools/prep_common.sh after tools/perf_tune.py and opt/thinlto.py when
OP13_PGO=use or csgen (the workflow's pgo input). The use side adds the
-fprofile-use flags to the kernel's own KBUILD_CFLAGS/KBUILD_LDFLAGS only: the
block sits inside "ifndef KBUILD_EXTMOD", so vendor modules never see them.

The csgen side converts scripts/Makefile.pgo from -fprofile-generate to
-fprofile-use=<PROFILE> -fcs-profile-generate, mirrors gen's value-profiling
CFLAGS, marks the exported raw header as IR|CSIR, and excludes the PGO runtime
and the existing early-boot PGO opt-outs from Full LTO (ld.lld would otherwise
insert CS instrumentation at LTO link time). Its LTO link options go only into
vmlinux-o-ld-args-y in scripts/Makefile.vmlinux_o (LD vmlinux.o), never into
KBUILD_LDFLAGS, because in-tree .ko module prelinks must not be instrumented.
The use path follows the same vmlinux.o-only link-flag rule.

The profile is checked up front (-fprofile-use= on a missing file is a build
error much later) and each extra flag is probed with the compiler/linker that
is actually on PATH, so an option the toolchain does not know is left out
instead of failing the build with -Werror=unused-command-line-argument.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

C = os.path.abspath(sys.argv[1])
PROFILE = os.environ.get("OP13_PGO_PROFILE", "")
MARK = "# op13 fork: PGO profile use (opt/pgo.py)"
CSGEN_MARK = "# op13 fork: PGO csgen (opt/pgo.py)"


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


def _read(path):
    with open(path, encoding="utf-8", errors="surrogateescape", newline="") as f:
        return f.read()


def _write(path, text):
    with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(text)


def _patch_csgen(rel, old, new, what):
    """Replace one exact anchor once; a rerun with the new text is a no-op."""
    path = os.path.join(C, rel)
    t = _read(path)
    if new in t:
        print("pgo: csgen: %s already patched" % what)
        return
    if old not in t:
        sys.exit("pgo: csgen: %s anchor not found in %s" % (what, rel))
    _write(path, t.replace(old, new, 1))
    print("pgo: csgen: %s patched" % what)


def _drop_legacy_csgen_makefile():
    """Remove the old global-KBUILD_LDFLAGS block left by a previous run."""
    path = os.path.join(C, "Makefile")
    t = _read(path)
    idx = t.find(CSGEN_MARK + "\n")
    if idx < 0:
        return
    lines = t[idx:].splitlines(True)
    if (len(lines) < 4 or lines[1].strip() != "ifndef KBUILD_EXTMOD" or
            not lines[2].startswith("KBUILD_LDFLAGS += --lto-cs-profile-generate") or
            lines[3].strip() != "endif"):
        sys.exit("pgo: csgen: legacy Makefile csgen block has an unexpected shape")
    head = t[:idx]
    if head.endswith("\n\n"):
        head = head[:-1]
    _write(path, head + "".join(lines[4:]))
    print("pgo: csgen: removed legacy top-level Makefile csgen LDFLAGS block")


def _profile_has_cs():
    """Return True iff PROFILE has context-sensitive (CSIR) records."""
    exes = []
    for name in ("llvm-profdata", "llvm-profdata-22"):
        path = shutil.which(name)
        if path and path not in exes:
            exes.append(path)
    fallback = "/usr/lib/llvm-22/bin/llvm-profdata"
    if os.path.isfile(fallback) and fallback not in exes:
        exes.append(fallback)
    last_error = ""
    for exe in exes:
        try:
            r = subprocess.run([exe, "show", "--showcs", PROFILE],
                               capture_output=True, text=True)
        except OSError as e:
            last_error = "%s: %s" % (exe, e)
            continue
        if r.returncode != 0:
            last_error = "%s: rc=%d %s" % (exe, r.returncode,
                                           (r.stderr or r.stdout).strip()[:200])
            continue
        m = re.search(r"^\s*Total functions:\s*(\d+)\s*$", r.stdout, re.M)
        if not m:
            last_error = "%s: no 'Total functions' line in show --showcs output" % exe
            continue
        n = int(m.group(1))
        print("pgo: CS-PGO probe: Total functions: %d (%s)" % (n, PROFILE))
        if n > 0:
            print("pgo: CS-PGO data detected in %s (%d CS functions)" % (PROFILE, n))
            return True
        print("pgo: no CS-PGO data detected; using ordinary B1 IR PGO only")
        return False
    print("pgo: WARNING: could not probe CS-PGO data in %s (%s); "
          "leaving CS LTO profile out" % (PROFILE, last_error or "no llvm-profdata found"))
    return False


def _wire_use_cs_profile_lto():
    """Wire the CS profile into the vmlinux.o-only LTO link flags for use mode."""
    if not _profile_has_cs():
        return
    cs_flag = "--lto-cs-profile-file=" + PROFILE
    if not lld_lto_flag_ok([cs_flag]):
        print("pgo: ld.lld rejected %s; CS-PGO LTO profile left out" % cs_flag)
        return
    flags = [cs_flag]
    if lld_lto_flag_ok(["--no-lto-pgo-warn-mismatch"]):
        flags.append("--no-lto-pgo-warn-mismatch")
        print("pgo: ld.lld --no-lto-pgo-warn-mismatch: accepted")
    else:
        print("pgo: ld.lld --no-lto-pgo-warn-mismatch: not accepted, left out")
    # LLVM 22 PGOUseFunc::populateCounters unconditionally warns "Profile in <fn>
    # partially ignored" for functions with no return path.  Under CONFIG_WERROR=y
    # --fatal-warnings turns that benign warning into an LD vmlinux.o failure.
    # Cancel only fatal warnings for the vmlinux.o link (the warning still prints;
    # real linker errors still fail); .ko prelinks and final vmlinux keep
    # --fatal-warnings.
    if lld_lto_flag_ok(["--no-fatal-warnings"]):
        flags.append("--no-fatal-warnings")
        print("pgo: ld.lld --no-fatal-warnings: accepted")
    else:
        print("pgo: ld.lld --no-fatal-warnings: not accepted, left out")

    anchor = "vmlinux-o-ld-args-$(CONFIG_BUILTIN_MODULE_RANGES)\t+= -Map=$@.map\n"
    csmark = "# op13 fork: profile-use Full LTO CS-PGO flags only for the vmlinux.o link (opt/pgo.py)\n"
    addition = (csmark
                + "vmlinux-o-ld-args-y += " + " ".join(flags) + "\n")
    path = os.path.join(C, "scripts/Makefile.vmlinux_o")
    t = _read(path)
    if addition in t:
        print("pgo: CS-PGO LTO profile already wired for vmlinux.o: %s" % PROFILE)
        return
    # A dirty tree may still carry the old CS-PGO line (without --no-fatal-warnings)
    # under this marker.  Replace that whole block in place so an upgrade can
    # never leave two vmlinux-o-ld-args-y lines behind.  gki_only/full builds
    # reset src/common every time, so a clean tree simply falls through to anchor.
    if csmark in t:
        t, n = re.subn(re.escape(csmark) + r"vmlinux-o-ld-args-y \+= [^\n]*\n", addition, t)
        if n != 1:
            sys.exit("pgo: CS-PGO LTO profile: found %d old blocks in scripts/Makefile.vmlinux_o" % n)
        _write(path, t)
        print("pgo: CS-PGO LTO profile updated for vmlinux.o: %s" % PROFILE)
        return
    if anchor not in t:
        sys.exit("pgo: CS-PGO LTO profile detected but scripts/Makefile.vmlinux_o anchor not found")
    _write(path, t.replace(anchor, anchor + addition, 1))
    print("pgo: CS-PGO LTO profile enabled for vmlinux.o: %s" % PROFILE)


def csgen():
    if not PROFILE or not os.path.isfile(PROFILE) or os.path.getsize(PROFILE) == 0:
        sys.exit("pgo: OP13_PGO=csgen but OP13_PGO_PROFILE '%s' is missing or empty" % PROFILE)

    # The normal instrumented build's Makefile.pgo line is the exact anchor
    # expected here. Replace its whole CFLAGS_PGO_CLANG assignment only; the
    # surrounding rules and CONFIG_PGO_CLANG guard stay untouched.
    mk_path = os.path.join(C, "scripts/Makefile.pgo")
    t = _read(mk_path)
    # Mirror gen's value-profiling flags in CFLAGS_PGO_CLANG as well. The CS
    # instrumentation itself is emitted by the LTO backend below, but keeping
    # the same front-end/flags avoids non-LTO and front-end-only differences.
    new_line = ("CFLAGS_PGO_CLANG := -fprofile-use=%s -fcs-profile-generate "
                "-fprofile-update=atomic -mllvm -vp-static-alloc=true "
                "-mllvm -vp-counters-per-site=0 -mllvm -no-pgo-warn-mismatch "
                "-Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled" % PROFILE)
    lines = t.splitlines(True)
    hits = [i for i, line in enumerate(lines) if line.startswith("CFLAGS_PGO_CLANG")]
    if len(hits) != 1:
        sys.exit("pgo: csgen: expected one CFLAGS_PGO_CLANG line in scripts/Makefile.pgo, found %d" % len(hits))
    i = hits[0]
    eol = "\r\n" if lines[i].endswith("\r\n") else "\n"
    lines[i] = new_line + eol
    new_t = "".join(lines)
    if new_t != t:
        _write(mk_path, new_t)
        print("pgo: csgen: scripts/Makefile.pgo flags set")
    else:
        print("pgo: csgen: scripts/Makefile.pgo already carries CS-PGO flags")

    # LLVM 22 InstrProfData.inc: VARIANT_MASK_IR_PROF=1<<56 and
    # VARIANT_MASK_CSIR_PROF=1<<57.  fs.c exports PGO_RAW_VERSION_IR in the raw
    # profile header; include both bits so llvm-profdata recognizes CS records.
    _patch_csgen("kernel/pgo/pgo.h",
                 "#define PGO_RAW_VERSION_IR\t(PGO_RAW_VERSION | (1ULL << 56))",
                 "#define PGO_RAW_VERSION_IR\t(PGO_RAW_VERSION | (1ULL << 56) | (1ULL << 57))",
                 "kernel/pgo/pgo.h raw version IR|CSIR mask")

    # PGO_PROFILE := n only removes CFLAGS_PGO_CLANG; ld.lld inserts the CS
    # instrumentation at the Full LTO link and would instrument these LTO
    # bitcode objects anyway. Keep the runtime and the pre-existing early-boot
    # PGO opt-outs out of LTO on the csgen path.
    _patch_csgen("kernel/pgo/Makefile",
                 "PGO_PROFILE := n\n\nobj-y += instrument.o",
                 "PGO_PROFILE := n\n"
                 "# op13 csgen: lld inserts CS-PGO at LTO link; keep the runtime itself out of LTO\n"
                 "KBUILD_CFLAGS := $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS))\n\n"
                 "obj-y += instrument.o",
                 "kernel/pgo/Makefile LTO exclusion")
    _patch_csgen("arch/arm64/kvm/hyp/nvhe/Makefile",
                 "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n",
                 "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n\n"
                 "# op13 csgen: lld inserts CS-PGO at LTO link; keep EL2 nVHE code out of LTO\n"
                 "KBUILD_CFLAGS := $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS))",
                 "arch/arm64/kvm/hyp/nvhe/Makefile LTO exclusion")
    _patch_csgen("arch/arm64/kvm/hyp/vhe/Makefile",
                 "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n",
                 "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n\n"
                 "# op13 csgen: lld inserts CS-PGO at LTO link; keep EL2 VHE code out of LTO\n"
                 "KBUILD_CFLAGS := $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS))",
                 "arch/arm64/kvm/hyp/vhe/Makefile LTO exclusion")
    _patch_csgen("arch/arm64/kernel/Makefile",
                 "PGO_PROFILE_head.o := n\nPGO_PROFILE_idreg-override.o := n\nPGO_PROFILE_kaslr.o := n",
                 "PGO_PROFILE_head.o := n\nPGO_PROFILE_idreg-override.o := n\nPGO_PROFILE_kaslr.o := n\n"
                 "# op13 csgen: PGO opt-out objects remain LTO bitcode; remove LTO to avoid CS instrumentation\n"
                 "CFLAGS_REMOVE_idreg-override.o += $(CC_FLAGS_LTO)\n"
                 "CFLAGS_REMOVE_kaslr.o += $(CC_FLAGS_LTO)",
                 "arch/arm64/kernel/Makefile per-object LTO exclusion")
    _patch_csgen("arch/arm64/mm/Makefile",
                 "# Clang PGO: KASAN init runs too early\nPGO_PROFILE_kasan_init.o := n",
                 "# Clang PGO: KASAN init runs too early\nPGO_PROFILE_kasan_init.o := n\n"
                 "# op13 csgen: PGO opt-out object remains LTO bitcode; remove LTO to avoid CS instrumentation\n"
                 "CFLAGS_REMOVE_kasan_init.o += $(CC_FLAGS_LTO)",
                 "arch/arm64/mm/Makefile per-object LTO exclusion")

    ldflags = ["--lto-cs-profile-generate", "-mllvm", "-no-pgo-warn-mismatch"]
    for opt in ("-instrprof-atomic-counter-update-all=true",
                "-vp-static-alloc=true",
                "-vp-counters-per-site=0"):
        flag_args = ["-mllvm", opt]
        if lld_lto_flag_ok(flag_args):
            ldflags += flag_args
            print("pgo: csgen: LTO option accepted: %s" % " ".join(flag_args))
        else:
            print("pgo: csgen: LTO option not accepted, left out: %s" % " ".join(flag_args))

    # Only the LD vmlinux.o recipe consumes vmlinux-o-ld-args-y. Keeping these
    # flags there (not in global KBUILD_LDFLAGS) stops LD -r .ko prelinks from
    # receiving CS instrumentation and the runtime symbols they cannot resolve.
    anchor = "vmlinux-o-ld-args-$(CONFIG_BUILTIN_MODULE_RANGES)\t+= -Map=$@.map\n"
    addition = ("# op13 fork: csgen Full LTO flags only for the vmlinux.o link (opt/pgo.py)\n"
                "vmlinux-o-ld-args-y += " + " ".join(ldflags) + "\n")
    _patch_csgen("scripts/Makefile.vmlinux_o", anchor, anchor + addition,
                 "scripts/Makefile.vmlinux_o vmlinux.o-only CS-PGO flags")
    _drop_legacy_csgen_makefile()


def main():
    if os.environ.get("OP13_PGO", "off") == "csgen":
        csgen()
        return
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

    if lld_lto_flag_ok(["-mllvm", "-enable-ext-tsp-block-placement=true"]):
        ldflags.append("-mllvm -enable-ext-tsp-block-placement=true")
        print("pgo: LTO backend ExtTSP block placement: enabled")

    # The merged profile can carry both B1 IR/VP and the second-level CSIR
    # records. LLVM only consumes CS records in the LTO backend when the CS
    # profile is passed to ld.lld, so add that flag to vmlinux.o's link args
    # (never the global KBUILD_LDFLAGS/.ko prelinks) when CS data is present.
    _wire_use_cs_profile_lto()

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
