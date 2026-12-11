#!/system/bin/sh
# ColorOS starts oplusHmbirdBpfManager (/system_ext/etc/init/oplusHmbirdBpfManager.rc) when
# ro.kernel.version=6.18, sys.boot_completed=1 and sys.oplus.hmbird.manager.enable=1. The 6.18 path
# needs the HMBird plugin, libhmbirdm.so (/apex/vendor.oplus.hmbird or /system_ext/lib64), which the
# OnePlus 13's ROM does not have: on the stock 6.6 kernel the service never starts. Here it exited
# at once and init restarted it, hundreds of times a boot, and each "updatable process crashing"
# ran flags_health_check, which resets Android's server-pushed feature flags.
# OnePlus' own scheduler module (oplus_bsp_sched_ext) runs as on the stock kernel either way.
until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 2; done
for i in 1 2 3 4 5; do
	setprop sys.oplus.hmbird.manager.enable 0 2> /dev/null || /data/adb/ksu/bin/resetprop sys.oplus.hmbird.manager.enable 0
	stop oplusHmbirdBpfManager 2> /dev/null || setprop ctl.stop oplusHmbirdBpfManager
	sleep 3
	[ "$(getprop init.svc.oplusHmbirdBpfManager)" = stopped ] && break
done
