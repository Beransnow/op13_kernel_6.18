#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/chaos"
[ -x "$BIN" ] && "$BIN" stop >/dev/null 2>&1 || true
rm -rf /data/adb/chaos
