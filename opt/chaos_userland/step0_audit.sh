#!/usr/bin/env bash
# Step 0: Daily-use userland simpleperf profiling & candidate .so ABI audit.
set -euo pipefail

ADB_BIN="${ADB:-/mnt/c/WINDOWS/system32/adb.exe}"
ADB_CMD=("$ADB_BIN")
[ -n "${ADB_SERIAL:-}" ] && ADB_CMD+=(-s "$ADB_SERIAL")
adb_run() { "${ADB_CMD[@]}" "$@" < /dev/null; }
OUT="${USERLAND_OUT:-/home/lily/k618/userland_build}"
STOCK_DIR="$OUT/stock_libs"
LLVM_BIN="${LLVM_BIN:-/usr/lib/llvm-22/bin}"
DUR="${1:-20}"

mkdir -p "$STOCK_DIR"

if ! adb_run get-state >/dev/null 2>&1; then
  echo "[step0] ERROR: no ADB device connected." >&2
  exit 1
fi

echo "[step0] 1/3 Recording ${DUR}s system-wide userland profile (simpleperf)..."
adb_run shell "su -c '
rm -f /data/local/tmp/sp_userland.data
simpleperf record -a -e cpu-cycles:u -f 1000 --duration $DUR -o /data/local/tmp/sp_userland.data 2>&1 | tail -n 5
echo === TOP 25 USERLAND DSOs ===
simpleperf report -i /data/local/tmp/sp_userland.data --sort dso --percentage 2>/dev/null | head -n 35
echo === TOP 25 USERLAND SYMBOLS ===
simpleperf report -i /data/local/tmp/sp_userland.data --sort dso,symbol --percentage 2>/dev/null | head -n 35
rm -f /data/local/tmp/sp_userland.data
'" 2>&1 | tr -d '\r' | tee "$OUT/step0_flame.txt"

echo "[step0] 2/3 Locating & pulling candidate daily-use shared libraries..."
CANDIDATES=(
  libsqlite.so
  libjpeg.so
  libpng.so
  libwebp.so
  libexpat.so
  libfreetype.so
  libharfbuzz_ng.so
  libpcre2.so
  libcrypto.so
  libssl.so
  libz.so
  libzstd.so
)

MANIFEST="$OUT/stock_manifest.txt"
: > "$MANIFEST"

for lib in "${CANDIDATES[@]}"; do
  dev_path=$(adb_run shell "su -c '
    for p in /system/lib64/$lib /system_ext/lib64/$lib /apex/*/lib64/$lib /vendor/lib64/$lib; do
      [ -f \"\$p\" ] && [ ! -L \"\$p\" ] && echo \"\$p\" && break
    done
  '" 2>/dev/null | tr -d '\r' | head -n 1)
  if [ -z "$dev_path" ]; then
    echo "  [MISS] $lib"
    continue
  fi
  echo "$lib|$dev_path" >> "$MANIFEST"
  adb_run shell "su -c 'cp \"$dev_path\" /data/local/tmp/_pull_$lib && chmod 0644 /data/local/tmp/_pull_$lib'" >/dev/null 2>&1
  adb_run pull "/data/local/tmp/_pull_$lib" "D:/_pull_$lib" >/dev/null 2>&1 || true
  adb_run shell "su -c 'rm -f /data/local/tmp/_pull_$lib'" >/dev/null 2>&1
  if [ -f "/mnt/d/_pull_$lib" ]; then
    mv -f "/mnt/d/_pull_$lib" "$STOCK_DIR/$lib"
  fi
done

echo "[step0] 3/3 Running automated ABI & ISA audit on pulled libraries..."
python3 - "$MANIFEST" "$STOCK_DIR" "$LLVM_BIN" << 'PY' | tee "$OUT/step0_audit.txt"
import re, subprocess, sys
from pathlib import Path

manifest = Path(sys.argv[1]).read_text().splitlines()
stock_dir = Path(sys.argv[2])
llvm_bin = Path(sys.argv[3])
nm = str(llvm_bin / "llvm-nm")
readelf = str(llvm_bin / "llvm-readelf")
objdump = str(llvm_bin / "llvm-objdump")

print(f"{'Library':<20} {'Size':>8} {'Exps':>5} {'Priv':>4} {'Reloc':>5} {'APEX':>4} {'ISA(lse/crc/dot/i8/cry)':<24} Path")
print("-" * 115)
for line in manifest:
    lib, dev_path = line.split("|", 1)
    p = stock_dir / lib
    if not p.exists():
        continue
    sz = p.stat().st_size
    nm_out = subprocess.check_output([nm, "-D", "--defined-only", str(p)], text=True)
    exps = [l.split()[2] for l in nm_out.splitlines() if len(l.split()) >= 3 and l.split()[1] in ("T", "W", "D", "B", "R", "V")]
    priv = [s for s in exps if re.search(r"^(android_|oplus_|qti_|_Z.*android|_Z.*oplus)", s)]
    sec = subprocess.check_output([readelf, "-S", str(p)], text=True)
    has_rel = "yes" if ".rela.text" in sec else "no"
    is_apex = "yes" if dev_path.startswith("/apex/") else "no"
    dis = subprocess.check_output([objdump, "-d", str(p)], text=True)
    lse = len(re.findall(r"\b(?:ldadd|swp|cas|ldclr|ldset)[a-z]*\b", dis))
    crc = len(re.findall(r"\bcrc32[a-z]*\b", dis))
    dot = len(re.findall(r"\b[us]dot\b", dis))
    i8m = len(re.findall(r"\b[us]mmla\b", dis))
    cry = len(re.findall(r"\b(?:aes[de]|pmull|sha256|sha512|sha3)\w*\b", dis))
    isa = f"{lse}/{crc}/{dot}/{i8m}/{cry}"
    print(f"{lib:<20} {sz:>7}B {len(exps):>5} {len(priv):>4} {has_rel:>5} {is_apex:>4} {isa:<24} {dev_path}")
PY
