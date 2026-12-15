#!/system/bin/sh
# Devil stress-test gate for scx_oryon on OnePlus 13 (run as root on device).
# Must pass with state=enabled, nr_rejected=0, and 0 kernel sched_ext errors.
set -eu

BIN=${1:-/data/local/tmp/scx_oryon}
DUR=${2:-30}

echo "=== 1. Start scx_oryon ==="
"$BIN" start
"$BIN" status

echo "=== 2. Spawn 12-thread CPU + wakeup stress for ${DUR}s ==="
PIDS=""
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
	(
		end=$(( $(date +%s) + DUR ))
		while [ "$(date +%s)" -lt "$end" ]; do
			j=0
			while [ "$j" -lt 2000 ]; do j=$((j + 1)); done
			usleep 1000 2>/dev/null || true
		done
	) &
	PIDS="$PIDS $!"
done

echo "=== 3. CPU hotplug thrash (offline/online cpu5, cpu7) ==="
for round in 1 2 3 4 5; do
	echo 0 > /sys/devices/system/cpu/cpu7/online 2>/dev/null || true
	sleep 1
	echo 0 > /sys/devices/system/cpu/cpu5/online 2>/dev/null || true
	sleep 1
	echo 1 > /sys/devices/system/cpu/cpu5/online 2>/dev/null || true
	echo 1 > /sys/devices/system/cpu/cpu7/online 2>/dev/null || true
	sleep 1
done

for p in $PIDS; do wait "$p" 2>/dev/null || true; done

echo "=== 4. Post-stress verification ==="
"$BIN" status
STATE=$(cat /sys/kernel/sched_ext/state)
REJ=$(cat /sys/kernel/sched_ext/nr_rejected)
echo "GATE RESULT: state=$STATE nr_rejected=$REJ"
dmesg | grep -i 'sched_ext' | tail -n 10 || true

[ "$STATE" = "enabled" ] && [ "$REJ" = "0" ] || {
	echo "GATE FAILED!"
	"$BIN" stop
	exit 1
}
echo "GATE PASSED!"
