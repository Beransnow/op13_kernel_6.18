#!/system/bin/sh
# Boot-time launcher for Chaos sched_ext (v3.0) with bootloop protection.
MODDIR=${0%/*}
BIN="$MODDIR/bin/chaos"
STATE_DIR="/data/adb/chaos"
FAIL_FILE="$STATE_DIR/boot_fail_cnt"
PROF_FILE="$STATE_DIR/profile"
LOG_FILE="$STATE_DIR/boot.log"

mkdir -p "$STATE_DIR"
log() {
  echo "$(date '+%Y-%m-%d %H:%M:%S') [chaos-svc] $1" >> "$LOG_FILE"
}

[ -x "$BIN" ] || { log "ERROR: $BIN missing"; exit 1; }
[ -r /sys/kernel/sched_ext/state ] || { log "ERROR: sched_ext unavailable"; exit 1; }

# Wait for Android boot completion and early init/Scene settle.
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 120 ]; do
  sleep 1
  i=$((i + 1))
done
sleep 15

# Bootloop protection: refuse auto-attach after 2 consecutive failed boots.
FAILS=0
if [ -r "$FAIL_FILE" ]; then
  FAILS=$(cat "$FAIL_FILE" 2>/dev/null | tr -dc '0-9')
  FAILS=${FAILS:-0}
fi
if [ "$FAILS" -ge 2 ]; then
  log "SAFE_MODE: boot_fail_cnt=$FAILS >= 2; staying on stock walt (delete $FAIL_FILE to re-enable)"
  exit 0
fi

echo $((FAILS + 1)) > "$FAIL_FILE"
sync

PROFILE="balanced"
if [ -r "$PROF_FILE" ]; then
  P=$(cat "$PROF_FILE" 2>/dev/null | tr -d ' \r\n')
  case "$P" in
  balanced|performance|powersave) PROFILE="$P" ;;
  disabled|off)
    rm -f "$FAIL_FILE"
    log "DISABLED by profile=$P; staying on stock walt"
    exit 0
    ;;
  esac
fi

log "Starting chaos guard --daemon $PROFILE (attempt $((FAILS + 1)))"
"$BIN" guard --daemon "$PROFILE" >> "$LOG_FILE" 2>&1 || {
  log "ERROR: chaos guard failed to launch"
  exit 1
}

# Verify health after 30 s before clearing bootloop counter.
sleep 30
SCX_STATE=$(cat /sys/kernel/sched_ext/state 2>/dev/null)
SCX_REJ=$(cat /sys/kernel/sched_ext/nr_rejected 2>/dev/null)
if [ "$SCX_STATE" = "enabled" ] && [ "$SCX_REJ" = "0" ]; then
  rm -f "$FAIL_FILE"
  log "OK: healthy (state=$SCX_STATE nr_rejected=$SCX_REJ profile=$PROFILE)"
else
  log "WARN: unhealthy (state=$SCX_STATE nr_rejected=$SCX_REJ); stopping & restoring walt"
  "$BIN" stop >> "$LOG_FILE" 2>&1 || true
fi
