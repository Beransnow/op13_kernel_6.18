#!/system/bin/sh
# KernelSU installer for Chaos Runtime Tuner (v1.2)
SKIPUNZIP=0

set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/reopt_apps.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ui_print "- Installed Chaos Runtime Tuner v1.2 (zero-daemon)"
ui_print "- ART Oryon ISA (lse,crc,fp16,dotprod) + USAP device_config + 16GB heap"
ui_print "- Disables ART lock profiling, statsd metrics & 23 noisy logd tags"
ui_print "- 16GB 2K 120Hz HWUI caches + safe cpuctl tightening"
ui_print "- After reboot, run /data/adb/modules/chaos_runtime/reopt_apps.sh"
