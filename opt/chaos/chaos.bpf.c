// SPDX-License-Identifier: GPL-2.0
/*
 * chaos.bpf.c - General-purpose, multi-scenario sched_ext BPF scheduler (v2.1)
 * for Snapdragon 8 Elite (SM8750 Oryon 2+6: C0=cpu0..5 cap=836 max=3532 MHz,
 * C1=cpu6..7 cap=1024 max=4089 MHz, dual 12 MiB L2 clusters) paired with
 * built-in cpufreq_chaos.
 *
 * v2.1 hardware-calibrated upgrades (from Run #128 A/B baseline):
 *  - Remove unconditional C1 idle perf floor; apply c1_min_perf only when
 *    demand >= c1_demote_util so idle C1 rests at 1017 MHz (not 1401/1958 MHz).
 *  - Gate C1 anti-ping-pong stay window on active util (>= c1_demote_util / 2)
 *    and only stamp c1_enter_ts on promoted tasks (never glue transient T0
 *    overflow bursts to C1 for 48 ms).
 *  - Tighten Tier 0 direct classification: drop nice=0 short top-app threads
 *    from Tier 0 -> Tier 1 (low-latency vtime lead, NO perf floor) and tighten
 *    kthread nice cutoff from -8 to -10. Add T0 reason breakdown counters.
 *  - Classify non-kthread, non-latency-sensitive, umin=0 tasks restricted away
 *    from C1 by Android cpuset (0-5 / 0-3) as Tier 3 background (hot-tunable
 *    via t3_cpuset_bg).
 *  - Soften single-tick saturation ramp (+25% + 80 vs +50% + 128) and drop
 *    dur>=3.5ms preemption boost so brief launcher blips stay near 556-1152 MHz
 *    while real sustained load still reaches full OPP within ~3 ticks (12 ms).
 *  - Bound vtime upper drift (+VTIME_MAX_LAG_NS) across cluster migrations.
 *  - Add 250 us kfunc rate-limit gate in update_cpuperf() to slash dvfs_set
 *    churn (exempting idle drop to 0, max cap, and sharp +128 upward jumps).
 */
#include <scx/common.bpf.h>
#include "chaos.h"

char _license[] SEC("license") = "GPL";

#define CHAOS_PF_KTHREAD	0x00200000U
#define CHAOS_SCHED_BATCH	3U
#define CHAOS_SCHED_IDLE	5U
#define CHAOS_DEFAULT_PRIO	120

#define UTIL_WINDOW_NS		(16000000ULL)	/* 16 ms window (~WALT responsiveness) */
#define MAX_DUR_CLAMP_NS	(32000000ULL)	/* Guard against suspend/clock jumps */
#define VTIME_MAX_LAG_NS	(8000000ULL)	/* 8 ms max sleep credit & drift bound */
#define VTIME_T0_CREDIT_NS	(2500000ULL)	/* 2.5 ms priority lead for Tier 0 */
#define VTIME_T1_CREDIT_NS	(1000000ULL)	/* 1.0 ms priority lead for Tier 1 bursts */
#define SLICE_T1_NS		(3500000ULL)	/* 3.5 ms slice for Tier 1 short bursts */
#define SLICE_T3_NS		(2500000ULL)	/* 2.5 ms slice for Tier 3 background */
#define DVFS_MIN_INTERVAL_NS	(250000ULL)	/* 250 us fast upward ramp gate */
#define DVFS_DOWN_INTERVAL_NS	(2000000ULL)	/* 2 ms downward non-zero gate (down_rate_limit=4ms) */
#define C1_IDLE_FLUSH_NS	(5000000ULL)	/* 5 ms C0->C1 idle-latch flush (>4ms down_delay) */
#define EVAL_DEDUP_TTL_NS	(50000ULL)	/* 50 us select_cpu->enqueue eval_task dedup */
#define TASK_HINTS_TTL_NS	(250000ULL)	/* 250 us select_cpu->enqueue tg hint dedup */
#define VENDOR_THINT_TTL_NS	(4000000ULL)	/* 4 ms per-task vendor hint cache */
#define VENDOR_FHINT_TTL_NS	(1000000ULL)	/* 1 ms per-CPU vendor frame hint cache */

/* Weak vendor semantic sensor kfuncs (exported by Run #129+ 0026 patch). */
extern u64 scx_bpf_chaos_task_hint(const struct task_struct *p) __ksym __weak;
extern u64 scx_bpf_chaos_frame_hint(u32 cluster_id) __ksym __weak;

/* Exact ColorOS bitmasks from sa_common.h & frame_group.c. */
#define CHAOS_SA_LIGHT		(1U << 0)
#define CHAOS_SA_HEAVY		(1U << 1)
#define CHAOS_SA_ANIMATOR	(1U << 2)
#define CHAOS_SA_LISTPICK	(1U << 3)
#define CHAOS_SA_SWIFT		(1U << 14)
#define CHAOS_SA_CRIT_MASK	(CHAOS_SA_LIGHT | CHAOS_SA_HEAVY | CHAOS_SA_ANIMATOR | \
				 CHAOS_SA_LISTPICK | CHAOS_SA_SWIFT)
#define CHAOS_SA_HEAVY_MASK	(CHAOS_SA_HEAVY | CHAOS_SA_ANIMATOR)

#define CHAOS_IM_SF		(1U << 1)
#define CHAOS_IM_RE		(1U << 3)
#define CHAOS_IM_CAM		(1U << 5)
#define CHAOS_IM_AUDIO		(1U << 6)
#define CHAOS_IM_LAUNCHER	(1U << 8)
#define CHAOS_IM_CRIT_MASK	(CHAOS_IM_SF | CHAOS_IM_RE | CHAOS_IM_CAM | \
				 CHAOS_IM_AUDIO | CHAOS_IM_LAUNCHER)

#define CHAOS_FBG_COMP		(1U << 3)
#define CHAOS_FBG_GAME		(1U << 4)
#define CHAOS_FBG_IME		(1U << 5)
#define CHAOS_FBG_CRIT_MASK	(CHAOS_FBG_COMP | CHAOS_FBG_GAME | CHAOS_FBG_IME)

/* frame_hint active_mask / pref_mask bits (enum FRAME_GROUP_ID: SF=2, GAME=3, IME=4). */
#define CHAOS_FBG_GRP_SF	(1U << 2)
#define CHAOS_FBG_GRP_GAME	(1U << 3)
#define CHAOS_FBG_GRP_IME	(1U << 4)
#define CHAOS_FBG_GRP_CRIT_MASK	(CHAOS_FBG_GRP_SF | CHAOS_FBG_GRP_GAME | CHAOS_FBG_GRP_IME)

/* Compile-time fallback defaults (mirrors PROFILE_AUTO, v4.0 adaptive). */
static const struct chaos_cfg default_cfg = {
	.profile_id        = PROFILE_AUTO,
	.headroom_pct      = 106,
	.c0_t0_floor       = 0,		/* Whisper-cool idle; surges dynamically on active frame */
	.c1_min_perf       = 0,
	.c1_promote_util   = 760,
	.c1_demote_util    = 520,
	.c1_promote_uclamp = 560,
	.c1_stay_ms        = 28,
	.t0_uclamp_min     = 128,
	.t1_burst_us       = 1500,
	.t3_uclamp_max     = 512,
	.t3_perf_cap       = 520,
	.slice_t0_us       = 3000,
	.slice_t2_us       = 5000,
	.slice_c1_us       = 6000,
	.crit_inherit_ms   = 8,
	.pack_util_thresh  = 240,
	.pack_enable       = 1,
	.c1_overflow_t0    = 1,
	.dvfs_deadband     = 24,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
};

UEI_DEFINE(uei);

static u64 vtime_c0;
static u64 vtime_c1;
static u32 online_mask = 0xffU;
static u32 rt_busy_mask;		/* Bitmask of CPUs preempted by RT/DL/STOP */
static u32 hotplug_gen = 1U;		/* Bumped on cpu_online/cpu_offline */
static u32 cpu_t3_mask;			/* Bitmask of CPUs currently running Tier 3 BG */
static u32 c1_busy_mask;		/* Bitmask of C1 cores currently running SCX tasks */
static u32 cpu_flush_mask;		/* Per-CPU one-shot self-flush cpuperf(0) mask */
static u64 init_flush_ts;		/* Post-attach 8-CPU cpuperf_target(1024->0) sweep ts */
static u64 c1_idle_flush_ts;		/* Deferred C1 idle-drop flush timestamp for C0 tick */

