#!/usr/bin/env python3
"""Clang IR-PGO / CS-PGO 注入（OP13_PGO=use|csgen；仅作用于内核，LTO 链接参数仅挂 vmlinux.o）。"""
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
VMLINUX_O_ANCHOR = "vmlinux-o-ld-args-$(CONFIG_BUILTIN_MODULE_RANGES)\t+= -Map=$@.map\n"


def clang_ok(*flags):
    return subprocess.run(
        ["clang", "--target=aarch64-linux-gnu", "-x", "c", "-c", "-", "-o", os.devnull, *flags],
        input=b"int f(int a) { return a + 1; }\n", capture_output=True,
    ).returncode == 0


def lld_lto_flag_ok(flag_args):
    with tempfile.TemporaryDirectory(prefix="pgo-probe-") as tmp:
        c_src, obj, out = (os.path.join(tmp, n) for n in ("probe.c", "probe.o", "probe.split.o"))
        with open(c_src, "w") as f:
            f.write("int pgo_probe(int x) { if (x > 0) return x + 1; return x - 1; }\n")
        if subprocess.run(["clang", "--target=aarch64-linux-gnu", "-O2", "-flto=thin", "-x", "c", "-c", c_src, "-o", obj],
                          capture_output=True, text=True).returncode != 0:
            return False
        r = subprocess.run(["ld.lld", "-m", "aarch64linux", "-r", *flag_args, obj, "-o", out],
                           capture_output=True, text=True)
    return r.returncode == 0 and not any(w in (r.stdout + r.stderr).lower() for w in ("unknown", "unsupported", "error:"))


