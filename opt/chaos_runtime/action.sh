#!/system/bin/sh
# KernelSU Action button: re-apply live cpuctl/RA tunings and print current runtime status.
MODDIR=${0%/*}
echo "=== Chaos Runtime Tuner v1.0 ==="
echo "isa_features : $(getprop dalvik.vm.isa.arm64.features)"
echo "downgrade_d  : $(getprop pm.dexopt.downgrade_after_inactive_days)"
echo "traced_en    : $(getprop persist.traced.enable)"
echo "bg_uclamp    : $(cat /dev/cpuctl/background/cpu.uclamp.max 2>/dev/null) shares=$(cat /dev/cpuctl/background/cpu.shares 2>/dev/null) (stock)"
echo "lbg_uclamp   : $(cat /dev/cpuctl/l-background/cpu.uclamp.max 2>/dev/null) shares=$(cat /dev/cpuctl/l-background/cpu.shares 2>/dev/null)"
echo "log_uclamp   : $(cat /dev/cpuctl/log/cpu.uclamp.max 2>/dev/null) shares=$(cat /dev/cpuctl/log/cpu.shares 2>/dev/null)"
echo "dex_uclamp   : $(cat /dev/cpuctl/dex2oat/cpu.uclamp.max 2>/dev/null) shares=$(cat /dev/cpuctl/dex2oat/cpu.shares 2>/dev/null)"
echo "sda_ra_kb    : $(cat /sys/block/sda/queue/read_ahead_kb 2>/dev/null) dm86_ra_kb=$(cat /sys/block/dm-86/queue/read_ahead_kb 2>/dev/null) (stock 512)"
echo "mthp_16k     : $(cat /sys/kernel/mm/transparent_hugepage/hugepages-16kB/enabled 2>/dev/null)"
echo "Tip: after rebooting with lse active, run: sh $MODDIR/reopt_apps.sh"