struct task_ctx {
	u64 vtime;			/* Per-task virtual time */
	u64 last_run_ts;		/* Timestamp when task started running */
	u64 last_stop_ts;		/* Timestamp when task stopped */
	u64 win_start_ns;		/* 16 ms cumulative busy window start (Track A) */
	u64 win_busy_ns;		/* Accumulated runtime in current 16 ms window */
	u64 run_avg_ns;			/* EWMA single execution burst */
	u64 c1_enter_ts;		/* Anti-ping-pong timestamp for Prime stay */
	u64 inherit_until_ts;		/* Deadline of 1-hop inherited Tier 0 boost */
	u64 enq_ts;			/* Wakeup/enqueue timestamp for latency histogram */
	u64 vendor_thint;		/* Cached scx_bpf_chaos_task_hint(p) */
	u64 vendor_thint_ts;		/* Timestamp of last vendor task hint read */
	u64 hints_ts;			/* Timestamp of last tg uclamp/lat_sens read */
	u64 eval_ts;			/* Timestamp of last eval_task() */
	u32 util_ewma;			/* System-normalized task util (0..1024) */
	u32 cpumask_gen;		/* Matches hotplug_gen when cached flags valid */
	u16 uclamp_min;			/* Cached effective uclamp_min (0..1024) */
	u16 uclamp_max;			/* Cached effective uclamp_max (0..1024) */
	u8  last_cluster;		/* 0 = C0, 1 = C1 */
	u8  tier;			/* Last evaluated enum chaos_tier */
	u8  t0_direct;			/* 1 = direct Tier 0 (eligible to grant 1-hop) */
	u8  allows_c0;			/* Cached: allows all online C0 CPUs */
	u8  allows_c1;			/* Cached: allows all online C1 CPUs */
	u8  vendor_hot;			/* Cached: ColorOS UX/IM/FBG critical task */
	u8  lat_sens;			/* Cached: task_group latency_sensitive flag */
	u8  last_want_c1;		/* Cached want_c1 from last eval_task() */
};

struct cpu_ctx {
	u64 win_start_ns;		/* Current 16 ms aggregation window start */
	u64 last_busy_ts;		/* Last timestamp CPU began or accounted busy time */
	u64 busy_ns;			/* Accumulated busy ns in current window */
	u64 last_idle_ts;		/* Timestamp CPU entered idle */
	u64 last_perf_ts;		/* Last scx_bpf_cpuperf_set() timestamp */
	u64 fhint_any;			/* Cached scx_bpf_chaos_frame_hint(U32_MAX) */
	u64 fhint_any_ts;		/* Timestamp of last fhint_any read */
	u64 fhint_c1;			/* Cached scx_bpf_chaos_frame_hint(1) */
	u64 fhint_c1_ts;		/* Timestamp of last fhint_c1 read */
	u32 util_ewma;			/* Per-CPU aggregated util (0..1024, sys scale) */
	u32 last_perf;			/* Last scx_bpf_cpuperf_set() target */
	u32 disp_seq;			/* Anti-starvation fair-drain dispatch counter */
	u8  is_busy;
	u8  cur_tier;			/* Cached local tier (0=other/idle, 2=T2, 3=T3) */
	u8  pad[2];
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(struct chaos_cfg));
	__uint(max_entries, 1);
} cfg SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_stor SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(struct cpu_ctx));
	__uint(max_entries, 1);
} cpu_stor SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, STAT_NR);
} stats SEC(".maps");

static __always_inline void stat_inc(u32 idx)
{
	u64 *v = bpf_map_lookup_elem(&stats, &idx);

	if (v)
		(*v)++;
}

static __always_inline void stat_inc_tier(u8 tier)
{
	if (tier == TIER_INTERACTIVE)
		stat_inc(STAT_TIER0);
	else if (tier == TIER_BURST)
		stat_inc(STAT_TIER1);
	else if (tier == TIER_BACKGROUND)
		stat_inc(STAT_TIER3);
	else
		stat_inc(STAT_TIER2);
}

static __always_inline bool is_c1_cpu(s32 cpu)
{
	return cpu >= CHAOS_C1_START && cpu <= CHAOS_C1_END;
}

static __always_inline bool is_c0_cpu(s32 cpu)
{
	return cpu >= CHAOS_C0_START && cpu <= CHAOS_C0_END;
}

static __always_inline const struct chaos_cfg *get_cfg(void)
{
	u32 zero = 0;
	struct chaos_cfg *c = bpf_map_lookup_elem(&cfg, &zero);

	if (c && c->headroom_pct >= 100)
		return c;
	return &default_cfg;
}

static __always_inline struct task_ctx *get_tctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_stor, p, 0, 0);
}

static __always_inline struct cpu_ctx *get_cctx(void)
{
	u32 zero = 0;

	return bpf_map_lookup_elem(&cpu_stor, &zero);
}

static __always_inline u64 read_vendor_task_hint(struct task_struct *p,
						 struct task_ctx *tctx, u64 now)
{
	if (!bpf_ksym_exists(scx_bpf_chaos_task_hint))
		return 0;

	if (tctx && tctx->vendor_thint_ts && now >= tctx->vendor_thint_ts &&
	    (now - tctx->vendor_thint_ts) < VENDOR_THINT_TTL_NS)
		return tctx->vendor_thint;

	u64 val = scx_bpf_chaos_task_hint(p);

	if (tctx) {
		tctx->vendor_thint = val;
		tctx->vendor_thint_ts = now;
	}
	return val;
}

static __always_inline u64 read_vendor_frame_hint(struct cpu_ctx *cctx,
						  u32 cluster_id, u64 now)
{
	if (!bpf_ksym_exists(scx_bpf_chaos_frame_hint))
		return 0;

	if (!cctx)
		cctx = get_cctx();

	if (cctx) {
		if (cluster_id == 1) {
			if (cctx->fhint_c1_ts && now >= cctx->fhint_c1_ts &&
			    (now - cctx->fhint_c1_ts) < VENDOR_FHINT_TTL_NS)
				return cctx->fhint_c1;
			u64 val = scx_bpf_chaos_frame_hint(1);

			cctx->fhint_c1 = val;
			cctx->fhint_c1_ts = now;
			return val;
		}
		if (cctx->fhint_any_ts && now >= cctx->fhint_any_ts &&
		    (now - cctx->fhint_any_ts) < VENDOR_FHINT_TTL_NS)
			return cctx->fhint_any;
		u64 val = scx_bpf_chaos_frame_hint(cluster_id);

		cctx->fhint_any = val;
		cctx->fhint_any_ts = now;
		return val;
	}
	return scx_bpf_chaos_frame_hint(cluster_id);
}

static __always_inline void record_t0_latency(u64 lat_ns)
{
	if (lat_ns < 50000ULL)
		stat_inc(STAT_LAT_LT50);
	else if (lat_ns < 200000ULL)
		stat_inc(STAT_LAT_LT200);
	else if (lat_ns < 500000ULL)
		stat_inc(STAT_LAT_LT500);
	else if (lat_ns < 2000000ULL)
		stat_inc(STAT_LAT_LT2M);
	else if (lat_ns < 8000000ULL)
		stat_inc(STAT_LAT_LT8M);
	else
		stat_inc(STAT_LAT_GE8M);
}

/*
 * Current frequency-scaled capacity of @cpu in system-normalized units:
 * C0 ranges [~104..836], C1 ranges [~128..1024].
 */
static __always_inline u32 cpu_cap_cur(s32 cpu)
{
	u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
	u32 fscale = scx_bpf_cpuperf_cur(cpu);

	if (fscale < 128)
		fscale = 128;
	else if (fscale > SCX_CPUPERF_ONE)
		fscale = SCX_CPUPERF_ONE;

	return (cluster_cap * fscale) >> 10;
}

/*
 * Read effective uclamp_min, uclamp_max (0..1024), and Android task_group
 * latency_sensitive flag.  Extract tg uclamp values into scalar locals right
 * after bpf_probe_read_kernel so LLVM cannot merge stack & trusted pointers
 * into one load insn (which the BPF verifier rejects).
 */
static __always_inline void read_task_hints(struct task_struct *p,
					    struct task_ctx *tctx, u64 now,
					    u32 *out_umin, u32 *out_umax,
					    bool *out_lat_sens)
{
	u32 umin, umax = 1024;
	u32 tg_min = 0, tg_max = 0;
	bool lat_sens = false;

	/*
	 * Fast path: reuse cached tg uclamp/lat_sens within 2 ms (eliminates
	 * duplicate bpf_probe_read_kernel across select_cpu -> enqueue pairs),
	 * while still honoring instant per-task active uclamp overrides.
	 */
	if (tctx && tctx->hints_ts && now >= tctx->hints_ts &&
	    (now - tctx->hints_ts) < TASK_HINTS_TTL_NS) {
		umin = p->uclamp[0].active ? p->uclamp[0].value : tctx->uclamp_min;
		umax = p->uclamp[1].active ? p->uclamp[1].value
					   : (tctx->uclamp_max ? tctx->uclamp_max : 1024);
		if (umin > 1024)
			umin = 1024;
		if (umax == 0 || umax > 1024)
			umax = 1024;
		*out_umin = umin;
		*out_umax = umax;
		*out_lat_sens = tctx->lat_sens != 0;
		return;
	}

	struct task_group *tg = BPF_CORE_READ(p, sched_task_group);

	if (tg) {
		struct task_group *parent = BPF_CORE_READ(tg, parent);

		lat_sens = BPF_CORE_READ(tg, latency_sensitive) != 0;
		/*
		 * Mirror kernel/sched/core.c uclamp_tg_restrict():
		 * root_task_group (parent == NULL) holds sysctl defaults
		 * (uclamp_min=1024, uclamp_max=1024) and MUST be ignored,
		 * otherwise every kthread / root-cgroup task looks like umin=1024!
		 */
		if (parent && !(p->flags & CHAOS_PF_KTHREAD) &&
		    (!p->uclamp[0].active || !p->uclamp[1].active)) {
			struct uclamp_se tg_uc[2] = {};

			if (bpf_probe_read_kernel(&tg_uc, sizeof(tg_uc),
						  &tg->uclamp[0]) == 0) {
				tg_min = tg_uc[0].value;
				tg_max = tg_uc[1].value;
			}
		}
	}

	if (p->uclamp[0].active) {
		umin = p->uclamp[0].value;
	} else {
		umin = p->uclamp_req[0].value;
		if (tg_min > umin)
			umin = tg_min;
		if (tg_max > 0 && tg_max < umin)
			umin = tg_max;
	}

	if (p->uclamp[1].active) {
		umax = p->uclamp[1].value;
	} else {
		u32 req_max = p->uclamp_req[1].value;

		if (req_max > 0 && req_max < umax)
			umax = req_max;
		if (tg_max > 0 && tg_max < umax)
			umax = tg_max;
	}

	if (umin > 1024)
		umin = 1024;
	if (umax == 0 || umax > 1024)
		umax = 1024;

	if (tctx) {
		tctx->lat_sens = lat_sens ? 1 : 0;
		tctx->hints_ts = now;
	}
	*out_umin = umin;
	*out_umax = umax;
	*out_lat_sens = lat_sens;
}

