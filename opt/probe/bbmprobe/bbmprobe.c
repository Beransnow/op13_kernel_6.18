// SPDX-License-Identifier: GPL-2.0
/*
 * bbmprobe: read-only probe of each CPU's break-before-make support level.
 * Prints MIDR, REVIDR and ID_AA64MMFR2_EL1 (BBM = bits [55:52]) for every online CPU, then
 * its init returns -EAGAIN so the module never stays loaded.
 *
 * The evidence for opt/common_fix.py's BBML2 experiment: on the OnePlus 13 all 8 Oryon cores
 * (MIDR 0x514f0014 x6, 0x513f0014 x2) report BBM = 2. Build it against the build's kernel and
 * load it once (insmod fails with -EAGAIN by design; the lines are in dmesg):
 *
 *   . scripts/env.sh && "${KMAKE[@]}" M=$PWD/opt/probe/bbmprobe modules
 *   adb push opt/probe/bbmprobe/bbmprobe.ko /data/local/tmp/ && adb shell su -c insmod /data/local/tmp/bbmprobe.ko
 */
#include <linux/module.h>
#include <linux/smp.h>
#include <linux/cpumask.h>
#include <asm/sysreg.h>
#include <asm/cputype.h>

static void probe_one(void *unused)
{
	u64 mmfr2 = read_sysreg_s(SYS_ID_AA64MMFR2_EL1);
	u64 midr = read_cpuid_id();
	u64 revidr = read_sysreg(revidr_el1);

	pr_info("bbmprobe: cpu%d midr=%#llx revidr=%#llx mmfr2=%#llx bbm=%llu\n",
		smp_processor_id(), midr, revidr, mmfr2, (mmfr2 >> 52) & 0xf);
}

static int __init bbmprobe_init(void)
{
	int cpu;

	for_each_online_cpu(cpu)
		smp_call_function_single(cpu, probe_one, NULL, 1);
	return -EAGAIN;	/* done: do not stay loaded */
}

module_init(bbmprobe_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("read-only BBM level probe");
