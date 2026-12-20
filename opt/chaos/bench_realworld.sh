#!/system/bin/sh
# bench_realworld.sh - Heavy Real-World Daily-App A/B Benchmark Suite for OnePlus 13 (SM8750)
# Strict POSIX/mksh (/system/bin/sh), zero user-data modification (only force-stop + am start -W
# and vertical center-axis scrolling — never taps buttons or chats).
#
# Coverage (~110s total):
#   [1/4] 15s Awake Calm Idle: True 2S dual-cell power (mW) & C0/C1 OPP distribution
#   [2/4] 8 Heavy Daily Apps Cold Start: settings, WeChat, QQ, Bilibili, Douyin, X, Xiaoheihe, Chrome
#   [3/4] Real-App 120Hz Feed Scrolling gfxinfo (Bilibili, X, Xiaoheihe, Launcher) + 6-App Hot Switch
#   [4/4] 10s 8T sha256sum + 20 Concurrent External grep Anti-Starvation Probes + dmesg Health
set -u

LABEL=${1:-realworld}
CHAOS_BIN=${2:-/data/local/tmp/chaos}
TMP_DIR="/data/local/tmp/.chaos_rw_$$"
mkdir -p "$TMP_DIR"

cleanup() {
	rm -rf "$TMP_DIR"
}
trap cleanup EXIT INT TERM

read_val() {
	if [ -r "$1" ]; then
		cat "$1" 2>/dev/null | head -n 1
	else
		echo "N/A"
	fi
}

abs_int() {
	case "$1" in
	-*) echo "${1#-}" ;;
	*)  echo "$1" ;;
	esac
}

print_opp_delta() {
	_before="$1"
	_after="$2"
	_tag="$3"
	_check_ineff="$4"

	if [ ! -r "$_before" ] || [ ! -r "$_after" ]; then
		echo "  $_tag: time_in_state unavailable"
		return
	fi

	_tot=0
	_wsum=0
	_ineff384=0
	_ineff748=0
	_sweet=0
	_high=0
	_lines="$TMP_DIR/opp_${_tag}.txt"
	: > "$_lines"

	while read -r _freq _t2; do
		[ -n "$_freq" ] || continue
		_t1=$(awk -v f="$_freq" '$1 == f { print $2; exit }' "$_before" 2>/dev/null)
		[ -n "$_t1" ] || _t1=0
		_dt=$(( _t2 - _t1 ))
		[ "$_dt" -gt 0 ] || continue
		_mhz=$(( _freq / 1000 ))
		_tot=$(( _tot + _dt ))
		_wsum=$(( _wsum + _dt * _mhz ))
		echo "$_mhz $_dt" >> "$_lines"
		if [ "$_check_ineff" = "1" ]; then
			if [ "$_mhz" -le 400 ]; then
				_ineff384=$(( _ineff384 + _dt ))
			elif [ "$_mhz" -ge 700 ] && [ "$_mhz" -le 800 ]; then
				_ineff748=$(( _ineff748 + _dt ))
			elif [ "$_mhz" -ge 500 ] && [ "$_mhz" -le 2050 ]; then
				_sweet=$(( _sweet + _dt ))
			elif [ "$_mhz" -ge 2400 ]; then
				_high=$(( _high + _dt ))
			fi
		fi
	done < "$_after"

	if [ "$_tot" -le 0 ]; then
		echo "  $_tag: no OPP ticks recorded"
		return
	fi

	_avg=$(( _wsum / _tot ))
	echo "  $_tag: total_ticks=$_tot avg_freq=${_avg}MHz"
	if [ "$_check_ineff" = "1" ]; then
		_p384=$(( _ineff384 * 1000 / _tot ))
		_p748=$(( _ineff748 * 1000 / _tot ))
		_pineff=$(( (_ineff384 + _ineff748) * 1000 / _tot ))
		_psweet=$(( _sweet * 1000 / _tot ))
		_phigh=$(( _high * 1000 / _tot ))
		printf "  %s bands: ineff_384=%d.%d%% ineff_748=%d.%d%% ineff_total=%d.%d%% | sweet_556_1996=%d.%d%% | high_2400+=%d.%d%%\n" \
			"$_tag" \
			"$(( _p384 / 10 ))" "$(( _p384 % 10 ))" \
			"$(( _p748 / 10 ))" "$(( _p748 % 10 ))" \
			"$(( _pineff / 10 ))" "$(( _pineff % 10 ))" \
			"$(( _psweet / 10 ))" "$(( _psweet % 10 ))" \
			"$(( _phigh / 10 ))" "$(( _phigh % 10 ))"
	fi
	while read -r _mhz _dt; do
		_pct_x10=$(( _dt * 1000 / _tot ))
		if [ "$_pct_x10" -ge 10 ]; then
			printf "    %4d MHz : %3d.%d%% (%d ticks)\n" "$_mhz" "$(( _pct_x10 / 10 ))" "$(( _pct_x10 % 10 ))" "$_dt"
		fi
	done < "$_lines"
}

