#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/cache_extd"

# Wait for boot completion and /proc/cache_ext kernel support
while [ "$(getprop sys.boot_completed)" != "1" ]; do
	sleep 2
done

[ -r /proc/cache_ext ] || exit 0
[ -x "$BIN" ] || exit 0

pkill -x cache_extd 2>/dev/null || true
sleep 1
nohup "$BIN" >/dev/null 2>&1 &
