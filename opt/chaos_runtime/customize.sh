#!/system/bin/sh
# KernelSU installer for Chaos Runtime Tuner v2.1.
SKIPUNZIP=0

set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/reopt_apps.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
set_perm "$MODPATH/system_ext/etc/permissions/oplus-feature-hans.xml" 0 0 0644
set_perm "$MODPATH/overlays/my_product/etc/DexConfig/android_dexopt_config.xml" 0 0 0644
set_perm "$MODPATH/overlays/odm/etc/ThermalServiceConfig/sys_thermal_config.xml" 0 0 0644
mkdir -p "$MODPATH/system" && ln -sf ../system_ext "$MODPATH/system/system_ext"

ui_print "- Chaos Runtime Tuner v2.1 installed (zero-daemon)"
ui_print "- mTHP/MGLRU/memcomp/net/uclamp + KGSL 160MHz + LPM/iostats/BT-HCI/ostats trim"
ui_print "- ART/USAP/HWUI/skiavkthreaded + Hans XML + NoMount /my_product+/odm overlays"