resolve_comp() {
	cmd package resolve-activity --brief "$1" 2>/dev/null | tail -n 1
}

scroll_gfxinfo() {
	_pkg="$1"
	_name="$2"
	_comp=$(resolve_comp "$_pkg")
	case "$_comp" in
	*/*) ;;
	*) echo "  [$_name] skipped (not installed)"; return ;;
	esac
	am start -W "$_comp" >/dev/null 2>&1 || true
	sleep 1.2
	dumpsys gfxinfo "$_pkg" reset >/dev/null 2>&1 || true
	_s=0
	while [ "$_s" -lt 6 ]; do
		input swipe 540 1750 540 550 180 >/dev/null 2>&1 || true
		sleep 0.25
		_s=$(( _s + 1 ))
	done
	sleep 0.3
	_g=$(dumpsys gfxinfo "$_pkg" 2>/dev/null)
	_tot=$(echo "$_g" | awk -F': ' '/Total frames rendered:/ {print $2; exit}')
	_jnk=$(echo "$_g" | awk -F': ' '/Janky frames:/ {print $2; exit}')
	_p50=$(echo "$_g" | awk -F': ' '/50th percentile:/ {print $2; exit}')
	_p90=$(echo "$_g" | awk -F': ' '/90th percentile:/ {print $2; exit}')
	_p95=$(echo "$_g" | awk -F': ' '/95th percentile:/ {print $2; exit}')
	_p99=$(echo "$_g" | awk -F': ' '/99th percentile:/ {print $2; exit}')
	printf "  %-12s frames=%-5s jank=%-14s P50=%-5s P90=%-5s P95=%-5s P99=%s\n" \
		"$_name" "${_tot:-0}" "${_jnk:-?}" "${_p50:-?}" "${_p90:-?}" "${_p95:-?}" "${_p99:-?}"
}

echo "================================================================"
echo "CHAOS REAL-WORLD BENCH | label=$LABEL | date=$(date '+%Y-%m-%d %H:%M:%S')"
echo "================================================================"
echo "kernel  : $(uname -r) $(uname -v)"
echo "scx     : state=$(read_val /sys/kernel/sched_ext/state) ops=$(read_val /sys/kernel/sched_ext/root/ops) nr_rejected=$(read_val /sys/kernel/sched_ext/nr_rejected)"
echo "gov     : policy0=$(read_val /sys/devices/system/cpu/cpufreq/policy0/scaling_governor) policy6=$(read_val /sys/devices/system/cpu/cpufreq/policy6/scaling_governor)"
if [ -d /sys/devices/system/cpu/cpufreq/policy0/chaos ]; then
	echo "chaos_g : p0 up=$(read_val /sys/devices/system/cpu/cpufreq/policy0/chaos/up_rate_limit_us)us down=$(read_val /sys/devices/system/cpu/cpufreq/policy0/chaos/down_rate_limit_us)us skip_ineff=$(read_val /sys/devices/system/cpu/cpufreq/policy0/chaos/skip_ineff_opp)"
fi
echo "battery : status=$(read_val /sys/class/power_supply/battery/status) cap=$(read_val /sys/class/power_supply/battery/capacity)% temp=$(read_val /sys/class/power_supply/battery/temp)"
WAKE_STATE=$(dumpsys power 2>/dev/null | grep -m 1 "mWakefulness=" | sed 's/.*mWakefulness=//' || echo "unknown")
P0_MAX=$(read_val /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq)
P6_MAX=$(read_val /sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq)
echo "display : wakefulness=$WAKE_STATE p0_max=$P0_MAX p6_max=$P6_MAX"

echo ""
echo "=== [1/4] 15s Awake Calm Idle Power (True 2S Dual-Cell) & OPP ==="
am start -a android.intent.action.MAIN -c android.intent.category.HOME >/dev/null 2>&1 || true
sleep 2
CELL_MULT=1
if [ -r /sys/class/oplus_chg/battery/battery_log_content ]; then
	CELL_MULT=2
fi
cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_pre1" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_pre1" 2>/dev/null || true
TR0_PRE1=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_PRE1=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)

SUM_MW=0; MIN_MW=999999; MAX_MW=0; SAMPLES=0; i=0
while [ "$i" -lt 15 ]; do
	RAW_CUR=$(read_val /sys/class/power_supply/battery/current_now)
	RAW_VOL=$(read_val /sys/class/power_supply/battery/voltage_now)
	if [ "$RAW_CUR" != "N/A" ] && [ "$RAW_VOL" != "N/A" ]; then
		ABS_CUR=$(abs_int "$RAW_CUR")
		ABS_VOL=$(abs_int "$RAW_VOL")
		if [ "$ABS_CUR" -gt 20000 ]; then MA=$(( ABS_CUR / 1000 )); else MA="$ABS_CUR"; fi
		if [ "$ABS_VOL" -gt 20000 ]; then MV=$(( ABS_VOL / 1000 )); else MV="$ABS_VOL"; fi
		MW=$(( MA * MV * CELL_MULT / 1000 ))
		SUM_MW=$(( SUM_MW + MW ))
		if [ "$MW" -lt "$MIN_MW" ]; then MIN_MW="$MW"; fi
		if [ "$MW" -gt "$MAX_MW" ]; then MAX_MW="$MW"; fi
		SAMPLES=$(( SAMPLES + 1 ))
	fi
	sleep 1
	i=$(( i + 1 ))
done
cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_post1" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_post1" 2>/dev/null || true
TR0_POST1=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_POST1=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)
if [ "$SAMPLES" -gt 0 ]; then
	echo "  power_15s: samples=$SAMPLES cell_mult=${CELL_MULT}x avg=$(( SUM_MW / SAMPLES ))mW min=${MIN_MW}mW max=${MAX_MW}mW"
fi
echo "  idle_15s_trans: p0=$(( TR0_POST1 - TR0_PRE1 )) p6=$(( TR6_POST1 - TR6_PRE1 ))"
print_opp_delta "$TMP_DIR/p0_pre1" "$TMP_DIR/p0_post1" "policy0_C0" 1
print_opp_delta "$TMP_DIR/p6_pre1" "$TMP_DIR/p6_post1" "policy6_C1" 0

echo ""
echo "=== [2/4] 8 Heavy Daily Apps Cold Start Latency ==="
APPS="com.android.settings com.tencent.mm com.tencent.mobileqq tv.danmaku.bili com.ss.android.ugc.aweme com.twitter.android com.max.xiaoheihe com.android.chrome"
TR0_PRE2=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_PRE2=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)
COLD_SUM=0
COLD_CNT=0
for pkg in $APPS; do
	comp=$(resolve_comp "$pkg")
	case "$comp" in
	*/*) ;;
	*) echo "  [skip] $pkg (not installed)"; continue ;;
	esac
	am force-stop "$pkg" >/dev/null 2>&1 || true
	sleep 0.5
	out=$(am start -W "$comp" 2>&1 || true)
	tt=$(echo "$out" | awk '/TotalTime:/ { print $2; exit }')
	wt=$(echo "$out" | awk '/WaitTime:/ { print $2; exit }')
	if [ -n "$tt" ]; then
		COLD_CNT=$(( COLD_CNT + 1 ))
		COLD_SUM=$(( COLD_SUM + tt ))
		printf "  [%d] %-28s TotalTime=%4dms WaitTime=%4dms\n" "$COLD_CNT" "$pkg" "$tt" "${wt:-0}"
	else
		echo "  [?] $pkg launch_failed"
	fi
	sleep 0.5