/*
 * Recompute per-task cluster cpumask allowances and cache them in @tctx.
 * Called on rare set_cpumask() updates and once per hotplug generation change,
 * turning hot-path checks in select_cpu/enqueue into O(1) byte reads.
 */
static __always_inline void update_cpumask_cache(struct task_struct *p,
						 const struct cpumask *mask,
						 struct task_ctx *tctx,
						 bool trust_nr_allowed)
{
	u32 om = __sync_fetch_and_add(&online_mask, 0);
	u32 om0 = om & CHAOS_C0_MASK;
	u32 om1 = om & CHAOS_C1_MASK;
	bool c0 = (om0 != 0);
	bool c1 = (om1 != 0);

	if (trust_nr_allowed && p->nr_cpus_allowed >= CHAOS_NR_CPUS) {
		/* All CPUs allowed. */
	} else {
		if (c0) {
			if (trust_nr_allowed && p->nr_cpus_allowed < 4) {
				c0 = false;
			} else {
				#pragma unroll
				for (s32 c = CHAOS_C0_START; c <= CHAOS_C0_END; c++) {
					if ((om0 & (1U << c)) && !bpf_cpumask_test_cpu(c, mask)) {
						c0 = false;
						break;
					}
				}
			}
		}
		if (c1) {
			#pragma unroll
			for (s32 c = CHAOS_C1_START; c <= CHAOS_C1_END; c++) {
				if ((om1 & (1U << c)) && !bpf_cpumask_test_cpu(c, mask)) {
					c1 = false;
					break;
				}
			}
		}
	}

	if (tctx) {
		tctx->allows_c0 = c0 ? 1 : 0;
		tctx->allows_c1 = c1 ? 1 : 0;
		tctx->cpumask_gen = __sync_fetch_and_add(&hotplug_gen, 0);
	}
}

static __always_inline void ensure_cpumask_cache(struct task_struct *p,
						 struct task_ctx *tctx)
{
	u32 gen = __sync_fetch_and_add(&hotplug_gen, 0);

	if (tctx && tctx->cpumask_gen == gen)
		return;
	update_cpumask_cache(p, p->cpus_ptr, tctx, true);
}

static __always_inline bool task_allows_all_c0(struct task_struct *p, struct task_ctx *tctx)
{
	if (tctx) {
		ensure_cpumask_cache(p, tctx);
		return tctx->allows_c0 != 0;
	}
	u32 om = __sync_fetch_and_add(&online_mask, 0) & CHAOS_C0_MASK;

	if (!om)
		return false;
	if (p->nr_cpus_allowed >= CHAOS_NR_CPUS)
		return true;
	if (p->nr_cpus_allowed < 4)
		return false;

	#pragma unroll
	for (s32 c = CHAOS_C0_START; c <= CHAOS_C0_END; c++) {
		if ((om & (1U << c)) && !bpf_cpumask_test_cpu(c, p->cpus_ptr))
			return false;
	}
	return true;
}

static __always_inline bool task_allows_all_c1(struct task_struct *p, struct task_ctx *tctx)
{
	if (tctx) {
		ensure_cpumask_cache(p, tctx);
		return tctx->allows_c1 != 0;
	}
	u32 om = __sync_fetch_and_add(&online_mask, 0) & CHAOS_C1_MASK;

	if (!om)
		return false;
	if (p->nr_cpus_allowed >= CHAOS_NR_CPUS)
		return true;

	#pragma unroll
	for (s32 c = CHAOS_C1_START; c <= CHAOS_C1_END; c++) {
		if ((om & (1U << c)) && !bpf_cpumask_test_cpu(c, p->cpus_ptr))
			return false;
	}
	return true;
}

/*
 * Account busy time into per-CPU aggregated cctx->util_ewma (Track B).
 * Runs on local CPU in stopping() and tick().
 */
static __always_inline void cctx_account_busy(struct cpu_ctx *cctx, s32 cpu,
					      u64 now, bool is_stop, bool force_sat)
{
	u64 elapsed;

	if (!cctx)
		return;

	if (cctx->is_busy && cctx->last_busy_ts && now > cctx->last_busy_ts) {
		u64 delta = now - cctx->last_busy_ts;

		if (delta > MAX_DUR_CLAMP_NS)
			delta = MAX_DUR_CLAMP_NS;
		cctx->busy_ns += delta;
	}
	cctx->last_busy_ts = now;
	cctx->is_busy = is_stop ? 0 : 1;

	if (!cctx->win_start_ns || now < cctx->win_start_ns) {
		cctx->win_start_ns = now;
		return;
	}

	elapsed = now - cctx->win_start_ns;
	if (elapsed >= UTIL_WINDOW_NS) {
		u32 cap_cur = cpu_cap_cur(cpu);
		u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
		u64 raw = (cctx->busy_ns << 10) / elapsed;
		u32 sample;

		if (raw > 1024)
			raw = 1024;
		sample = (u32)((raw * cap_cur) >> 10);

		if (raw >= 880 || force_sat) {
			u32 sat = cap_cur + (cap_cur >> 2) + 80;

			if (sat > cluster_cap)
				sat = cluster_cap;
			if (sample < sat)
				sample = sat;
		}

		if (sample > cctx->util_ewma)
			cctx->util_ewma = (cctx->util_ewma + sample) >> 1;
		else
			cctx->util_ewma = (cctx->util_ewma * 3 + sample) >> 2;

		cctx->win_start_ns = now;
		cctx->busy_ns = 0;
	}
}

/*
 * Single-layer DVFS update driving built-in cpufreq_chaos (exact 1:1 mapping).
 * Combines Track A (per-task util_ewma) and Track B (per-CPU util_ewma),
 * applies configurable headroom, uclamp_min/uclamp_max, and tier bounds.
 */
static __always_inline void update_cpuperf(s32 cpu, const struct chaos_cfg *c,
					   struct cpu_ctx *cctx, u64 now,
					   u32 task_util, u32 umin, u32 umax,
					   u8 tier, bool vendor_hot)
{
	u32 cpu_util = cctx ? cctx->util_ewma : 0;
	u32 demand = task_util > cpu_util ? task_util : cpu_util;
	u32 headroom = c->headroom_pct;
	u32 c0_floor = c->c0_t0_floor;
	u32 target;

	/*
	 * PROFILE_AUTO adaptive surge: whisper-cool at calm idle, surges when
	 * ColorOS reports active SF/GAME/IME frame pressure.
	 */
	if (c->profile_id == PROFILE_AUTO && c->use_vendor_hints) {
		u64 fhint = read_vendor_frame_hint(cctx, 0xffffffffU, now);
		u32 factive = (u32)((fhint >> 16) & 0xffffU);
		u32 fputil = (u32)(fhint & 0xffffU);

		/*
		 * Gate strictly on real policy_util (>=120): SF/RenderEngine
		 * stay listed in frame_boost_groups[] even on a static screen.
		 */
		if ((factive & CHAOS_FBG_GRP_CRIT_MASK) && fputil >= 120) {
			if (headroom < 116)
				headroom = 116;
			if (tier == TIER_INTERACTIVE && c0_floor < 235)
				c0_floor = 235;
			stat_inc(STAT_FRAME_BOOST_HIT);
		}
	}

	/* Single-layer configurable headroom (cpufreq_chaos has no second 1.25x). */
	demand = (demand * headroom) / 100U;

	if (umin > demand)
		demand = umin;
	if (umax < 1024 && demand > umax)
		demand = umax;

	/*
	 * Convert system-normalized capacity demand back to cluster-relative
	 * scx_perf (0..1024).  On C0 (cap=836), 1024/836 ~= 1255/1024 (error <0.07%);
	 * cpufreq_chaos multiplies back by 836/1024 for exact 1:1 round-trip.
	 */
	if (is_c0_cpu(cpu)) {
		target = (demand * 1255U) >> 10;
		if (tier == TIER_INTERACTIVE && c0_floor > 0 && target < c0_floor)
			target = c0_floor;
		if (tier == TIER_BACKGROUND && c->t3_perf_cap > 0 && target > c->t3_perf_cap)
			target = c->t3_perf_cap;
	} else {
		target = demand;
		/* Only enforce c1_min_perf when demand genuinely belongs on C1. */
		if (c->c1_min_perf > 0 && demand >= c->c1_demote_util &&
		    target < c->c1_min_perf)
			target = c->c1_min_perf;
	}

	if (target > SCX_CPUPERF_ONE)
		target = SCX_CPUPERF_ONE;

	if (cctx) {
		u32 prev = cctx->last_perf;
		u32 diff = target > prev ? target - prev : prev - target;

		if (target == prev ||
		    (diff < c->dvfs_deadband && target != 0 && target != SCX_CPUPERF_ONE)) {
			stat_inc(STAT_DVFS_SKIP);
			return;
		}
		if (target != 0 && target != SCX_CPUPERF_ONE &&
		    target <= prev + 128 &&
		    cctx->last_perf_ts && now > cctx->last_perf_ts) {
			u64 min_iv = target < prev ? DVFS_DOWN_INTERVAL_NS
						   : DVFS_MIN_INTERVAL_NS;
			if ((now - cctx->last_perf_ts) < min_iv) {
				stat_inc(STAT_DVFS_RATELIMIT);
				return;
			}
		}
		cctx->last_perf = target;
		cctx->last_perf_ts = now;
	}
	stat_inc(STAT_DVFS_SET);
	scx_bpf_cpuperf_set(cpu, target);
}

