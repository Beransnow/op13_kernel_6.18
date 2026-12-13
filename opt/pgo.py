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

C = os.path.abspath(sys.argv[1])
PROFILE = os.environ.get("OP13_PGO_PROFILE", "")
MARK = "# op13 fork: PGO profile use (opt/pgo.py)"


def clang_ok(*flags):
    r = subprocess.run(["clang", "--target=aarch64-linux-gnu", "-x", "c", "-c",
                        "-", "-o", os.devnull, *flags],
                       input=b"int f(int a) { return a + 1; }\n",
                       capture_output=True)
    return r.returncode == 0


def lld_ok(flag):
    try:
        out = subprocess.run(["ld.lld", "--help"], capture_output=True, text=True)
    except FileNotFoundError:
        return False
    return flag in (out.stdout + out.stderr)


def main():
    if os.environ.get("OP13_PGO", "off") != "use":
        print("pgo: OP13_PGO != use, nothing to do")
        return
    if not PROFILE or not os.path.isfile(PROFILE) or os.path.getsize(PROFILE) == 0:
        sys.exit("pgo: OP13_PGO=use but OP13_PGO_PROFILE '%s' is missing or empty" % PROFILE)

    cflags = ["-fprofile-use=" + PROFILE,
              "-Wno-profile-instr-out-of-date",
              "-Wno-profile-instr-unprofiled"]
    dropped = [f for f in cflags if not clang_ok(*cflags[:cflags.index(f) + 1])]
    if dropped:
        sys.exit("pgo: clang rejects %s" % " ".join(dropped))
    if clang_ok(*cflags, "-fsplit-machine-functions"):
        cflags.append("-fsplit-machine-functions")
        print("pgo: -fsplit-machine-functions: accepted by clang")
    else:
        print("pgo: -fsplit-machine-functions: not accepted by clang, left out")

    ldflags = []
    if lld_ok("split-machine-functions"):
        # the split itself happens in the LTO backend; harmless without LTO
        ldflags.append("-plugin-opt=-split-machine-functions")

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