done
TR0_POST2=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_POST2=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)
if [ "$COLD_CNT" -gt 0 ]; then
	echo "  cold_start_summary: apps=$COLD_CNT sum=${COLD_SUM}ms avg=$(( COLD_SUM / COLD_CNT ))ms | trans p0=$(( TR0_POST2 - TR0_PRE2 )) p6=$(( TR6_POST2 - TR6_PRE2 ))"
fi

echo ""
echo "=== [3/4] Real-App 120Hz Feed Scroll gfxinfo & 6-App Rapid Hot-Switch ==="
scroll_gfxinfo "tv.danmaku.bili" "bilibili"
scroll_gfxinfo "com.twitter.android" "twitter_x"
scroll_gfxinfo "com.max.xiaoheihe" "xiaoheihe"

# Launcher swipe
am start -a android.intent.action.MAIN -c android.intent.category.HOME >/dev/null 2>&1 || true
sleep 0.6
dumpsys gfxinfo com.android.launcher reset >/dev/null 2>&1 || true
_s=0
while [ "$_s" -lt 4 ]; do
	input swipe 900 1400 180 1400 180 >/dev/null 2>&1 || true
	sleep 0.25
	input swipe 180 1400 900 1400 180 >/dev/null 2>&1 || true
	sleep 0.25
	_s=$(( _s + 1 ))