static __always_inline void set_cpu_tier_mask(s32 cpu, struct cpu_ctx *cctx, u8 tier)
{
	u8 is_t3 = (tier == TIER_BACKGROUND) ? 1 : 0;
	u32 bit;

	if (cctx) {
		if (cctx->cur_tier == is_t3)
			return;
		cctx->cur_tier = is_t3;
	}
	bit = 1U << (cpu & 7);
	if (is_t3)
		__sync_fetch_and_or(&cpu_t3_mask, bit);
	else
		__sync_fetch_and_and(&cpu_t3_mask, ~bit);
}

static __always_inline void drop_cpuperf_idle(s32 cpu, struct cpu_ctx *cctx, u64 now)
{
	u32 bit = 1U << (cpu & 7);
	bool c1_all_idle = false;
	bool force_flush = (__sync_fetch_and_and(&cpu_flush_mask, ~bit) & bit) != 0;

	set_cpu_tier_mask(cpu, cctx, 0);
	if (is_c1_cpu(cpu)) {
		u32 prev = __sync_fetch_and_and(&c1_busy_mask, ~bit);

		if (((prev & ~bit) & CHAOS_C1_MASK) == 0)
			c1_all_idle = true;
	}
	if (cctx) {
		if (!cctx->last_idle_ts)
			cctx->last_idle_ts = now;
		cctx->is_busy = 0;
		if (cctx->last_perf == 0 && !force_flush)
			return;
		cctx->last_perf = 0;
		cctx->last_perf_ts = now;
	}
	if (c1_all_idle && !force_flush)
		c1_idle_flush_ts = now;
	stat_inc(STAT_DVFS_SET);
	scx_bpf_cpuperf_set(cpu, 0);
}

/*
 * 4-Tier autonomous classification + EM-aligned C1 Prime promotion logic.
 */
static __always_inline void eval_task(struct task_struct *p, struct task_ctx *tctx,
				      const struct chaos_cfg *c, u64 now,
				      bool is_wakeup, u8 *out_tier,
				      bool *out_want_c1, u32 *out_umin, u32 *out_umax)
{
	u32 umin = 0, umax = 1024;
	bool lat_sens = false;
	s32 nice = (s32)p->static_prio - CHAOS_DEFAULT_PRIO;
	u32 policy = p->policy;
	bool is_kthread = (p->flags & CHAOS_PF_KTHREAD) != 0;
	u64 burst_thresh_ns = (u64)c->t1_burst_us * 1000ULL;
	u8 tier = TIER_NORMAL;
	bool direct_t0 = false;
	bool want_c1 = false;
	bool vendor_crit = false;
	bool vendor_heavy = false;

	read_task_hints(p, tctx, now, &umin, &umax, &lat_sens);
	*out_umin = umin;
	*out_umax = umax;

	if (c->use_vendor_hints && !is_kthread) {
		u64 thint = read_vendor_task_hint(p, tctx, now);
		u32 ux = (u32)(thint & 0xffffffffULL);
		u32 im = (u32)((thint >> 32) & 0xffffULL);
		u32 fbg_st = (u32)((thint >> 48) & 0xffULL);

		if ((ux & CHAOS_SA_CRIT_MASK) || (im & CHAOS_IM_CRIT_MASK) ||
		    (fbg_st & CHAOS_FBG_CRIT_MASK))
			vendor_crit = true;
		if ((ux & CHAOS_SA_HEAVY_MASK) ||
		    (fbg_st & (CHAOS_FBG_COMP | CHAOS_FBG_GAME)))
			vendor_heavy = true;
	}

	/* Tier 3: Background / throttled (unless boosted by uclamp or ColorOS UX/FBG). */
	if (umin < c->t0_uclamp_min && !vendor_crit &&
	    (umax <= c->t3_uclamp_max || nice >= 10 ||
	     policy == CHAOS_SCHED_BATCH || policy == CHAOS_SCHED_IDLE ||
	     (c->t3_cpuset_bg && !is_kthread && !lat_sens && umin == 0 &&
	      (__sync_fetch_and_add(&online_mask, 0) & CHAOS_C1_MASK) &&
	      !task_allows_all_c1(p, tctx)))) {
		tier = TIER_BACKGROUND;
	} else {
		/* Tier 0: Direct interactive/rendering signals (strict; short nice=0 -> T1). */
		if (umin >= c->t0_uclamp_min) {
			direct_t0 = true;
			stat_inc(STAT_T0_UCLAMP);
		} else if (lat_sens && (umin > 0 || nice < 0)) {
			direct_t0 = true;
			stat_inc(STAT_T0_LATSENS);
		} else if ((!is_kthread && nice <= -4) || (is_kthread && nice <= -10)) {
			direct_t0 = true;
			stat_inc(STAT_T0_NICE);
		} else if (vendor_crit) {
			direct_t0 = true;
			stat_inc(STAT_T0_VENDOR);
		}

		if (direct_t0) {
			tier = TIER_INTERACTIVE;
		} else if (tctx && now < tctx->inherit_until_ts) {
			/* Active 1-hop inherited Tier 0 window (cannot propagate further). */
			tier = TIER_INTERACTIVE;
			stat_inc(STAT_T0_INHERIT);
		} else if (is_wakeup && tctx && c->crit_inherit_ms > 0) {
			/* Strict 1-hop wakeup inheritance from a direct Tier 0 waker only. */
			struct task_struct *waker = bpf_get_current_task_btf();

			if (waker && waker != p) {
				struct task_ctx *wctx = get_tctx(waker);

				if (wctx && wctx->t0_direct) {
					tier = TIER_INTERACTIVE;
					tctx->inherit_until_ts =
						now + (u64)c->crit_inherit_ms * 1000000ULL;
					stat_inc(STAT_WAKER_INHERIT);
				}
			}
		}

		/* Tier 1: Short pulse (low latency, NO perf floor). */
		if (tier == TIER_NORMAL && tctx &&
		    tctx->run_avg_ns > 0 && tctx->run_avg_ns <= burst_thresh_ns &&
		    tctx->util_ewma < 350) {
			tier = TIER_BURST;
		}
	}

	/*
	 * Prime cluster (C1) promotion: never for Tier 3 background; otherwise
	 * gated by SM8750 EM knee (util >= c1_promote_util or uclamp >= c1_promote_uclamp)
	 * with utilization-aware anti-ping-pong hysteresis (never glue idle tasks!).
	 */
	if (tier != TIER_BACKGROUND && tctx && task_allows_all_c1(p, tctx)) {
		u32 promo_util = c->c1_promote_util;

		if (vendor_heavy && c->use_vendor_hints) {
			u64 fhint1 = read_vendor_frame_hint(NULL, 1, now);
			u32 fputil1 = (u32)(fhint1 & 0xffffU);
			u32 fpref1 = (u32)((fhint1 >> 32) & 0xffffU);

			if ((fpref1 & (CHAOS_FBG_GRP_SF | CHAOS_FBG_GRP_GAME)) &&
			    fputil1 >= 120) {
				promo_util = promo_util > 120 ? promo_util - 120 : 0;
				stat_inc(STAT_FRAME_BOOST_HIT);
			}
		}
		if (umin >= c->c1_promote_uclamp || tctx->util_ewma >= promo_util) {
			want_c1 = true;
		} else if (tctx->last_cluster == 1 &&
			   tctx->util_ewma >= (c->c1_demote_util >> 1)) {
			u64 stay_ns = (u64)c->c1_stay_ms * 1000000ULL;

			if (tctx->util_ewma >= c->c1_demote_util ||
			    (now > tctx->c1_enter_ts && (now - tctx->c1_enter_ts) < stay_ns))
				want_c1 = true;
		}
	}

	if (tctx) {
		tctx->tier = tier;
		tctx->t0_direct = direct_t0 ? 1 : 0;
		tctx->vendor_hot = vendor_crit ? 1 : 0;
		tctx->uclamp_min = (u16)umin;
		tctx->uclamp_max = (u16)umax;
		tctx->last_want_c1 = want_c1 ? 1 : 0;
		tctx->eval_ts = now;
	}

	*out_tier = tier;
	*out_want_c1 = want_c1;
}

