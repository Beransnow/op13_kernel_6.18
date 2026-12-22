// SPDX-License-Identifier: GPL-2.0
/* bbmprobe: read-only MIDR/REVIDR/BBM probe (returns -EAGAIN so it never stays loaded). */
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
