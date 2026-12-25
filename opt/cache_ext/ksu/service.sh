#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/bin/cache_extd"

# Wait for boot completion and /proc/cache_ext kernel support
while [ "$(getprop sys.boot_completed)" != "1" ]; do
	sleep 2
done

# Enable ARM64 CONTPTE 64KB mTHP engine when kernel carries 0038 order-4 PCP + kcompactd
if [ -w /proc/sys/vm/compact_target_order ]; then
	echo 4 > /proc/sys/vm/compact_target_order 2>/dev/null || true
	echo 5000 > /proc/sys/vm/watermark_boost_factor 2>/dev/null || true
	echo 25 > /proc/sys/vm/compaction_proactiveness 2>/dev/null || true
	[ -w /sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled ] && \
		echo always > /sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled 2>/dev/null || true
fi

[ -r /proc/cache_ext ] || exit 0
[ -x "$BIN" ] || exit 0

pkill -x cache_extd 2>/dev/null || true
sleep 1
nohup "$BIN" >/dev/null 2>&1 &