static __always_inline u64 slice_for_task(const struct chaos_cfg *c, u8 tier, bool on_c1)
{
	if (tier == TIER_INTERACTIVE)
		return (u64)c->slice_t0_us * 1000ULL;
	if (tier == TIER_BURST)
		return SLICE_T1_NS;
	if (tier == TIER_BACKGROUND)
		return SLICE_T3_NS;
	if (on_c1)
		return (u64)c->slice_c1_us * 1000ULL;
	return (u64)c->slice_t2_us * 1000ULL;
}

/* Try to claim an idle non-RT-preempted CPU in [lo..hi] allowed by @p. */
static __always_inline s32 pick_idle_range(struct task_struct *p, s32 lo, s32 hi,
					   const struct cpumask *idle_mask)
{
	u32 rt_busy = __sync_fetch_and_add(&rt_busy_mask, 0);

	#pragma unroll
	for (s32 c = CHAOS_C0_START; c <= CHAOS_C1_END; c++) {
		if (c < lo || c > hi)
			continue;
		if (rt_busy & (1U << c))
			continue;
		if (bpf_cpumask_test_cpu(c, idle_mask) &&
		    bpf_cpumask_test_cpu(c, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(c))
			return c;
	}
	return -1;
}

s32 BPF_STRUCT_OPS(chaos_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	const struct chaos_cfg *c = get_cfg();
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	u8 tier = TIER_NORMAL;
	bool want_c1 = false;
	u32 umin = 0, umax = 1024;
	s32 cpu = -1;

	eval_task(p, tctx, c, now, true, &tier, &want_c1, &umin, &umax);

	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	if (!idle_mask)
		return prev_cpu;

	/* Narrow-cpumask tasks: safe verified idle local dispatch only. */
	if (!task_allows_all_c0(p, tctx)) {
		u32 rt_busy = __sync_fetch_and_add(&rt_busy_mask, 0);

		if (tier == TIER_BACKGROUND && c->pack_enable) {
			cpu = pick_idle_range(p, 0, 1, idle_mask);
			if (cpu >= 0)
				stat_inc(STAT_PACK_HIT);
		}
		if (cpu < 0 && !(rt_busy & (1U << (prev_cpu & 7))) &&
		    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
		}
		if (cpu < 0)
			cpu = pick_idle_range(p, CHAOS_C0_START, CHAOS_C1_END, idle_mask);

		scx_bpf_put_cpumask(idle_mask);
		if (cpu >= 0) {
			if (tctx)
				tctx->enq_ts = now;
			stat_inc(STAT_LOCAL_FAST);
			stat_inc_tier(tier);
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
					   slice_for_task(c, tier, is_c1_cpu(cpu)), 0);
			return cpu;
		}
		return prev_cpu;
	}

	u32 rt_busy = __sync_fetch_and_add(&rt_busy_mask, 0);

	if (want_c1) {
		/* Prefer prev_cpu if already on C1 and not RT-preempted (keeps L1d + 12 MiB L2 hot). */
		if (is_c1_cpu(prev_cpu) && !(rt_busy & (1U << (prev_cpu & 7))) &&
		    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
			stat_inc(STAT_L2_HIT);
		} else {
			cpu = pick_idle_range(p, CHAOS_C1_START, CHAOS_C1_END, idle_mask);
			if (cpu >= 0) {
				if (is_c1_cpu(prev_cpu))
					stat_inc(STAT_L2_HIT);
				else
					stat_inc(STAT_C1_PROMOTE);
			}
		}
		/* If both Prime cores are busy, fall back to an idle C0 Perf core immediately. */
		if (cpu < 0)
			cpu = pick_idle_range(p, CHAOS_C0_START, CHAOS_C0_END, idle_mask);
	} else {
		/*
		 * Default C0 path (6x Perf, shared 12 MiB L2).
		 * Pack Tier 3 background and light Tier 1/2 tasks onto cpu0..1
		 * so cpu2..7 remain in deep C-state during light/idle scenarios.
		 */
		bool do_pack = false;

		if (c->pack_enable) {
			if (tier == TIER_BACKGROUND) {
				do_pack = true;
			} else if (tier != TIER_INTERACTIVE && tctx &&
				   tctx->util_ewma < c->pack_util_thresh &&
				   scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) == 0 &&
				   scx_bpf_dsq_nr_queued(DSQ_C0_NORM) == 0) {
				do_pack = true;
			}
		}

		if (do_pack) {
			cpu = pick_idle_range(p, 0, 1, idle_mask);
			if (cpu >= 0) {
				stat_inc(STAT_PACK_HIT);
				if (is_c0_cpu(prev_cpu))
					stat_inc(STAT_L2_HIT);
			}
		}

		if (cpu < 0 && is_c0_cpu(prev_cpu) && !(rt_busy & (1U << (prev_cpu & 7))) &&
		    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
			stat_inc(STAT_L2_HIT);
		}

		if (cpu < 0) {
			cpu = pick_idle_range(p, CHAOS_C0_START, CHAOS_C0_END, idle_mask);
			if (cpu >= 0 && is_c0_cpu(prev_cpu))
				stat_inc(STAT_L2_HIT);
		}

		/*
		 * Overflow to idle C1 when all 6 C0 cores are busy:
		 * always for Tier 0 (if c1_overflow_t0), and for Tier 1/2 once
		 * C0 queues are already non-empty (full 8-core burst scaling
		 * without waking C1 on micro-spikes).
		 */
		if (cpu < 0 && tier != TIER_BACKGROUND && c->c1_overflow_t0 &&
		    task_allows_all_c1(p, tctx) &&
		    (tier == TIER_INTERACTIVE ||
		     scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) > 0 ||
		     scx_bpf_dsq_nr_queued(DSQ_C0_NORM) > 0)) {
			cpu = pick_idle_range(p, CHAOS_C1_START, CHAOS_C1_END, idle_mask);
			if (cpu >= 0)
				stat_inc(STAT_C1_PROMOTE);
		}
	}

	scx_bpf_put_cpumask(idle_mask);

	if (cpu >= 0) {
		if (tctx)
			tctx->enq_ts = now;
		stat_inc(STAT_LOCAL_FAST);
		stat_inc_tier(tier);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
				   slice_for_task(c, tier, is_c1_cpu(cpu)), 0);
		return cpu;
	}

	return prev_cpu;
}

/* Try to kick an idle non-RT-preempted CPU in [lo..hi] allowed by @p. */
static __always_inline bool kick_idle_range(struct task_struct *p, s32 lo, s32 hi)
{
	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	u32 rt_busy = __sync_fetch_and_add(&rt_busy_mask, 0);
	s32 cpu = -1;

	if (!idle_mask)
		return false;

	#pragma unroll
	for (s32 c = CHAOS_C0_START; c <= CHAOS_C1_END; c++) {
		if (c < lo || c > hi)
			continue;
		if (rt_busy & (1U << c))
			continue;
		if (bpf_cpumask_test_cpu(c, idle_mask) &&
		    bpf_cpumask_test_cpu(c, p->cpus_ptr)) {
			cpu = c;
			break;
		}
	}

	scx_bpf_put_cpumask(idle_mask);

	if (cpu >= 0) {
		scx_bpf_kick_cpu(cpu, SCX_KICK_IDLE);
		return true;
	}
	return false;
}

/*
 * Preempt a busy CPU in [lo..hi] currently running a lower-tier task
 * (prefer Tier 3 background over Tier 2 normal; never preempt Tier 0/1 or RT).
 */
static __always_inline bool preempt_lower_tier_range(struct task_struct *p,
						     s32 lo, s32 hi)
{
	u32 t3 = __sync_fetch_and_add(&cpu_t3_mask, 0);
	u32 avail;
	s32 victim = -1;

	if (!t3)
		return false;
	avail = __sync_fetch_and_add(&online_mask, 0) &
		~__sync_fetch_and_add(&rt_busy_mask, 0);
	t3 &= avail;
	if (!t3)
		return false;

	#pragma unroll
	for (s32 c = CHAOS_C0_START; c <= CHAOS_C1_END; c++) {
		if (c < lo || c > hi)
			continue;
		if ((t3 & (1U << c)) && bpf_cpumask_test_cpu(c, p->cpus_ptr)) {
			victim = c;
			break;
		}
	}

	if (victim >= 0) {
		stat_inc(STAT_T0_PREEMPT);
		scx_bpf_kick_cpu(victim, SCX_KICK_PREEMPT);
		return true;
	}
	return false;
}

