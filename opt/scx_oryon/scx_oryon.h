/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_oryon: zero-babysit, ultra-low-overhead sched_ext BPF scheduler tailored
 * for Snapdragon 8 Elite (SM8750 Oryon 2+6, dual 12 MiB L2 clusters) + Android 17.
 */
#ifndef __SCX_ORYON_H
#define __SCX_ORYON_H

#define ORYON_NR_CPUS		8
#define ORYON_C0_START		0
#define ORYON_C0_END		5	/* 6x Perf @ 3.53 GHz, shared 12 MiB L2, cap 836 */
#define ORYON_C1_START		6
#define ORYON_C1_END		7	/* 2x Prime @ 4.09+ GHz, shared 12 MiB L2, cap 1024 */
#define ORYON_C0_MASK		0x3fU
#define ORYON_C1_MASK		0xc0U
#define ORYON_PACK_MASK		0x03U	/* cpu0-1 for light-load / idle packing */

#define ORYON_PIN_DIR		"/sys/fs/bpf/scx_oryon"
#define ORYON_PIN_LINK		"/sys/fs/bpf/scx_oryon/link"
#define ORYON_PIN_STATS		"/sys/fs/bpf/scx_oryon/stats"

/* Custom DSQ IDs (SCX_DSQ_GLOBAL handles all narrow-cpumask tasks safely). */
enum oryon_dsq_id {
	DSQ_C0_CRIT = 0,
	DSQ_C0_NORM = 1,
	DSQ_C1_CRIT = 2,
	DSQ_C1_NORM = 3,
};

/* Per-CPU telemetry counters (BPF_MAP_TYPE_PERCPU_ARRAY). */
enum oryon_stat_idx {
	STAT_LOCAL_FAST = 0,	/* Direct select_cpu -> SCX_DSQ_LOCAL (skip enqueue/dispatch) */
	STAT_L2_HIT,		/* Placed on same L2 cluster as prev_cpu */
	STAT_ENQ_C0_CRIT,
	STAT_ENQ_C0_NORM,
	STAT_ENQ_C1_CRIT,
	STAT_ENQ_C1_NORM,
	STAT_ENQ_GLOBAL,	/* Narrow-cpumask / fallback safe dispatch */
	STAT_C1_PROMOTE,	/* Promoted to Prime cluster */
	STAT_C1_STEAL,		/* C1 helped drain C0 critical queue */
	STAT_PACK_HIT,		/* Light-load packing onto cpu0-1 */
	STAT_WAKER_INHERIT,	/* Criticality inherited from waker */
	STAT_NR,
};

#endif /* __SCX_ORYON_H */
