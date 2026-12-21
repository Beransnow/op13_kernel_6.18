#!/system/bin/sh
# KernelSU Action: re-apply v2.1 tunings and print status.
MODDIR=${0%/*}
sh "$MODDIR/service.sh" --now
THP=/sys/kernel/mm/transparent_hugepage
echo "=== Chaos Runtime Tuner v2.1 ==="
echo "thp/16k      : $(cat $THP/enabled 2>/dev/null) / $(cat $THP/hugepages-16kB/enabled 2>/dev/null)"
echo "mglru/memcmp : $(cat /sys/kernel/mm/lru_gen/enabled 2>/dev/null) / dedup=$(cat /sys/kernel/mm/memcomp/dedup_enable 2>/dev/null)"
echo "gpu          : min=$(cat /sys/class/kgsl/kgsl-3d0/min_clock_mhz 2>/dev/null)MHz clk=$(cat /sys/class/kgsl/kgsl-3d0/clock_mhz 2>/dev/null)MHz idle=$(cat /sys/class/kgsl/kgsl-3d0/idle_timer 2>/dev/null)ms busmon_min=$(cat /sys/class/devfreq/kgsl-busmon/min_freq 2>/dev/null)"
echo "net          : qdisc=$(cat /proc/sys/net/core/default_qdisc 2>/dev/null) wlan0_rps=$(cat /sys/class/net/wlan0/queues/rx-0/rps_cpus 2>/dev/null) rfc=$(cat /sys/class/net/wlan0/queues/rx-0/rps_flow_cnt 2>/dev/null)"
echo "trim         : ostats=$(getprop init.svc.ostats_tpd) bt_hci=$(getprop persist.sys.oplus.bt.cache_hcilog_mode)/$(getprop persist.bluetooth.btsnooplogmode) lpm=$(cat /proc/oplus_lpm/oplus_irq_hook_on 2>/dev/null)/$(cat /proc/oplus_lpm/oplus_alarmtimer_hook_on 2>/dev/null) iostats=$(cat /sys/block/sda/queue/iostats 2>/dev/null)"
echo "uclamp/cg    : top.ls=$(cat /dev/cpuctl/top-app/cpu.uclamp.latency_sensitive 2>/dev/null) lbg=$(cat /dev/cpuctl/l-background/cpu.uclamp.max 2>/dev/null) log=$(cat /dev/cpuctl/log/cpu.uclamp.max 2>/dev/null) dex=$(cat /dev/cpuctl/dex2oat/cpu.uclamp.max 2>/dev/null)"
echo "art/render   : isa=$(getprop dalvik.vm.isa.arm64.features) usap=$(getprop dalvik.vm.usap_pool_enabled) re=$(getprop debug.renderengine.backend)"
echo "trace/gms    : traced=$(getprop persist.traced.enable) gms=$(getprop persist.sys.oplus.gservicesRestricted)/$(getprop persist.sys.oplus.dns_proxyd)"