void BPF_STRUCT_OPS(chaos_enqueue, struct task_struct *p, u64 enq_flags)
{
	const struct chaos_cfg *c = get_cfg();
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	u8 tier = TIER_NORMAL;
	bool want_c1 = false;
	u32 umin = 0, umax = 1024;

	/* Reuse fresh select_cpu() classification within 50 us (zero double work). */
	if ((enq_flags & SCX_ENQ_WAKEUP) && tctx && tctx->eval_ts &&
	    now >= tctx->eval_ts && (now - tctx->eval_ts) < EVAL_DEDUP_TTL_NS) {
		tier = tctx->tier;
		want_c1 = tctx->last_want_c1 != 0;
		umin = tctx->uclamp_min;
		umax = tctx->uclamp_max ? tctx->uclamp_max : 1024;
	} else {
		eval_task(p, tctx, c, now, (enq_flags & SCX_ENQ_WAKEUP) != 0,
			  &tier, &want_c1, &umin, &umax);
	}
	if (tctx)
		tctx->enq_ts = now;
	stat_inc_tier(tier);

	/*
	 * Zero-error cpumask guard: narrow-cpumask tasks ALWAYS use DSQ_FALLBACK*
	 * (scx_bpf_dsq_move_to_local enforces per-task cpumask compatibility).
	 */
	if (!task_allows_all_c0(p, tctx)) {
		if (tier == TIER_BACKGROUND) {
			stat_inc(STAT_ENQ_FALLBACK_BG);
			scx_bpf_dsq_insert(p, DSQ_FALLBACK_BG,
					   slice_for_task(c, tier, false), enq_flags);
			if (!c->pack_enable || !kick_idle_range(p, 0, 1))
				kick_idle_range(p, CHAOS_C0_START, CHAOS_C1_END);
		} else {
			stat_inc(STAT_ENQ_FALLBACK);
			scx_bpf_dsq_insert(p, DSQ_FALLBACK,
					   slice_for_task(c, tier, false), enq_flags);
			kick_idle_range(p, CHAOS_C0_START, CHAOS_C1_END);
		}
		return;
	}

	if (want_c1 && task_allows_all_c1(p, tctx)) {
		u64 vnow = vtime_c1;
		u64 vtime = tctx ? tctx->vtime : vnow;
		u64 min_vt = vnow > VTIME_MAX_LAG_NS ? vnow - VTIME_MAX_LAG_NS : 0;
		u64 max_vt = vnow + VTIME_MAX_LAG_NS;

		if (time_before(vtime, min_vt))
			vtime = min_vt;
		else if (time_after(vtime, max_vt))
			vtime = max_vt;
		if (tctx)
			tctx->vtime = vtime;

		if (tier == TIER_INTERACTIVE) {
			if (vtime > VTIME_T0_CREDIT_NS)
				vtime -= VTIME_T0_CREDIT_NS;
			stat_inc(STAT_ENQ_C1_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_CRIT,
						 slice_for_task(c, tier, true),
						 vtime, enq_flags);
		} else {
			if (tier == TIER_BURST && vtime > VTIME_T1_CREDIT_NS)
				vtime -= VTIME_T1_CREDIT_NS;
			stat_inc(STAT_ENQ_C1_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_NORM,
						 slice_for_task(c, tier, true),
						 vtime, enq_flags);
		}
		if (!kick_idle_range(p, CHAOS_C1_START, CHAOS_C1_END) &&
		    tier == TIER_INTERACTIVE && tctx && tctx->t0_direct)
			preempt_lower_tier_range(p, CHAOS_C1_START, CHAOS_C1_END);
		return;
	}

	/* Default: Cluster 0 (6x Perf, shared 12 MiB L2). */
	{
		u64 vnow = vtime_c0;
		u64 vtime = tctx ? tctx->vtime : vnow;
		u64 min_vt = vnow > VTIME_MAX_LAG_NS ? vnow - VTIME_MAX_LAG_NS : 0;
		u64 max_vt = vnow + VTIME_MAX_LAG_NS;

		if (time_before(vtime, min_vt))
			vtime = min_vt;
		else if (time_after(vtime, max_vt))
			vtime = max_vt;
		if (tctx)
			tctx->vtime = vtime;

		if (tier == TIER_INTERACTIVE) {
			if (vtime > VTIME_T0_CREDIT_NS)
				vtime -= VTIME_T0_CREDIT_NS;
			stat_inc(STAT_ENQ_C0_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_CRIT,
						 slice_for_task(c, tier, false),
						 vtime, enq_flags);
			if (!kick_idle_range(p, CHAOS_C0_START, CHAOS_C0_END) &&
			    tctx && tctx->t0_direct)
				preempt_lower_tier_range(p, CHAOS_C0_START, CHAOS_C0_END);
		} else if (tier == TIER_BACKGROUND) {
			stat_inc(STAT_ENQ_C0_BG);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_BG,
						 slice_for_task(c, tier, false),
						 vtime, enq_flags);
			if (!c->pack_enable ||
			    scx_bpf_dsq_nr_queued(DSQ_C0_BG) >= 3 ||
			    !kick_idle_range(p, 0, 1))
				kick_idle_range(p, CHAOS_C0_START, CHAOS_C0_END);
		} else {
			if (tier == TIER_BURST && vtime > VTIME_T1_CREDIT_NS)
				vtime -= VTIME_T1_CREDIT_NS;
			stat_inc(STAT_ENQ_C0_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_NORM,
						 slice_for_task(c, tier, false),
						 vtime, enq_flags);
			kick_idle_range(p, CHAOS_C0_START, CHAOS_C0_END);
		}
	}
}

static __always_inline bool c0_has_idle_cpu(void)
{
	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	u32 rt_busy = __sync_fetch_and_add(&rt_busy_mask, 0);
	bool found = false;

	if (!idle_mask)
		return false;

	#pragma unroll
	for (s32 c = CHAOS_C0_START; c <= CHAOS_C0_END; c++) {
		if (!(rt_busy & (1U << c)) && bpf_cpumask_test_cpu(c, idle_mask)) {
			found = true;
			break;
		}
	}
	scx_bpf_put_cpumask(idle_mask);
	return found;
}

void BPF_STRUCT_OPS(chaos_dispatch, s32 cpu, struct task_struct *prev)
{
	struct cpu_ctx *cctx = get_cctx();
	u64 now = bpf_ktime_get_ns();
	u32 seq = 0;

	if (cctx)
		seq = cctx->disp_seq++;

	if (is_c1_cpu(cpu)) {
		/* Starvation-free fair slots (zero cost when queues are empty). */
		if ((seq & 7) == 0 && scx_bpf_dsq_nr_queued(DSQ_FALLBACK_BG) > 0 &&
		    scx_bpf_dsq_move_to_local(DSQ_FALLBACK_BG))
			return;
		if ((seq & 7) == 4 && scx_bpf_dsq_nr_queued(DSQ_C1_NORM) > 0 &&
		    scx_bpf_dsq_move_to_local(DSQ_C1_NORM))
			return;

		if (scx_bpf_dsq_move_to_local(DSQ_C1_CRIT))
			return;
		if (scx_bpf_dsq_move_to_local(DSQ_C1_NORM))
			return;
		if (scx_bpf_dsq_move_to_local(DSQ_FALLBACK))
			return;
		/*
		 * Only work-steal from Cluster 0 when all 6 C0 Perf cores are
		 * actually busy (no idle non-RT-preempted C0 core available).
		 * Prevents idle/light-load C1 wakeups that waste energy and
		 * cold-miss C0's 12 MiB L2 cache.
		 */
		{
			s32 c0_crit_nr = scx_bpf_dsq_nr_queued(DSQ_C0_CRIT);
			s32 c0_norm_nr = scx_bpf_dsq_nr_queued(DSQ_C0_NORM);

			if ((c0_crit_nr > 0 || c0_norm_nr > 0) && !c0_has_idle_cpu()) {
				const struct chaos_cfg *c = get_cfg();

				/* Help drain C0 Tier 0 tasks when all Perf cores are saturated. */
				if (c->c1_overflow_t0 && c0_crit_nr > 0 &&
				    scx_bpf_dsq_move_to_local(DSQ_C0_CRIT)) {
					stat_inc(STAT_C1_STEAL);
					return;
				}
				/*
				 * Work-steal C0 normal tasks when C0 is saturated so heavy
				 * multi-core workloads scale across all 8 cores without waking
				 * C1 on single-task idle blips in AUTO/powersave modes.
				 */
				s32 steal_min = 1;

				if (c->profile_id == PROFILE_AUTO) {
					if (c->use_vendor_hints) {
						u64 fhint1 = read_vendor_frame_hint(cctx, 1, now);
						u32 fputil1 = (u32)(fhint1 & 0xffffU);
						u32 fpref1 = (u32)((fhint1 >> 32) & 0xffffU);

						if ((fpref1 & CHAOS_FBG_GRP_CRIT_MASK) &&
						    fputil1 >= 120)
							steal_min = 0;
					}
				} else if (c->c1_overflow_t0) {
					steal_min = 0;
				}
				if (c0_norm_nr > steal_min &&
				    scx_bpf_dsq_move_to_local(DSQ_C0_NORM)) {
					stat_inc(STAT_C1_STEAL);
					return;
				}
			}
		}
		/* Watchdog safety: drain narrow BG tasks only if explicitly pinned to C1. */
		if (scx_bpf_dsq_nr_queued(DSQ_FALLBACK_BG) > 0 &&
		    scx_bpf_dsq_move_to_local(DSQ_FALLBACK_BG))
			return;
		/* Emergency fallback if all C0 cores were offlined. */
		if ((__sync_fetch_and_add(&online_mask, 0) & CHAOS_C0_MASK) == 0 &&
		    scx_bpf_dsq_move_to_local(DSQ_C0_BG))
			return;

		drop_cpuperf_idle(cpu, cctx, now);
		return;
	}

	/*
	 * Cluster 0 (cpu0..5) starvation-free fair slots: guarantee bounded
	 * wait on every lower DSQ even under 100% foreground/compute saturation,
	 * with zero latency penalty when lower queues are empty.
	 */
	if ((seq & 15) == 0 && scx_bpf_dsq_nr_queued(DSQ_FALLBACK_BG) > 0 &&
	    scx_bpf_dsq_move_to_local(DSQ_FALLBACK_BG))
		return;
	if ((seq & 15) == 8 && scx_bpf_dsq_nr_queued(DSQ_C0_BG) > 0 &&
	    scx_bpf_dsq_move_to_local(DSQ_C0_BG))
		return;
	if ((seq & 7) == 3 && scx_bpf_dsq_nr_queued(DSQ_FALLBACK) > 0 &&
	    scx_bpf_dsq_move_to_local(DSQ_FALLBACK))
		return;
	if ((seq & 7) == 6 && scx_bpf_dsq_nr_queued(DSQ_C0_NORM) > 0 &&
	    scx_bpf_dsq_move_to_local(DSQ_C0_NORM))
		return;

	if (scx_bpf_dsq_move_to_local(DSQ_C0_CRIT))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_C0_NORM))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_FALLBACK))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_C0_BG))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_FALLBACK_BG))
		return;
	/* Cross-cluster safety drain if C1 is overloaded or offline. */
	if (scx_bpf_dsq_move_to_local(DSQ_C1_CRIT))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_C1_NORM))
		return;

	drop_cpuperf_idle(cpu, cctx, now);
}

