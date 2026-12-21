#!/system/bin/sh
# Zero-daemon one-shot runtime tuner for OnePlus 13 (SM8750 / ColorOS 17 / chaos).
# 1) Tightens strictly safe low-priority cpuctl groups (log/l-background/restricted-background/dex2oat).
#    NEVER touches /dev/cpuctl/background (holds system_server workers & launching apps).
# 2) Stops idle Perfetto traced/traced_probes when persist.traced.enable=0.
# 3) Keeps stock UFS 4.0 read_ahead_kb=512 (A/B verified faster than 128 KB), mTHP 16kB=always,
#    memcomp (3.26x LZ4+dedup), and F2FS GC untouched.

STATE_DIR="/data/adb/chaos_runtime"
LOG_FILE="$STATE_DIR/boot.log"
mkdir -p "$STATE_DIR"

log() {
  echo "$(date '+%Y-%m-%d %H:%M:%S') [chaos-rt] $1" >> "$LOG_FILE"
}

# Wait for Android boot completion so init/vendor rc scripts finish first.
i=0
while [ "$(getprop sys.boot_completed)" != "1" ] && [ "$i" -lt 120 ]; do
  sleep 1
  i=$((i + 1))
done
sleep 5

tune_cg() {
  _cg="$1"
  _umax="$2"
  _sh="$3"
  _dir="/dev/cpuctl/$_cg"
  [ -d "$_dir" ] || return 0
  [ -w "$_dir/cpu.uclamp.max" ] && echo "$_umax" > "$_dir/cpu.uclamp.max" 2>/dev/null || true
  [ -w "$_dir/cpu.shares" ] && echo "$_sh" > "$_dir/cpu.shares" 2>/dev/null || true
}

# Tighten strictly safe low-priority / logging / bg-compile groups only.
tune_cg "l-background"          35 256
tune_cg "restricted-background" 35 256
tune_cg "dex2oat"               60 512
tune_cg "log"                   30 256

# Stop idle Perfetto daemons & ColorOS SF display trace (re-applied post-boot after vendor rc).
setprop debug.sf.oplus_display_trace.enable 0 2>/dev/null || true
if [ "$(getprop persist.traced.enable)" = "0" ]; then
  stop traced_probes 2>/dev/null || true
  stop traced 2>/dev/null || true
fi

# Re-apply DeviceConfig ART runtime flags (USAP pool activation + drop lock-profiling & statsd tax).
if command -v cmd >/dev/null 2>&1; then
  cmd device_config put runtime_native usap_pool_enabled true >/dev/null 2>&1 || true
  cmd device_config put runtime_native usap_pool_size_max 3 >/dev/null 2>&1 || true
  cmd device_config put runtime_native usap_pool_size_min 1 >/dev/null 2>&1 || true
  cmd device_config put runtime_native usap_refill_threshold 1 >/dev/null 2>&1 || true
  cmd device_config put runtime_native metrics.write-to-statsd false >/dev/null 2>&1 || true
  cmd device_config put runtime_native_boot disable_lock_profiling true >/dev/null 2>&1 || true
  cmd device_config put interaction_jank_monitor enabled false >/dev/null 2>&1 || true
  cmd device_config put activity_manager bg_current_drain_auto_restrict_abusive_apps_enabled true >/dev/null 2>&1 || true
fi

# Re-apply vendor diagnostic/tracing & telemetry disables after ROM init scripts settle.
setprop persist.sys.oplus.bt.diagnose_tool_on false 2>/dev/null || true
setprop persist.sys.midasd.enable 0 2>/dev/null || true
setprop persist.vendor.tracing.hsuart.enabled 0 2>/dev/null || true
setprop persist.sys.input.statistics.enable 0 2>/dev/null || true
setprop persist.sys.input.tracker.enable 0 2>/dev/null || true
setprop persist.sys.lmk.reportkills false 2>/dev/null || true
setprop persist.sys.fflag.override.settings_enable_monitor_phantom_procs false 2>/dev/null || true

# In-process liblog short-circuit (keeps warnings/errors & events buffer for io_prefetch intact).
for tag in SDM SensorFeature UsageStatsService IntervalStats WindowManager WindowManagerShell \
           InsetsSourceProvider WM-GreedyScheduler ActivityTaskManager DeviceStatisticsService \
           libnfc_nci APM_AudioPolicyManager AudioFlinger AudioBoost AudioPolicyManagerExtImpl \
           AudioRecord AudioTrack GameAudioEffects PatchPanel Finsky MediaProvider \
           ContinuousTransitionController AccessibilityWindowManager; do
  setprop "log.tag.$tag" W 2>/dev/null || true
done

log "OK: v1.3 cpuctl(l-bg/r-bg=35%/256 log=30%/256 dex2oat=60%/512), device_config(usap=true,lockprof=off,statsd=off,jankmon=off,bg_restrict=on), touch_stats=off, log.tag=W(23 tags), isa=$(getprop dalvik.vm.isa.arm64.features), traced=$(getprop persist.traced.enable)"