def _rw(rel, text=None):
    p = os.path.join(C, rel)
    if text is None:
        with open(p, encoding="utf-8", errors="surrogateescape", newline="") as f:
            return f.read()
    with open(p, "w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(text)


def _patch_csgen(rel, old, new, what):
    t = _rw(rel)
    if new in t:
        print(f"pgo: csgen: {what} already patched")
        return
    if old not in t:
        sys.exit(f"pgo: csgen: {what} anchor not found in {rel}")
    _rw(rel, t.replace(old, new, 1))
    print(f"pgo: csgen: {what} patched")


def _profile_has_cs():
    exes = list(dict.fromkeys(p for p in (
        shutil.which("llvm-profdata"), shutil.which("llvm-profdata-22"), "/usr/lib/llvm-22/bin/llvm-profdata",
    ) if p and os.path.isfile(p)))
    last_err = ""
    for exe in exes:
        try:
            r = subprocess.run([exe, "show", "--showcs", PROFILE], capture_output=True, text=True)
        except OSError as e:
            last_err = f"{exe}: {e}"
            continue
        if r.returncode != 0:
            last_err = f"{exe}: rc={r.returncode} {(r.stderr or r.stdout).strip()[:200]}"
            continue
        m = re.search(r"^\s*Total functions:\s*(\d+)\s*$", r.stdout, re.M)
        if not m:
            last_err = f"{exe}: no 'Total functions' line in show --showcs output"
            continue
        n = int(m.group(1))
        print(f"pgo: CS-PGO probe: Total functions: {n} ({PROFILE})")
        if n > 0:
            print(f"pgo: CS-PGO data detected in {PROFILE} ({n} CS functions)")
            return True
        print("pgo: no CS-PGO data detected; using ordinary B1 IR PGO only")
        return False
    print(f"pgo: WARNING: could not probe CS-PGO data in {PROFILE} ({last_err or 'no llvm-profdata found'}); leaving CS LTO profile out")
    return False


def _wire_use_cs_profile_lto():
    if not _profile_has_cs():
        return
    cs_flag = "--lto-cs-profile-file=" + PROFILE
    if not lld_lto_flag_ok([cs_flag]):
        print(f"pgo: ld.lld rejected {cs_flag}; CS-PGO LTO profile left out")
        return
    flags = [cs_flag]
    for opt in ("--no-lto-pgo-warn-mismatch", "--no-fatal-warnings"):
        if lld_lto_flag_ok([opt]):
            flags.append(opt)
            print(f"pgo: ld.lld {opt}: accepted")
        else:
            print(f"pgo: ld.lld {opt}: not accepted, left out")

    csmark = "# op13 fork: profile-use Full LTO CS-PGO flags only for the vmlinux.o link (opt/pgo.py)\n"
    addition = csmark + "vmlinux-o-ld-args-y += " + " ".join(flags) + "\n"
    t = _rw("scripts/Makefile.vmlinux_o")
    if addition in t:
        print(f"pgo: CS-PGO LTO profile already wired for vmlinux.o: {PROFILE}")
        return
    if csmark in t:
        t, n = re.subn(re.escape(csmark) + r"vmlinux-o-ld-args-y \+= [^\n]*\n", addition, t)
        if n != 1:
            sys.exit(f"pgo: CS-PGO LTO profile: found {n} old blocks in scripts/Makefile.vmlinux_o")
        _rw("scripts/Makefile.vmlinux_o", t)
        print(f"pgo: CS-PGO LTO profile updated for vmlinux.o: {PROFILE}")
        return
    if VMLINUX_O_ANCHOR not in t:
        sys.exit("pgo: CS-PGO LTO profile detected but scripts/Makefile.vmlinux_o anchor not found")
    _rw("scripts/Makefile.vmlinux_o", t.replace(VMLINUX_O_ANCHOR, VMLINUX_O_ANCHOR + addition, 1))
    print(f"pgo: CS-PGO LTO profile enabled for vmlinux.o: {PROFILE}")


def csgen():
    if not PROFILE or not os.path.isfile(PROFILE) or os.path.getsize(PROFILE) == 0:
        sys.exit(f"pgo: OP13_PGO=csgen but OP13_PGO_PROFILE '{PROFILE}' is missing or empty")

    t = _rw("scripts/Makefile.pgo")
    new_line = (f"CFLAGS_PGO_CLANG := -fprofile-use={PROFILE} -fcs-profile-generate "
                "-fprofile-update=atomic -mllvm -vp-static-alloc=true "
                "-mllvm -vp-counters-per-site=0 -mllvm -no-pgo-warn-mismatch "
                "-Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled")
    lines = t.splitlines(True)
    hits = [i for i, line in enumerate(lines) if line.startswith("CFLAGS_PGO_CLANG")]
    if len(hits) != 1:
        sys.exit(f"pgo: csgen: expected one CFLAGS_PGO_CLANG line in scripts/Makefile.pgo, found {len(hits)}")
    i = hits[0]
    lines[i] = new_line + ("\r\n" if lines[i].endswith("\r\n") else "\n")
    new_t = "".join(lines)
    if new_t != t:
        _rw("scripts/Makefile.pgo", new_t)
        print("pgo: csgen: scripts/Makefile.pgo flags set")
    else:
        print("pgo: csgen: scripts/Makefile.pgo already carries CS-PGO flags")

    _patch_csgen("kernel/pgo/pgo.h",
                 "#define PGO_RAW_VERSION_IR\t(PGO_RAW_VERSION | (1ULL << 56))",
                 "#define PGO_RAW_VERSION_IR\t(PGO_RAW_VERSION | (1ULL << 56) | (1ULL << 57))",
                 "kernel/pgo/pgo.h raw version IR|CSIR mask")

    _FILT = "KBUILD_CFLAGS := $(filter-out $(CC_FLAGS_LTO),$(KBUILD_CFLAGS))"
    for rel, old, new, what in (
        ("kernel/pgo/Makefile", "PGO_PROFILE := n\n\nobj-y += instrument.o",
         f"PGO_PROFILE := n\n# op13 csgen: lld inserts CS-PGO at LTO link; keep the runtime itself out of LTO\n{_FILT}\n\nobj-y += instrument.o",
         "kernel/pgo/Makefile LTO exclusion"),
        ("arch/arm64/kvm/hyp/nvhe/Makefile", "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n",
         f"# Clang PGO: EL2 execution environment\nPGO_PROFILE := n\n# op13 csgen: lld inserts CS-PGO at LTO link; keep EL2 nVHE code out of LTO\n{_FILT}",
         "arch/arm64/kvm/hyp/nvhe/Makefile LTO exclusion"),
        ("arch/arm64/kvm/hyp/vhe/Makefile", "# Clang PGO: EL2 execution environment\nPGO_PROFILE := n",
         f"# Clang PGO: EL2 execution environment\nPGO_PROFILE := n\n# op13 csgen: lld inserts CS-PGO at LTO link; keep EL2 VHE code out of LTO\n{_FILT}",
         "arch/arm64/kvm/hyp/vhe/Makefile LTO exclusion"),
        ("arch/arm64/kernel/Makefile", "PGO_PROFILE_head.o := n\nPGO_PROFILE_idreg-override.o := n\nPGO_PROFILE_kaslr.o := n",
         "PGO_PROFILE_head.o := n\nPGO_PROFILE_idreg-override.o := n\nPGO_PROFILE_kaslr.o := n\n"
         "# op13 csgen: PGO opt-out objects remain LTO bitcode; remove LTO to avoid CS instrumentation\n"
         "CFLAGS_REMOVE_idreg-override.o += $(CC_FLAGS_LTO)\nCFLAGS_REMOVE_kaslr.o += $(CC_FLAGS_LTO)",
         "arch/arm64/kernel/Makefile per-object LTO exclusion"),
        ("arch/arm64/mm/Makefile", "# Clang PGO: KASAN init runs too early\nPGO_PROFILE_kasan_init.o := n",
         "# Clang PGO: KASAN init runs too early\nPGO_PROFILE_kasan_init.o := n\n"
         "# op13 csgen: PGO opt-out object remains LTO bitcode; remove LTO to avoid CS instrumentation\n"
         "CFLAGS_REMOVE_kasan_init.o += $(CC_FLAGS_LTO)",
         "arch/arm64/mm/Makefile per-object LTO exclusion"),
    ):
        _patch_csgen(rel, old, new, what)

    ldflags = ["--lto-cs-profile-generate", "-mllvm", "-no-pgo-warn-mismatch"]
    for opt in ("-instrprof-atomic-counter-update-all=true", "-vp-static-alloc=true", "-vp-counters-per-site=0"):
        flag_args = ["-mllvm", opt]
        if lld_lto_flag_ok(flag_args):
            ldflags += flag_args
            print(f"pgo: csgen: LTO option accepted: -mllvm {opt}")
        else:
            print(f"pgo: csgen: LTO option not accepted, left out: -mllvm {opt}")

    addition = ("# op13 fork: csgen Full LTO flags only for the vmlinux.o link (opt/pgo.py)\n"
                "vmlinux-o-ld-args-y += " + " ".join(ldflags) + "\n")
    _patch_csgen("scripts/Makefile.vmlinux_o", VMLINUX_O_ANCHOR, VMLINUX_O_ANCHOR + addition,
                 "scripts/Makefile.vmlinux_o vmlinux.o-only CS-PGO flags")

    # Remove legacy global-KBUILD_LDFLAGS csgen block if present
    mt = _rw("Makefile")
    idx = mt.find(CSGEN_MARK + "\n")
    if idx >= 0:
        ml = mt[idx:].splitlines(True)
        if (len(ml) < 4 or ml[1].strip() != "ifndef KBUILD_EXTMOD"
                or not ml[2].startswith("KBUILD_LDFLAGS += --lto-cs-profile-generate")
                or ml[3].strip() != "endif"):
            sys.exit("pgo: csgen: legacy Makefile csgen block has an unexpected shape")
        head = mt[:idx - 1] if mt[:idx].endswith("\n\n") else mt[:idx]
        _rw("Makefile", head + "".join(ml[4:]))
        print("pgo: csgen: removed legacy top-level Makefile csgen LDFLAGS block")


def main():
    mode = os.environ.get("OP13_PGO", "off")
    if mode == "csgen":
        return csgen()
    if mode != "use":
        print("pgo: OP13_PGO != use, nothing to do")
        return
    if not PROFILE or not os.path.isfile(PROFILE) or os.path.getsize(PROFILE) == 0:
        sys.exit(f"pgo: OP13_PGO=use but OP13_PGO_PROFILE '{PROFILE}' is missing or empty")

    cflags = ["-mllvm", "-no-pgo-warn-mismatch", "-fprofile-use=" + PROFILE,
              "-Wno-profile-instr-out-of-date", "-Wno-profile-instr-unprofiled"]
    if os.environ.get("OP13_PGO_DISABLE_VP", "0") == "1":
        cflags = ["-mllvm", "-disable-vp=true"] + cflags
        print("pgo: value profiling disabled via OP13_PGO_DISABLE_VP=1")
    else:
        print("pgo: value profiling enabled (indirect call promotion + memop specialization)")
    if not clang_ok(*cflags):
        sys.exit("pgo: clang rejects the profile-use flags: " + " ".join(cflags))
    if clang_ok(*cflags, "-fsplit-machine-functions"):
        cflags.append("-fsplit-machine-functions")
        print("pgo: -fsplit-machine-functions: accepted by clang")
    else:
        print("pgo: -fsplit-machine-functions: not accepted by clang, left out")

    ldflags = ["-mllvm -no-pgo-warn-mismatch"]
    r_help = subprocess.run(["ld.lld", "--help"], capture_output=True, text=True)
    if r_help.returncode == 0 and "--call-graph-profile-sort" in r_help.stdout:
        ldflags.append("--call-graph-profile-sort=cdsort")
        print("pgo: ld.lld --call-graph-profile-sort=cdsort: enabled")
    for flag_args in (["-mllvm", "-split-machine-functions"], ["-plugin-opt=-split-machine-functions"]):
        if lld_lto_flag_ok(flag_args):
            ldflags.append(" ".join(flag_args))
            print(f"pgo: LTO backend split-machine-functions: accepted as '{' '.join(flag_args)}'")
            break
    else:
        print("pgo: LTO backend split-machine-functions: not accepted, left out")
    if lld_lto_flag_ok(["-mllvm", "-enable-ext-tsp-block-placement=true"]):
        ldflags.append("-mllvm -enable-ext-tsp-block-placement=true")
        print("pgo: LTO backend ExtTSP block placement: enabled")

    _wire_use_cs_profile_lto()

    t = _rw("Makefile")
    if MARK in t:
        print("pgo: Makefile already carries the profile-use flags")
        return
    block = (f"{MARK}\nifndef KBUILD_EXTMOD\nKBUILD_CFLAGS += {' '.join(cflags)}\n"
             + (f"KBUILD_LDFLAGS += {' '.join(ldflags)}\n" if ldflags else "") + "endif\n")
    _rw("Makefile", (t if t.endswith("\n") else t + "\n") + "\n" + block)
    print(f"pgo: profile-use flags added for {PROFILE}{' (+ LTO function splitting)' if ldflags else ''}")


main()