void BPF_STRUCT_OPS(chaos_running, struct task_struct *p)
{
	const struct chaos_cfg *c = get_cfg();
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx();
	u32 umin = p->uclamp[0].active ? p->uclamp[0].value
				       : (tctx ? tctx->uclamp_min : 0);
	u32 umax = p->uclamp[1].active ? p->uclamp[1].value
				       : (tctx && tctx->uclamp_max ? tctx->uclamp_max : 1024);

	if (umin > 1024)
		umin = 1024;
	if (umax == 0 || umax > 1024)
		umax = 1024;

	set_cpu_tier_mask(cpu, cctx, tctx ? tctx->tier : TIER_NORMAL);
	__sync_fetch_and_and(&cpu_flush_mask, ~(1U << (cpu & 7)));
	if (is_c1_cpu(cpu)) {
		__sync_fetch_and_or(&c1_busy_mask, 1U << (cpu & 7));
		c1_idle_flush_ts = 0;
	}

	/* Decay per-CPU EWMA across idle gap and mark CPU busy. */
	if (cctx) {
		if (!cctx->is_busy && cctx->last_idle_ts && now > cctx->last_idle_ts) {
			u64 idle_ns = now - cctx->last_idle_ts;

			if (idle_ns >= UTIL_WINDOW_NS * 2)
				cctx->util_ewma = 0;
			else if (idle_ns >= UTIL_WINDOW_NS)
				cctx->util_ewma >>= 2;
			else if (idle_ns >= (UTIL_WINDOW_NS >> 1))
				cctx->util_ewma >>= 1;

			if (cctx->win_start_ns && now > cctx->win_start_ns &&
			    (now - cctx->win_start_ns) >= UTIL_WINDOW_NS) {
				cctx->win_start_ns = now;
				cctx->busy_ns = 0;
			}
		}
		cctx->last_idle_ts = 0;
		if (!cctx->win_start_ns)
			cctx->win_start_ns = now;
		cctx->last_busy_ts = now;
		cctx->is_busy = 1;
	}

	if (tctx) {
		u8 cur_cluster = is_c1_cpu(cpu) ? 1 : 0;

		if (cur_cluster == 1) {
			if (time_before(vtime_c1, tctx->vtime))
				vtime_c1 = tctx->vtime;
		} else {
			if (time_before(vtime_c0, tctx->vtime))
				vtime_c0 = tctx->vtime;
		}

		/*
		 * Only stamp the Prime stay timer when a task genuinely meets
		 * promotion/demotion thresholds, never on transient overflow.
		 */
		if (cur_cluster == 1 && tctx->last_cluster == 0 &&
		    (tctx->util_ewma >= c->c1_demote_util ||
		     umin >= c->c1_promote_uclamp))
			tctx->c1_enter_ts = now;
		tctx->last_cluster = cur_cluster;
		tctx->last_run_ts = now;

		/* Decay per-task util_ewma across sleep gap before driving DVFS. */
		if (tctx->last_stop_ts && now > tctx->last_stop_ts) {
			u64 sleep_ns = now - tctx->last_stop_ts;

			if (sleep_ns >= UTIL_WINDOW_NS * 4) {
				tctx->util_ewma = 0;
				tctx->win_start_ns = now;
				tctx->win_busy_ns = 0;
			} else if (sleep_ns >= UTIL_WINDOW_NS * 2) {
				tctx->util_ewma >>= 2;
				tctx->win_start_ns = now;
				tctx->win_busy_ns = 0;
			} else if (sleep_ns >= UTIL_WINDOW_NS) {
				tctx->util_ewma >>= 1;
				tctx->win_start_ns = now;
				tctx->win_busy_ns = 0;
			}
		}
		if (tctx->enq_ts && now > tctx->enq_ts) {
			if (tctx->tier == TIER_INTERACTIVE)
				record_t0_latency(now - tctx->enq_ts);
			tctx->enq_ts = 0;
		}
		update_cpuperf(cpu, c, cctx, now, tctx->util_ewma, umin, umax,
			       tctx->tier, tctx->vendor_hot != 0);
	} else {
		update_cpuperf(cpu, c, cctx, now, 64, umin, umax, TIER_NORMAL, false);
	}
}

void BPF_STRUCT_OPS(chaos_stopping, struct task_struct *p, bool runnable)
{
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx();
	u64 dur = 0;

	set_cpu_tier_mask(cpu, cctx, 0);
	cctx_account_busy(cctx, cpu, now, true, false);

	if (tctx && tctx->last_run_ts && now > tctx->last_run_ts) {
		u32 cap_cur = cpu_cap_cur(cpu);
		u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
		u64 raw;
		u32 sample;

		dur = now - tctx->last_run_ts;
		if (dur > MAX_DUR_CLAMP_NS)
			dur = MAX_DUR_CLAMP_NS;

		/* Fast EWMA of single execution burst (alpha = 1/4). */
		tctx->run_avg_ns = tctx->run_avg_ns
			? (tctx->run_avg_ns * 3 + dur) >> 2
			: dur;

		/*
		 * True 16 ms cumulative-busy window for Track A (mirrors Track B):
		 * accurately measures high-duty-cycle pipe/IPC/render threads
		 * that yield every 100-500 us without under-counting them!
		 */
		if (!tctx->win_start_ns || now < tctx->win_start_ns) {
			tctx->win_start_ns = now - dur;
			tctx->win_busy_ns = dur;
		} else {
			tctx->win_busy_ns += dur;
			u64 elapsed = now - tctx->win_start_ns;

			if (elapsed >= UTIL_WINDOW_NS) {
				raw = (tctx->win_busy_ns << 10) / elapsed;
				if (raw > 1024)
					raw = 1024;
				sample = (u32)((raw * cap_cur) >> 10);

				if (runnable && raw >= 850) {
					u32 sat = cap_cur + (cap_cur >> 2) + 80;

					if (sat > cluster_cap)
						sat = cluster_cap;
					if (sample < sat)
						sample = sat;
				}

				if (sample > tctx->util_ewma)
					tctx->util_ewma = (tctx->util_ewma + sample) >> 1;
				else
					tctx->util_ewma = (tctx->util_ewma * 3 + sample) >> 2;

				tctx->win_start_ns = now;
				tctx->win_busy_ns = 0;
			}
		}

		tctx->last_stop_ts = now;
	}

	if (!dur) {
		const struct chaos_cfg *c = get_cfg();
		u64 def_slice = (u64)c->slice_t2_us * 1000ULL;

		dur = def_slice > p->scx.slice ? (def_slice - p->scx.slice) : 0;
	}

	if (tctx) {
		u64 delta = scale_by_task_weight_inverse(p, dur);

		tctx->vtime += delta;
	}
}

