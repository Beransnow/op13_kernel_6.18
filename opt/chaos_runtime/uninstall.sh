#!/system/bin/sh
# Cleanly revert Chaos Runtime Tuner persistent state on module uninstall.
rm -rf /data/adb/chaos_runtime
setprop persist.traced.enable 1 2>/dev/null || true
