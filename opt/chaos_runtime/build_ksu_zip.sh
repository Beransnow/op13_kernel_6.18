#!/usr/bin/env bash
# Build flashable KernelSU zip for Chaos Runtime Tuner v2.1.
set -euo pipefail

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
BUILD_OUT=${BUILD_OUT:-/home/lily/k618/chaos_build}
ZIP_OUT="$BUILD_OUT/chaos-runtime-ksu.zip"
STAGE="$BUILD_OUT/rt_ksu_stage"

rm -rf "$STAGE" "$ZIP_OUT"
mkdir -p "$STAGE/system_ext/etc/permissions"
cp "$DIR/module.prop" "$DIR/system.prop" "$DIR/customize.sh" "$DIR/post-fs-data.sh" \
   "$DIR/service.sh" "$DIR/action.sh" "$DIR/reopt_apps.sh" "$DIR/uninstall.sh" "$STAGE/"
cp "$DIR/system_ext/etc/permissions/oplus-feature-hans.xml" \
   "$STAGE/system_ext/etc/permissions/oplus-feature-hans.xml"
cp -r "$DIR/overlays" "$STAGE/overlays"
chmod 755 "$STAGE/customize.sh" "$STAGE/post-fs-data.sh" "$STAGE/service.sh" \
          "$STAGE/action.sh" "$STAGE/reopt_apps.sh" "$STAGE/uninstall.sh"
find "$STAGE/system_ext" "$STAGE/overlays" -type f -exec chmod 644 {} +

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
python3 -m zipfile -l "$ZIP_OUT"
ls -lh "$ZIP_OUT"
sha256sum "$ZIP_OUT"
echo "[chaos-runtime-ksu] OK: $ZIP_OUT"