done
sleep 0.3
_g=$(dumpsys gfxinfo com.android.launcher 2>/dev/null)
_tot=$(echo "$_g" | awk -F': ' '/Total frames rendered:/ {print $2; exit}')
_jnk=$(echo "$_g" | awk -F': ' '/Janky frames:/ {print $2; exit}')
_p50=$(echo "$_g" | awk -F': ' '/50th percentile:/ {print $2; exit}')
_p90=$(echo "$_g" | awk -F': ' '/90th percentile:/ {print $2; exit}')
_p95=$(echo "$_g" | awk -F': ' '/95th percentile:/ {print $2; exit}')
_p99=$(echo "$_g" | awk -F': ' '/99th percentile:/ {print $2; exit}')
printf "  %-12s frames=%-5s jank=%-14s P50=%-5s P90=%-5s P95=%-5s P99=%s\n" \
	"launcher" "${_tot:-0}" "${_jnk:-?}" "${_p50:-?}" "${_p90:-?}" "${_p95:-?}" "${_p99:-?}"

# Rapid 6-app hot switch (2 rounds = 12 foreground switches, no force-stop)
HOT_APPS="com.tencent.mm com.tencent.mobileqq tv.danmaku.bili com.twitter.android com.max.xiaoheihe com.android.chrome"
HOT_SUM=0
HOT_CNT=0
for r in 1 2; do
	for pkg in $HOT_APPS; do
		comp=$(resolve_comp "$pkg")
		case "$comp" in */*) ;; *) continue ;; esac
		out=$(am start -W "$comp" 2>&1 || true)
		tt=$(echo "$out" | awk '/TotalTime:/ { print $2; exit }')
		if [ -n "$tt" ]; then
			HOT_CNT=$(( HOT_CNT + 1 ))
			HOT_SUM=$(( HOT_SUM + tt ))
		fi
		sleep 0.15
	done
done
if [ "$HOT_CNT" -gt 0 ]; then
	echo "  hot_switch_summary: switches=$HOT_CNT sum=${HOT_SUM}ms avg=$(( HOT_SUM / HOT_CNT ))ms"
fi
am start -a android.intent.action.MAIN -c android.intent.category.HOME >/dev/null 2>&1 || true

echo ""
echo "=== [4/4] 10s 8T sha256sum + 20 Concurrent grep Anti-Starvation & Health ==="
cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_pre4" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_pre4" 2>/dev/null || true
TR0_PRE4=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_PRE4=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)
STOP_FILE="$TMP_DIR/stop_load"
rm -f "$STOP_FILE"
PIDS=""
w=1
while [ "$w" -le 8 ]; do
	(
		cnt=0
		while [ ! -f "$STOP_FILE" ]; do
			dd if=/dev/zero bs=65536 count=64 2>/dev/null | sha256sum >/dev/null 2>&1
			cnt=$(( cnt + 1 ))
		done
		echo "$cnt" > "$TMP_DIR/w_${w}.cnt"
	) &
	PIDS="$PIDS $!"
	w=$(( w + 1 ))
done

# Actively inject 20 non-sync external grep probes during 10s 8T saturation
g=0
GREP_OK=0
while [ "$g" -lt 20 ]; do
	if grep -q "MemTotal" /proc/meminfo 2>/dev/null; then
		GREP_OK=$(( GREP_OK + 1 ))
	fi
	sleep 0.5
	g=$(( g + 1 ))
done
touch "$STOP_FILE"
for pid in $PIDS; do wait "$pid" 2>/dev/null || true; done

cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_post4" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_post4" 2>/dev/null || true
TR0_POST4=$(read_val /sys/devices/system/cpu/cpufreq/policy0/stats/total_trans)
TR6_POST4=$(read_val /sys/devices/system/cpu/cpufreq/policy6/stats/total_trans)

TOT_ITERS=0
PER_W=""
w=1
while [ "$w" -le 8 ]; do
	c=$(read_val "$TMP_DIR/w_${w}.cnt")
	[ "$c" = "N/A" ] && c=0
	TOT_ITERS=$(( TOT_ITERS + c ))
	PER_W="$PER_W $c"
	w=$(( w + 1 ))
done
TOT_MIB=$(( TOT_ITERS * 4 ))
echo "  throughput_10s (sha256sum): total_iters=$TOT_ITERS (${TOT_MIB}MiB => $(( TOT_MIB / 10 )) MiB/s) grep_probes=$GREP_OK/20"
echo "  per_worker_iters:$PER_W"
echo "  load_10s_trans: p0=$(( TR0_POST4 - TR0_PRE4 )) p6=$(( TR6_POST4 - TR6_PRE4 ))"
print_opp_delta "$TMP_DIR/p0_pre4" "$TMP_DIR/p0_post4" "policy0_C0_load" 1
print_opp_delta "$TMP_DIR/p6_pre4" "$TMP_DIR/p6_post4" "policy6_C1_load" 0

echo "  scx_post: state=$(read_val /sys/kernel/sched_ext/state) nr_rejected=$(read_val /sys/kernel/sched_ext/nr_rejected) temp=$(read_val /sys/class/power_supply/battery/temp)"
if [ "$(read_val /sys/kernel/sched_ext/state)" = "enabled" ] && [ -x "$CHAOS_BIN" ]; then
	echo "--- post-bench chaos status ---"
	"$CHAOS_BIN" status || true
fi
echo "================================================================"
echo "REAL-WORLD BENCH COMPLETE | label=$LABEL"
echo "================================================================"
