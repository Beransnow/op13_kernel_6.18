#!/usr/bin/env bash
# Build flashable KernelSU zip for Chaos sched_ext v5.5.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CHAOS_DIR=$(cd "$DIR/.." && pwd)
BUILD_OUT=${BUILD_OUT:-/home/dev/k618/chaos_build}
BIN="$BUILD_OUT/chaos"
ZIP_OUT="$BUILD_OUT/chaos-ksu.zip"
STAGE="$BUILD_OUT/ksu_stage"

if [ ! -x "$BIN" ]; then
	bash "$CHAOS_DIR/build.sh"
fi

rm -rf "$STAGE" "$ZIP_OUT"
mkdir -p "$STAGE/bin"
cp "$DIR/module.prop" "$DIR/customize.sh" "$DIR/service.sh" "$DIR/action.sh" "$DIR/uninstall.sh" "$STAGE/"
cp "$BIN" "$STAGE/bin/chaos"
chmod 755 "$STAGE/bin/chaos" "$STAGE/customize.sh" "$STAGE/service.sh" "$STAGE/action.sh" "$STAGE/uninstall.sh"

(cd "$STAGE" && python3 -c '
import os, zipfile, sys
out = sys.argv[1]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for root, dirs, files in os.walk("."):
        for f in sorted(files):
            p = os.path.join(root, f)
            arc = os.path.relpath(p, ".")
            zi = zipfile.ZipInfo(arc)
            zi.create_system = 3
            mode = 0o755 if (f.endswith(".sh") or arc == "bin/chaos") else 0o644
            zi.external_attr = mode << 16
            with open(p, "rb") as fh:
                z.writestr(zi, fh.read(), zipfile.ZIP_DEFLATED)
' "$ZIP_OUT")

rm -rf "$STAGE"
ls -lh "$ZIP_OUT"
echo "[chaos-ksu] OK: $ZIP_OUT"
