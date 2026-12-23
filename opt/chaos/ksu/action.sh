#!/system/bin/sh
# One-tap KSU Action: refresh runtime tunings + cycle safe profiles (auto -> performance -> powersave).
MODDIR=${0%/*}
BIN="$MODDIR/bin/chaos"
STATE_DIR="/data/adb/chaos"
PROF_FILE="$STATE_DIR/profile"

mkdir -p "$STATE_DIR"
rm -f "$STATE_DIR/boot_fail_cnt"

[ -x "$MODDIR/runtime.sh" ] && sh "$MODDIR/runtime.sh" --now

CUR_STATE=$(cat /sys/kernel/sched_ext/state 2>/dev/null)
CUR_PROF="auto"
[ -r "$PROF_FILE" ] && CUR_PROF=$(cat "$PROF_FILE" 2>/dev/null | tr -d ' \r\n')

if [ "$CUR_STATE" != "enabled" ]; then
  NEXT="auto"
else
  case "$CUR_PROF" in
  auto)        NEXT="performance" ;;
  performance) NEXT="powersave" ;;
  *)           NEXT="auto" ;;
  esac
fi

echo "$NEXT" > "$PROF_FILE"
if [ "$CUR_STATE" = "enabled" ]; then
  "$BIN" profile "$NEXT"
else
  "$BIN" start "$NEXT"
fi

echo "=== Chaos Suite v6.4 ==="
"$BIN" status | head -n 5
THP=/sys/kernel/mm/transparent_hugepage
echo "runtime: 16k=$(cat $THP/hugepages-16kB/enabled 2>/dev/null) mglru=$(cat /sys/kernel/mm/lru_gen/enabled 2>/dev/null) gpu_min=$(cat /sys/class/kgsl/kgsl-3d0/min_clock_mhz 2>/dev/null)MHz qdisc=$(cat /proc/sys/net/core/default_qdisc 2>/dev/null)"
echo "xray   : $MODDIR/bin/chaos-xray snap 10"
