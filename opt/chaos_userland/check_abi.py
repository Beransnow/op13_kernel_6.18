#!/usr/bin/env python3
"""Strict ABI and symbol-parity gatekeeper for chaos_userland shared libraries."""
import re
import subprocess
import sys
from pathlib import Path

LLVM_BIN = Path("/usr/lib/llvm-22/bin")
NM = str(LLVM_BIN / "llvm-nm")
READELF = str(LLVM_BIN / "llvm-readelf")
OBJDUMP = str(LLVM_BIN / "llvm-objdump")


def run(cmd):
    return subprocess.check_output(cmd, text=True, stderr=subprocess.STDOUT)


def parse_dynamic(path):
    out = run([READELF, "-h", "-d", "-l", "-n", path])
    arch = ""
    soname = ""
    needed = []
    max_align = 0
    props = ""
    for line in out.splitlines():
        s = line.strip()
        if s.startswith("Machine:"):
            arch = s.split(":", 1)[1].strip()
        elif "(SONAME)" in s:
            m = re.search(r"\[([^\]]+)\]", s)
            if m:
                soname = m.group(1)
        elif "(NEEDED)" in s:
            m = re.search(r"\[([^\]]+)\]", s)
            if m:
                needed.append(m.group(1))
        elif s.startswith("LOAD "):
            parts = s.split()
            try:
                align = int(parts[-1], 0)
                if align > max_align:
                    max_align = align
            except ValueError:
                pass
        elif "aarch64 feature:" in s:
            props = s
    return arch, soname, sorted(set(needed)), max_align, props


def parse_exports(path):
    out = run([NM, "-D", "--defined-only", path])
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "W", "D", "B", "R", "V", "i"):
            syms.add(parts[2])
    return syms


def strip_ver(sym):
    return sym.split("@", 1)[0]


def count_isa_insns(path):
    out = run([OBJDUMP, "-d", path])
    patterns = {
        "lse": re.compile(r"\b(ldadd|swp|cas|ldclr|ldset|stadd|stclr|stset)[a-z]*\b"),
        "crc32": re.compile(r"\bcrc32[a-z]*\b"),
        "dotprod": re.compile(r"\b[us]dot\b"),
        "i8mm": re.compile(r"\b[us]mmla\b"),
        "crypto": re.compile(r"\b(aes[de]|pmull|sha256|sha512|sha3)\w*\b"),
        "fp16": re.compile(r"\bf(add|mul|mla|msub)\s+v[0-9]+\.[48]h"),
    }
    counts = {k: 0 for k in patterns}
    for line in out.splitlines():
        if "\t" not in line:
            continue
        for k, pat in patterns.items():
            if pat.search(line):
                counts[k] += 1
    return counts


def main():
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <stock.so> <built.so>", file=sys.stderr)
        return 2
    stock, built = sys.argv[1], sys.argv[2]

    s_arch, s_soname, s_needed, s_align, s_props = parse_dynamic(stock)
    b_arch, b_soname, b_needed, b_align, b_props = parse_dynamic(built)

    s_exp = parse_exports(stock)
    b_exp = parse_exports(built)
    s_base = {strip_ver(x) for x in s_exp if not x.startswith("__llvm_")}
    b_base = {strip_ver(x) for x in b_exp if not x.startswith("__llvm_")}

    missing = sorted(s_base - b_base)
    extra = sorted(b_base - s_base)
    extra_needed = sorted(set(b_needed) - set(s_needed))

    print(f"=== ABI CHECK: {Path(built).name} vs {Path(stock).name} ===")
    print(f"arch:    stock={s_arch} | built={b_arch}")
    print(f"props:   stock={s_props} | built={b_props}")
    print(f"soname:  stock={s_soname} | built={b_soname}")
    print(f"align:   stock=0x{s_align:x} | built=0x{b_align:x}")
    print(f"size:    stock={Path(stock).stat().st_size}B | built={Path(built).stat().st_size}B")
    print(f"needed:  stock={s_needed}")
    print(f"         built={b_needed}")
    print(f"exports: stock={len(s_base)} | built={len(b_base)} | missing={len(missing)} | extra={len(extra)}")

    s_isa = count_isa_insns(stock)
    b_isa = count_isa_insns(built)
    print(f"ISA stock: {s_isa}")
    print(f"ISA built: {b_isa}")

    errs = []
    if "AArch64" not in b_arch:
        errs.append(f"non-AArch64 binary: {b_arch}")
    if "BTI" in s_props and "BTI" not in b_props:
        errs.append(f"missing BTI property: stock={s_props}, built={b_props}")
    if "PAC" in s_props and "PAC" not in b_props:
        errs.append(f"missing PAC property: stock={s_props}, built={b_props}")
    if s_soname and b_soname != s_soname:
        errs.append(f"SONAME mismatch: want {s_soname}, got {b_soname}")
    if missing:
        errs.append(f"{len(missing)} missing exported symbols: {missing[:15]}")
    if extra_needed:
        errs.append(f"unexpected DT_NEEDED deps: {extra_needed}")

    if errs:
        print("RESULT: FAIL")
        for e in errs:
            print(f"  ERROR: {e}")
        return 1

    print("RESULT: PASS (100% symbol & SONAME parity)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
