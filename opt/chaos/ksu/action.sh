#!/system/bin/sh
# One-tap KSU Manager action: cycles balanced -> performance -> powersave -> disabled.
MODDIR=${0%/*}
BIN="$MODDIR/bin/chaos"
STATE_DIR="/data/adb/chaos"
PROF_FILE="$STATE_DIR/profile"
FAIL_FILE="$STATE_DIR/boot_fail_cnt"

mkdir -p "$STATE_DIR"
rm -f "$FAIL_FILE"

CUR_STATE=$(cat /sys/kernel/sched_ext/state 2>/dev/null)
CUR_PROF="disabled"
if [ -r "$PROF_FILE" ]; then
  CUR_PROF=$(cat "$PROF_FILE" 2>/dev/null | tr -d ' \r\n')
fi

if [ "$CUR_STATE" != "enabled" ]; then
  NEXT="balanced"
else
  case "$CUR_PROF" in
  balanced)    NEXT="performance" ;;
  performance) NEXT="powersave" ;;
  powersave)   NEXT="disabled" ;;
  *)           NEXT="balanced" ;;
  esac
fi

echo "$NEXT" > "$PROF_FILE"
if [ "$NEXT" = "disabled" ]; then
  echo "Stopping chaos -> restoring walt..."
  "$BIN" stop
elif [ "$CUR_STATE" = "enabled" ]; then
  echo "Switching chaos profile live -> $NEXT..."
  "$BIN" profile "$NEXT"
else
  echo "Starting chaos guard --daemon $NEXT..."
  "$BIN" guard --daemon "$NEXT"
fi
sleep 1
"$BIN" status | head -n 4
