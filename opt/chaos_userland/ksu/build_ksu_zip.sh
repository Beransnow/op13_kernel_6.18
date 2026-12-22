#!/usr/bin/env bash
# Package verified Oryon-1 native libraries into chaos-userland-ksu.zip.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT="${USERLAND_OUT:-/home/lily/k618/userland_build}"
STOCK_DIR="$OUT/stock_libs"
BUILT_DIR="$OUT/out_libs"
ZIP_OUT="${ZIP_OUT:-$OUT/chaos-userland-ksu.zip}"

STAGE="$OUT/ksu_stage"
rm -rf "$STAGE"
mkdir -p "$STAGE/system/lib64"
cp "$DIR/ksu/module.prop" "$DIR/ksu/customize.sh" "$STAGE/"

count=0
shopt -s nullglob
for built in "$BUILT_DIR"/*.so; do
  name=$(basename "$built")
  if [ "$name" = "libpng.so" ]; then
    echo "[pkg] ERROR: libpng.so is forbidden (static copy inside libandroidfw.so)" >&2
    exit 1
  fi
  stock="$STOCK_DIR/$name"
  if [ ! -f "$stock" ]; then
    echo "[pkg] ERROR: missing stock reference for $name ($stock)" >&2
    exit 1
  fi
  python3 "$DIR/check_abi.py" "$stock" "$built"
  cp "$built" "$STAGE/system/lib64/$name"
  chmod 0644 "$STAGE/system/lib64/$name"
  count=$((count + 1))
done

if [ "$count" -eq 0 ]; then
  echo "[pkg] ERROR: no built .so found in $BUILT_DIR" >&2
  exit 1
fi

rm -f "$ZIP_OUT"
(cd "$STAGE" && zip -qr "$ZIP_OUT" .)
sha256sum "$ZIP_OUT"
echo "[pkg] OK ($count libs): $ZIP_OUT"
