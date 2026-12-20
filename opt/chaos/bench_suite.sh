#!/system/bin/sh
# bench_suite.sh - Pure Android /system/bin/sh (mksh/toybox) A/B benchmark suite
# for OnePlus 13 (SM8750) comparing walt vs chaos (balanced/performance/powersave).
#
# Strict POSIX/mksh only: no bashisms, no GNU sed \x1b escapes.
#
# Usage (as root on device):
#   sh /data/local/tmp/bench_suite.sh [label] [chaos_bin]
set -u

LABEL=${1:-run}
CHAOS_BIN=${2:-/data/local/tmp/chaos}
TMP_DIR="/data/local/tmp/.chaos_bench_$$"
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

	_total=0
	_weighted_khz=0
	_ineff_384=0
	_ineff_748=0
	_sweet=0
	_high=0
	_lines="$TMP_DIR/${_tag}_delta.txt"
	: > "$_lines"

	while read -r _freq _t2; do
		[ -n "$_freq" ] || continue
		_t1=0
		while read -r _f1 _v1; do
			if [ "$_f1" = "$_freq" ]; then
				_t1="$_v1"
				break
			fi
		done < "$_before"

		_dt=$(( _t2 - _t1 ))
		if [ "$_dt" -lt 0 ]; then
			_dt=0
		fi
		if [ "$_dt" -gt 0 ]; then
			_total=$(( _total + _dt ))
			_mhz=$(( _freq / 1000 ))
			_weighted_khz=$(( _weighted_khz + _mhz * _dt ))
			echo "$_freq $_mhz $_dt" >> "$_lines"

			if [ "$_check_ineff" = "1" ]; then
				if [ "$_mhz" -ge 370 ] && [ "$_mhz" -le 400 ]; then
					_ineff_384=$(( _ineff_384 + _dt ))
				elif [ "$_mhz" -ge 730 ] && [ "$_mhz" -le 760 ]; then
					_ineff_748=$(( _ineff_748 + _dt ))
				fi
				if [ "$_mhz" -ge 540 ] && [ "$_mhz" -le 2050 ]; then
					_sweet=$(( _sweet + _dt ))
				elif [ "$_mhz" -ge 2350 ]; then
					_high=$(( _high + _dt ))
				fi
			fi
		fi
	done < "$_after"

	if [ "$_total" -le 0 ]; then
		echo "  $_tag: 0 ticks recorded (idle/offline)"
		return
	fi

	_avg_mhz=$(( _weighted_khz / _total ))
	echo "  $_tag: total_ticks=$_total avg_freq=${_avg_mhz}MHz"
	if [ "$_check_ineff" = "1" ]; then
		_ineff_sum=$(( _ineff_384 + _ineff_748 ))
		_p384_x10=$(( _ineff_384 * 1000 / _total ))
		_p748_x10=$(( _ineff_748 * 1000 / _total ))
		_pineff_x10=$(( _ineff_sum * 1000 / _total ))
		_psweet_x10=$(( _sweet * 1000 / _total ))
		_phigh_x10=$(( _high * 1000 / _total ))
		echo "  $_tag bands: ineff_384=$(( _p384_x10 / 10 )).$(( _p384_x10 % 10 ))% ineff_748=$(( _p748_x10 / 10 )).$(( _p748_x10 % 10 ))% ineff_total=$(( _pineff_x10 / 10 )).$(( _pineff_x10 % 10 ))% | sweet_556_1996=$(( _psweet_x10 / 10 )).$(( _psweet_x10 % 10 ))% | high_2400+=$(( _phigh_x10 / 10 )).$(( _phigh_x10 % 10 ))%"
	fi

	while read -r _freq _mhz _dt; do
		_pct_x10=$(( _dt * 1000 / _total ))
		if [ "$_pct_x10" -ge 5 ]; then
			printf "    %4d MHz : %3d.%d%% (%d ticks)\n" "$_mhz" "$(( _pct_x10 / 10 ))" "$(( _pct_x10 % 10 ))" "$_dt"
		fi
	done < "$_lines"
}

echo "================================================================"
echo "CHAOS BENCH SUITE | label=$LABEL | date=$(date '+%Y-%m-%d %H:%M:%S')"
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
if [ "$WAKE_STATE" != "Awake" ]; then
	echo "  WARN: screen is NOT Awake ($WAKE_STATE); ColorOS caps max_freq and disables launcher rendering!"
fi
if [ "$(read_val /sys/kernel/sched_ext/state)" = "enabled" ] && [ -x "$CHAOS_BIN" ]; then
	echo "--- pre-bench chaos status ---"
	"$CHAOS_BIN" status || true
fi

echo ""
echo "=== [1/5] 15s Light-Load Power & OPP Distribution ==="
BAT_STAT=$(read_val /sys/class/power_supply/battery/status)
if [ "$BAT_STAT" = "Charging" ] || [ "$BAT_STAT" = "Full" ]; then
	echo "  NOTE: battery status=$BAT_STAT (USB/AC connected; mW reflects net bus current)"
