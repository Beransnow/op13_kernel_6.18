#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/chaos"
[ -x "$BIN" ] && "$BIN" stop >/dev/null 2>&1 || true
rm -rf /data/adb/chaos /data/adb/chaos_runtime /data/adb/chaos_xray
setprop persist.traced.enable 1 2>/dev/null || true
