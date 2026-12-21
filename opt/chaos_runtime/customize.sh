#!/system/bin/sh
# KernelSU installer for Chaos Runtime Tuner (v1.3)
SKIPUNZIP=0

set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/reopt_apps.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ui_print "- Installed Chaos Runtime Tuner v1.3 (zero-daemon)"
ui_print "- ART Oryon ISA (lse,crc,fp16,dotprod) + USAP device_config + 16GB heap"
ui_print "- Disables lock-prof/statsd/JankMonitor/touch-stats/phantom-procs/23 log tags"
ui_print "- Auto-restrict abusive BG drainers + 2K120 HWUI caches + safe cpuctl"
ui_print "- After reboot, run /data/adb/modules/chaos_runtime/reopt_apps.sh"
