#!/system/bin/sh
# Register cross-partition XML overlays via NoMount.
MODDIR=${0%/*}
NM="/data/adb/modules/nomount/bin/nm"
[ -x "$NM" ] || exit 0
for rel in \
  my_product/etc/DexConfig/android_dexopt_config.xml \
  odm/etc/ThermalServiceConfig/sys_thermal_config.xml; do
  src="$MODDIR/overlays/$rel"
  dst="/$rel"
  [ -f "$src" ] && [ -f "$dst" ] && "$NM" rule add "$dst" "$src" >/dev/null 2>&1 || true
done
