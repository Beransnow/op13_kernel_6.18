#!/system/bin/sh
# KernelSU installer for Chaos Runtime Tuner v2.0.
SKIPUNZIP=0

set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/reopt_apps.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755
set_perm "$MODPATH/system_ext/etc/permissions/oplus-feature-hans.xml" 0 0 0644
mkdir -p "$MODPATH/system" && ln -sf ../system_ext "$MODPATH/system/system_ext"

ui_print "- Chaos Runtime Tuner v2.0 installed (zero-daemon)"
ui_print "- Merged qcom_opt (mTHP/MGLRU/memcomp/net/uclamp/Hans XML)"
ui_print "- ART Oryon ISA + USAP + HWUI + skiavkthreaded + logd trim"