fi

cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_pre1" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_pre1" 2>/dev/null || true

CELL_MULT=1
if [ -r /sys/class/oplus_chg/battery/battery_log_content ]; then
	# OnePlus 13 uses a 2S dual-cell series pack: voltage_now reports single-cell
	# (~4.3 V) while current_now reports series loop current (mA), so true pack
	# power = (vbat_max + vbat_min) * ibat ~= 2 * voltage_now * current_now.
	CELL_MULT=2
fi

SUM_MW=0
MIN_MW=999999
MAX_MW=0
SAMPLES=0
i=0
while [ "$i" -lt 15 ]; do
	RAW_CUR=$(read_val /sys/class/power_supply/battery/current_now)
	RAW_VOL=$(read_val /sys/class/power_supply/battery/voltage_now)
	if [ "$RAW_CUR" != "N/A" ] && [ "$RAW_VOL" != "N/A" ]; then
		ABS_CUR=$(abs_int "$RAW_CUR")
		ABS_VOL=$(abs_int "$RAW_VOL")
		if [ "$ABS_CUR" -gt 20000 ]; then
			MA=$(( ABS_CUR / 1000 ))
		else
			MA="$ABS_CUR"
		fi
		if [ "$ABS_VOL" -gt 20000 ]; then
			MV=$(( ABS_VOL / 1000 ))
		else
			MV="$ABS_VOL"
		fi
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

if [ "$SAMPLES" -gt 0 ]; then
	AVG_MW=$(( SUM_MW / SAMPLES ))
	echo "  power_15s: samples=$SAMPLES cell_mult=${CELL_MULT}x avg=${AVG_MW}mW min=${MIN_MW}mW max=${MAX_MW}mW"
else
	echo "  power_15s: battery sysfs unavailable"
fi
print_opp_delta "$TMP_DIR/p0_pre1" "$TMP_DIR/p0_post1" "policy0_C0" 1
print_opp_delta "$TMP_DIR/p6_pre1" "$TMP_DIR/p6_post1" "policy6_C1" 0

echo ""
echo "=== [2/5] 5-App Cold Start Latency ==="
CANDIDATES=${BENCH_APPS:-"com.android.settings com.coloros.calculator com.oneplus.calculator com.coloros.calendar com.android.calendar com.coloros.alarmclock com.android.deskclock com.coloros.filemanager com.oneplus.filemanager com.coloros.note com.oneplus.note com.android.contacts com.android.mms com.oplus.camera"}

