#!/system/bin/sh
# KernelSU installer for Chaos sched_ext (v5.6)
SKIPUNZIP=0

if [ ! -r /sys/kernel/sched_ext/state ]; then
  ui_print "! ERROR: CONFIG_SCHED_CLASS_EXT is not enabled on this kernel"
  abort "! Aborting installation."
fi

mkdir -p /data/adb/chaos
if [ ! -f /data/adb/chaos/profile ]; then
  echo "auto" > /data/adb/chaos/profile
fi
rm -f /data/adb/chaos/boot_fail_cnt

set_perm "$MODPATH/bin/chaos" 0 0 0755
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/action.sh" 0 0 0755
set_perm "$MODPATH/uninstall.sh" 0 0 0755

ui_print "- Installed Chaos sched_ext v5.6 (native-gated, zero-daemon)"
ui_print "- Profile config: /data/adb/chaos/profile (auto|performance|powersave|balanced|disabled)"
ui_print "- Action button cycles: auto -> performance -> powersave -> disabled"
ui_print "- Bootloop guard: auto-falls back to walt after 2 failed boots"