void BPF_STRUCT_OPS(chaos_tick, struct task_struct *p)
{
	const struct chaos_cfg *c = get_cfg();
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx();
	u32 umin = p->uclamp[0].active ? p->uclamp[0].value
				       : (tctx ? tctx->uclamp_min : 0);
	u32 umax = p->uclamp[1].active ? p->uclamp[1].value
				       : (tctx && tctx->uclamp_max ? tctx->uclamp_max : 1024);
	u32 cap_cur = cpu_cap_cur(cpu);
	u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
	bool heavy_sat = (cctx && cctx->util_ewma >= 400) ||
			 (tctx && tctx->util_ewma >= 400);
	u32 sat = heavy_sat ? (cap_cur + (cap_cur >> 1) + 128)
			    : (cap_cur + (cap_cur >> 2) + 80);

	if (umin > 1024)
		umin = 1024;
	if (umax == 0 || umax > 1024)
		umax = 1024;
	if (sat > cluster_cap)
		sat = cluster_cap;

	u64 run_ns = (tctx && tctx->last_run_ts && now > tctx->last_run_ts)
		     ? (now - tctx->last_run_ts) : 0;
	u64 c_elapsed = (cctx && cctx->win_start_ns && now > cctx->win_start_ns)
			? (now - cctx->win_start_ns) : 0;
	u64 c_busy_est = cctx ? cctx->busy_ns : 0;
	bool cpu_hot;
	bool sustained;

	if (cctx && cctx->is_busy && cctx->last_busy_ts && now > cctx->last_busy_ts) {
		u64 d = now - cctx->last_busy_ts;

		if (d > MAX_DUR_CLAMP_NS)
			d = MAX_DUR_CLAMP_NS;
		c_busy_est += d;
	}
	/*
	 * Calm-idle immune yet pipe/IPC responsive: ramp on tick when EITHER
	 * the current task ran >=2.5 ms uninterrupted OR the CPU duty cycle
	 * over the last >=4 ms is >=75% busy (e.g. dd|sha256sum, binder, render).
	 */
	cpu_hot = c_elapsed >= 4000000ULL && (c_busy_est * 100ULL >= c_elapsed * 75ULL);
	sustained = run_ns >= 2500000ULL || cpu_hot;

	cctx_account_busy(cctx, cpu, now, false, sustained);

	if (cctx && cpu_hot && sat > cctx->util_ewma) {
		cctx->util_ewma = heavy_sat
			? ((cctx->util_ewma + sat * 3) >> 2)
			: ((cctx->util_ewma + sat) >> 1);
	}

	if (tctx) {
		if (tctx->tier == TIER_BACKGROUND &&
		    ((is_c1_cpu(cpu) && scx_bpf_dsq_nr_queued(DSQ_C1_CRIT) > 0) ||
		     (is_c0_cpu(cpu) && scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) > 0)))
			p->scx.slice = 0;
		if (sustained && sat > tctx->util_ewma) {
			tctx->util_ewma = heavy_sat
				? ((tctx->util_ewma + sat * 3) >> 2)
				: ((tctx->util_ewma + sat) >> 1);
		}
		update_cpuperf(cpu, c, cctx, now, tctx->util_ewma, umin, umax,
			       tctx->tier, tctx->vendor_hot != 0);
	}

	/*
	 * One-shot post-attach 8-CPU sweep: scx_enable() initializes every CPU's
	 * rq->scx.cpuperf_target to SCX_CPUPERF_ONE (1024). Any idle CPU never
	 * visited under packing (cpu2..5, cpu6..7) would otherwise pin its whole
	 * cpufreq policy at Fmax. Kick unvisited CPUs once 5ms after attach.
	 */
	{
		u64 its = init_flush_ts;

		if (its && now > its && (now - its) >= C1_IDLE_FLUSH_NS) {
			u32 fm;

			init_flush_ts = 0;
			fm = __sync_fetch_and_add(&cpu_flush_mask, 0) &
			     __sync_fetch_and_add(&online_mask, 0);
			if (fm) {
				#pragma unroll
				for (s32 k = CHAOS_C0_START; k <= CHAOS_C1_END; k++) {
					if ((fm & (1U << k)) && k != cpu)
						scx_bpf_kick_cpu(k, SCX_KICK_IDLE);
				}
			}
		}
	}

	/*
	 * C1 idle-latch flush: if C1 went completely idle <4ms after a burst,
	 * cpufreq_chaos down_rate_limit_us may reject the initial drop to 0.
	 * Kick BOTH idle C1 cores once 5ms have elapsed so neither holds a
	 * stale cpuperf_target in shared policy6.
	 */
	if (is_c0_cpu(cpu)) {
		u64 fts = c1_idle_flush_ts;

		if (fts && now > fts && (now - fts) >= C1_IDLE_FLUSH_NS) {
			c1_idle_flush_ts = 0;
			if ((__sync_fetch_and_add(&c1_busy_mask, 0) & CHAOS_C1_MASK) == 0) {
				u32 om1 = __sync_fetch_and_add(&online_mask, 0) & CHAOS_C1_MASK;

				if (om1) {
					__sync_fetch_and_or(&cpu_flush_mask, om1);
					if (om1 & (1U << CHAOS_C1_START))
						scx_bpf_kick_cpu(CHAOS_C1_START, SCX_KICK_IDLE);
					if (om1 & (1U << CHAOS_C1_END))
						scx_bpf_kick_cpu(CHAOS_C1_END, SCX_KICK_IDLE);
				}
			}
		}
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(chaos_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	if (!bpf_task_storage_get(&task_stor, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE))
		return -ENOMEM;
	return 0;
}

void BPF_STRUCT_OPS(chaos_enable, struct task_struct *p)
{
	struct task_ctx *tctx = get_tctx(p);

	if (tctx)
		tctx->vtime = vtime_c0;
}

bool BPF_STRUCT_OPS(chaos_yield, struct task_struct *from,
		    struct task_struct *to)
{
	struct task_ctx *tctx = get_tctx(from);

	if (tctx) {
		u64 vnow = tctx->last_cluster ? vtime_c1 : vtime_c0;
		u64 max_vt = vnow + VTIME_MAX_LAG_NS;

		tctx->vtime += (SLICE_T1_NS >> 1);
		if (time_after(tctx->vtime, max_vt))
			tctx->vtime = max_vt;
	}
	stat_inc(STAT_YIELD);
	return false;
}

void BPF_STRUCT_OPS(chaos_set_cpumask, struct task_struct *p,
		    const struct cpumask *mask)
{
	struct task_ctx *tctx = get_tctx(p);

	if (tctx)
		update_cpumask_cache(p, mask, tctx, false);
}

void BPF_STRUCT_OPS(chaos_cpu_acquire, s32 cpu,
		    struct scx_cpu_acquire_args *args)
{
	if (cpu >= 0 && cpu < CHAOS_NR_CPUS)
		__sync_fetch_and_and(&rt_busy_mask, ~(1U << cpu));
}

void BPF_STRUCT_OPS(chaos_cpu_release, s32 cpu,
		    struct scx_cpu_release_args *args)
{
	u32 moved;

	if (cpu >= 0 && cpu < CHAOS_NR_CPUS)
		__sync_fetch_and_or(&rt_busy_mask, 1U << cpu);

	stat_inc(STAT_RT_PREEMPT);
	/* Immediately flush any SCX task stuck behind RT/DL back to cluster DSQs. */
	moved = scx_bpf_reenqueue_local();
	if (moved) {
		u32 idx = STAT_RT_REENQ;
		u64 *v = bpf_map_lookup_elem(&stats, &idx);

		if (v)
			*v += moved;
	}
}

void BPF_STRUCT_OPS(chaos_cpu_online, s32 cpu)
{
	if (cpu >= 0 && cpu < CHAOS_NR_CPUS) {
		__sync_fetch_and_or(&online_mask, 1U << cpu);
		__sync_fetch_and_add(&hotplug_gen, 1U);
	}
}

void BPF_STRUCT_OPS(chaos_cpu_offline, s32 cpu)
{
	if (cpu >= 0 && cpu < CHAOS_NR_CPUS) {
		__sync_fetch_and_and(&online_mask, ~(1U << cpu));
		__sync_fetch_and_and(&rt_busy_mask, ~(1U << cpu));
		__sync_fetch_and_add(&hotplug_gen, 1U);
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(chaos_init)
{
	const struct cpumask *om;
	s32 err;

	/* Snapshot actual online CPUs at attach time. */
	om = scx_bpf_get_online_cpumask();
	if (om) {
		u32 mask = 0;

		#pragma unroll
		for (s32 c = CHAOS_C0_START; c <= CHAOS_C1_END; c++) {
			if (bpf_cpumask_test_cpu(c, om))
				mask |= (1U << c);
		}
		scx_bpf_put_cpumask(om);
		if (mask)
			online_mask = mask;
	}
	/* Sweep all 8 CPUs' default scx_enable() cpuperf_target=1024 5ms after attach. */
	cpu_flush_mask = online_mask;
	init_flush_ts = bpf_ktime_get_ns();

	err = scx_bpf_create_dsq(DSQ_C0_CRIT, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C0_NORM, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C0_BG, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C1_CRIT, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C1_NORM, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_FALLBACK, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_FALLBACK_BG, -1);
	if (err)
		return err;
	return 0;
}

void BPF_STRUCT_OPS(chaos_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(chaos_ops,
	       .select_cpu		= (void *)chaos_select_cpu,
	       .enqueue			= (void *)chaos_enqueue,
	       .dispatch		= (void *)chaos_dispatch,
	       .running			= (void *)chaos_running,
	       .stopping		= (void *)chaos_stopping,
	       .tick			= (void *)chaos_tick,
	       .yield			= (void *)chaos_yield,
	       .set_cpumask		= (void *)chaos_set_cpumask,
	       .cpu_acquire		= (void *)chaos_cpu_acquire,
	       .cpu_release		= (void *)chaos_cpu_release,
	       .init_task		= (void *)chaos_init_task,
	       .enable			= (void *)chaos_enable,
	       .cpu_online		= (void *)chaos_cpu_online,
	       .cpu_offline		= (void *)chaos_cpu_offline,
	       .init			= (void *)chaos_init,
	       .exit			= (void *)chaos_exit,
	       .timeout_ms		= 5000U,
	       .name			= "chaos");
