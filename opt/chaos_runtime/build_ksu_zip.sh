#!/usr/bin/env bash
# Build flashable KernelSU zip for Chaos Runtime Tuner v1.2.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BUILD_OUT=${BUILD_OUT:-/home/lily/k618/chaos_build}
ZIP_OUT="$BUILD_OUT/chaos-runtime-ksu.zip"
STAGE="$BUILD_OUT/rt_ksu_stage"

rm -rf "$STAGE" "$ZIP_OUT"
mkdir -p "$STAGE"
cp "$DIR/module.prop" "$DIR/system.prop" "$DIR/customize.sh" "$DIR/service.sh" \
   "$DIR/action.sh" "$DIR/reopt_apps.sh" "$DIR/uninstall.sh" "$STAGE/"
chmod 755 "$STAGE/customize.sh" "$STAGE/service.sh" "$STAGE/action.sh" \
          "$STAGE/reopt_apps.sh" "$STAGE/uninstall.sh"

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
            mode = 0o755 if f.endswith(".sh") else 0o644
            zi.external_attr = mode << 16
            with open(p, "rb") as fh:
                z.writestr(zi, fh.read(), zipfile.ZIP_DEFLATED)
' "$ZIP_OUT")

rm -rf "$STAGE"
ls -lh "$ZIP_OUT"
sha256sum "$ZIP_OUT"
echo "[chaos-runtime-ksu] OK: $ZIP_OUT"
