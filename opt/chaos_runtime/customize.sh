#!/system/bin/sh
# KernelSU installer for Chaos Runtime Tuner (v1.0)
SKIPUNZIP=0

set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/reopt_apps.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ui_print "- Installed Chaos Runtime Tuner v1.0 (zero-daemon)"
ui_print "- ART ISA unlock: lse,crc,fp16,dotprod (active after reboot)"
ui_print "- Safe cpuctl tightening (log/l-background/restricted-bg/dex2oat)"
ui_print "- Keeps stock 512KB UFS 4.0 readahead & background group (A/B verified)"
ui_print "- After reboot, run /data/adb/modules/chaos_runtime/reopt_apps.sh"
