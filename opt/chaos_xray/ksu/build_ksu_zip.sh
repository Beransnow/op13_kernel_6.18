#!/usr/bin/env bash
set -euo pipefail

DIR=$(cd "$(dirname "$0")" && pwd)
BUILD_OUT=${BUILD_OUT:-/home/lily/k618/chaos_build}
BIN=${BIN:-$BUILD_OUT/chaos-xray}
OUT_ZIP=${OUT_ZIP:-$BUILD_OUT/chaos-xray-ksu.zip}

[ -f "$BIN" ] || { echo "missing $BIN (run opt/chaos_xray/build.sh first)" >&2; exit 1; }

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/bin" "$STAGE/system/bin"
cp "$DIR/module.prop" "$STAGE/"
cp "$DIR/customize.sh" "$STAGE/"
cp "$BIN" "$STAGE/bin/chaos-xray"
ln -sf /data/adb/modules/chaos_xray/bin/chaos-xray "$STAGE/system/bin/chaos-xray"
chmod 755 "$STAGE/customize.sh" "$STAGE/bin/chaos-xray"

rm -f "$OUT_ZIP"
(cd "$STAGE" && zip -qr9y "$OUT_ZIP" .)
ls -lh "$OUT_ZIP"
sha256sum "$OUT_ZIP"
echo "[chaos-xray-ksu] OK: $OUT_ZIP"