APP_COUNT=0
COLD_SUM=0
for pkg in $CANDIDATES; do
	[ "$APP_COUNT" -lt 5 ] || break
	COMP=$(cmd package resolve-activity --brief "$pkg" 2>/dev/null | tail -n 1)
	case "$COMP" in
	*/*) ;;
	*) continue ;;
	esac
	am force-stop "$pkg" >/dev/null 2>&1 || true
	sleep 1
	OUT=$(am start -W -n "$COMP" 2>&1 || true)
	TT=$(echo "$OUT" | grep "TotalTime:" | head -n 1 | tr -dc '0-9')
	WT=$(echo "$OUT" | grep "WaitTime:" | head -n 1 | tr -dc '0-9')
	if [ -n "$TT" ]; then
		APP_COUNT=$(( APP_COUNT + 1 ))
		COLD_SUM=$(( COLD_SUM + TT ))
		printf "  [%d/5] %-28s TotalTime=%4dms WaitTime=%sms\n" "$APP_COUNT" "$pkg" "$TT" "${WT:-?}"
	fi
	sleep 1
	input keyevent KEYCODE_HOME >/dev/null 2>&1 || true
	sleep 1
done

if [ "$APP_COUNT" -gt 0 ]; then
	COLD_AVG=$(( COLD_SUM / APP_COUNT ))
	echo "  cold_start_summary: apps=$APP_COUNT sum=${COLD_SUM}ms avg=${COLD_AVG}ms"
else
	echo "  cold_start_summary: no launchable apps measured (screen locked?)"
fi

echo ""
echo "=== [3/5] Launcher Swipe Frame Metrics (gfxinfo) ==="
HOME_COMP=$(cmd package resolve-activity --brief -a android.intent.action.MAIN -c android.intent.category.HOME 2>/dev/null | tail -n 1)
LAUNCHER=$(echo "$HOME_COMP" | cut -d'/' -f1)
case "$LAUNCHER" in
*.*) ;;
*) LAUNCHER="com.android.launcher" ;;
esac
echo "  launcher: $LAUNCHER"

input keyevent KEYCODE_HOME >/dev/null 2>&1 || true
sleep 1
dumpsys gfxinfo "$LAUNCHER" reset >/dev/null 2>&1 || true

s=0
while [ "$s" -lt 6 ]; do
	input swipe 900 1200 180 1200 180 >/dev/null 2>&1 || true
	usleep 250000 2>/dev/null || sleep 1
	input swipe 180 1200 900 1200 180 >/dev/null 2>&1 || true
	usleep 250000 2>/dev/null || sleep 1
	s=$(( s + 1 ))
done
sleep 1

GFX_OUT="$TMP_DIR/gfxinfo.txt"
dumpsys gfxinfo "$LAUNCHER" > "$GFX_OUT" 2>&1 || true
grep -E "Total frames rendered:|Janky frames:|50th percentile:|90th percentile:|95th percentile:|99th percentile:" "$GFX_OUT" | sed 's/^/  /' || echo "  gfxinfo unavailable"

echo ""
echo "=== [4/5] 10s 8-Thread Multi-Core Throughput ==="
cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_pre4" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_pre4" 2>/dev/null || true

HASH_CMD="sha256sum"
if ! command -v sha256sum >/dev/null 2>&1; then
	HASH_CMD="md5sum"
fi

START_S=$(date +%s)
END_S=$(( START_S + 10 ))
PIDS=""
w=0
while [ "$w" -lt 8 ]; do
	(
		cnt=0
		while [ "$(date +%s)" -lt "$END_S" ]; do
			dd if=/dev/zero bs=65536 count=64 2>/dev/null | "$HASH_CMD" >/dev/null 2>&1
			cnt=$(( cnt + 1 ))
		done
		echo "$cnt" > "$TMP_DIR/w_$w"
	) &
	PIDS="$PIDS $!"
	w=$(( w + 1 ))
done

for pid in $PIDS; do
	wait "$pid" 2>/dev/null || true
done
ACTUAL_S=$(( $(date +%s) - START_S ))
if [ "$ACTUAL_S" -le 0 ]; then ACTUAL_S=10; fi

cp /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state "$TMP_DIR/p0_post4" 2>/dev/null || true
cp /sys/devices/system/cpu/cpufreq/policy6/stats/time_in_state "$TMP_DIR/p6_post4" 2>/dev/null || true

TOT_ITERS=0
PER_W=""
w=0
while [ "$w" -lt 8 ]; do
	v=0
	if [ -r "$TMP_DIR/w_$w" ]; then
		v=$(cat "$TMP_DIR/w_$w" 2>/dev/null || echo 0)
	fi
	TOT_ITERS=$(( TOT_ITERS + v ))
	PER_W="$PER_W $v"
	w=$(( w + 1 ))
done

TOT_MIB=$(( TOT_ITERS * 4 ))
MIB_PER_S=$(( TOT_MIB / ACTUAL_S ))
echo "  throughput_10s ($HASH_CMD): total_iters=$TOT_ITERS (${TOT_MIB}MiB in ${ACTUAL_S}s => ${MIB_PER_S} MiB/s)"
echo "  per_worker_iters:$PER_W"
print_opp_delta "$TMP_DIR/p0_pre4" "$TMP_DIR/p0_post4" "policy0_C0_load" 1
print_opp_delta "$TMP_DIR/p6_pre4" "$TMP_DIR/p6_post4" "policy6_C1_load" 0

echo ""
echo "=== [5/5] dmesg -r Health Check & Post-Bench State ==="
DMESG_F="$TMP_DIR/dmesg.txt"
dmesg -r > "$DMESG_F" 2>/dev/null || dmesg > "$DMESG_F" 2>/dev/null || true

cnt_pat() {
	_c=$(grep -c -E "$1" "$DMESG_F" 2>/dev/null || true)
	echo "${_c:-0}"
}

C_OOPS=$(cnt_pat "Internal error:|Oops|Unable to handle kernel")
C_BUG=$(cnt_pat "kernel BUG at|BUG:|WALT BUG")
C_LOCKUP=$(cnt_pat "soft lockup|hard LOCKUP|rcu_sched.*detected stalls|hung_task")
C_SCX_ERR=$(cnt_pat "sched_ext:.*(exit|error|watchdog|stall|rejected)")

echo "  dmesg_lines=$(wc -l < "$DMESG_F" 2>/dev/null | tr -d ' ') oops=$C_OOPS bug=$C_BUG lockup=$C_LOCKUP scx_err=$C_SCX_ERR"
echo "  scx_post: state=$(read_val /sys/kernel/sched_ext/state) nr_rejected=$(read_val /sys/kernel/sched_ext/nr_rejected)"
if [ "$(read_val /sys/kernel/sched_ext/state)" = "enabled" ] && [ -x "$CHAOS_BIN" ]; then
	echo "--- post-bench chaos status ---"
	"$CHAOS_BIN" status || true
fi
echo "================================================================"
echo "BENCH COMPLETE | label=$LABEL"
echo "================================================================"
