// SPDX-License-Identifier: GPL-2.0
/*
 * chaos.bpf.c - General-purpose, multi-scenario sched_ext BPF scheduler (v5.0)
 * for Snapdragon 8 Elite (SM8750 Oryon 2+6: C0=cpu0..5 cap=836 max=3532 MHz,
 * C1=cpu6..7 cap=1024 max=4089 MHz, dual 12 MiB L2 clusters) paired with
 * built-in cpufreq_chaos + ColorOS semantic sensor bridge (Run #130+).
 *
 * v5.0 architecture upgrades:
 *  - Zero-bloat 8-bit cpumask bitmask operations (direct single-load masks +
 *    tctx->allowed_mask cache) eliminating ~200 unrolled kfunc call sites and
 *    collapsing hot-path JIT code footprint & iTLB/L1i pressure.
 *  - Single-entry per-CPU stats struct (1 lookup per callback vs 50+ lookups)
 *    and 64B cacheline-isolated .bss cpu_ctxs[8] (zero per-CPU map lookups).
 *  - Linearizable 64-bit perf_state CAS + 2.5 ms one-shot bpf_timer deferred
 *    idle-drop: eliminates mid-frame 556<->Fmax micro-idle DVFS thrashing
 *    while guaranteeing 0% idle Fmax latch across NOHZ deep sleep (and sweeps
 *    scx_enable()'s initial cpuperf=1024 without waking sleeping CPUs via IPI).
 *  - Per-CPU pinned task (nr_cpus_allowed == 1) direct SCX_DSQ_LOCAL fast path,
 *    bypassing global DSQ_FALLBACK spinlock contention for ksoftirqd/kworker.
 *  - Preempt Tier 3 background on C0 BEFORE overflowing Tier 0 to Prime C1;
 *    align non-T0 C1 overflow with dispatch steal_min to prevent idle C1 wakeups.
 *  - Smart SCX_WAKE_SYNC direct waker-CPU placement under C0 saturation for
 *    synchronous Binder/UI IPC; stop kthreads from polluting 1-hop T0 inheritance.
 */
#include <scx/common.bpf.h>
#include "chaos.h"

char _license[] SEC("license") = "GPL";

#define CHAOS_PF_KTHREAD	0x00200000U
#define CHAOS_SCHED_BATCH	3U
#define CHAOS_SCHED_IDLE	5U
#define CHAOS_DEFAULT_PRIO	120
#define CHAOS_CLOCK_MONOTONIC	1

#define CHAOS_READ_ONCE(x)	(*(volatile typeof(x) *)&(x))
#define CHAOS_WRITE_ONCE(x, v)	(*(volatile typeof(x) *)&(x) = (v))

#define CHAOS_C0_FMIN_PERF	140U	/* Strictly inside C0 556.8 MHz OPP (perf~131, cap=836) */
#define CHAOS_C1_FMIN_PERF	230U	/* Strictly inside C1 1017.6 MHz OPP (perf~255, cap=1024) */

#define UTIL_WINDOW_NS		(16000000ULL)	/* 16 ms window (~WALT responsiveness) */
#define MAX_DUR_CLAMP_NS	(32000000ULL)	/* Guard against suspend/clock jumps */
#define VTIME_MAX_LAG_NS	(8000000ULL)	/* 8 ms max sleep credit & drift bound */
#define VTIME_T0_CREDIT_NS	(2500000ULL)	/* 2.5 ms priority lead for Tier 0 */
#define VTIME_T1_CREDIT_NS	(1000000ULL)	/* 1.0 ms priority lead for Tier 1 bursts */
#define SLICE_T1_NS		(3500000ULL)	/* 3.5 ms slice for Tier 1 short bursts */
#define SLICE_T3_NS		(2500000ULL)	/* 2.5 ms slice for Tier 3 background */
#define DVFS_MIN_INTERVAL_NS	(500000ULL)	/* 500 us upward gate (matches cpufreq_chaos) */
#define DVFS_DOWN_INTERVAL_NS	(4000000ULL)	/* 4 ms downward gate while busy (sole limiter) */
#define DVFS_IDLE_GRACE_NS	(1500000ULL)	/* 1.5 ms daily/UI micro-idle grace */
#define DVFS_GAME_IDLE_GRACE_NS	(8000000ULL)	/* 8 ms game frame-coherent GPU-wait grace */
#define GAME_ACTIVE_TTL_NS	(50000000ULL)	/* 50 ms active-game sensor latch window */
#define WAKE_SYNC_STREAK_MAX	3U		/* Max consecutive sync bypasses when dhint!=0 */
#define INIT_FLUSH_NS		(5000000ULL)	/* 5 ms post-attach sweep for cpuperf=1024 */
#define EVAL_DEDUP_TTL_NS	(50000ULL)	/* 50 us select_cpu->enqueue eval_task dedup */
#define TASK_HINTS_TTL_NS	(2000000ULL)	/* 2 ms task_group uclamp/lat_sens cache */
#define VENDOR_THINT_TTL_NS	(4000000ULL)	/* 4 ms per-task vendor hint cache */
#define VENDOR_FHINT_TTL_NS	(1000000ULL)	/* 1 ms per-CPU vendor frame hint cache */

/* Packed 64-bit linearizable per-CPU DVFS state: [63:32]=gen, [16]=busy, [15:0]=perf. */
#define PERF_STATE_PACK(gen, busy, perf) \
	((((u64)(gen)) << 32) | (((u64)((busy) & 1U)) << 16) | ((u64)((perf) & 0xffffU)))
#define PERF_STATE_PERF(s)	((u32)((s) & 0xffffULL))
#define PERF_STATE_BUSY(s)	((u32)(((s) >> 16) & 1ULL))
#define PERF_STATE_GEN(s)	((u32)((s) >> 32))

/* Weak vendor semantic sensor kfuncs (exported by Run #130+ 0026 patch). */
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

/* Compile-time fallback defaults (mirrors PROFILE_AUTO). */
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
	.dvfs_deadband     = 36,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
};

UEI_DEFINE(uei);

/*
 * Cacheline-isolated globals to prevent cross-cluster MESI ping-pong.
 */
static u32 online_mask __attribute__((aligned(64))) = 0xffU;
static u32 hotplug_gen = 1U;		/* Shares read-mostly line with online_mask */

static u64 vtime_c0 __attribute__((aligned(64)));
static u64 vtime_c1 __attribute__((aligned(64)));
static u32 rt_busy_mask __attribute__((aligned(64)));		/* CPUs preempted by RT/DL/STOP */
static u32 cpu_t3_mask __attribute__((aligned(64)));		/* CPUs currently running Tier 3 */
static u32 cpu_flush_mask __attribute__((aligned(64)));		/* Initial/hotplug cpuperf(0) mask */
static u32 pending_drop_mask __attribute__((aligned(64)));	/* Deferred micro-idle drop mask */
static u32 drop_timer_armed;					/* Shares line with pending_drop_mask */
static u32 dsq_hint_mask __attribute__((aligned(64)));		/* Dekker-safe non-empty DSQ bitmask */
static u64 game_active_until_ts __attribute__((aligned(64)));	/* Active FRAME_GROUP_GAME window */
static u64 c0_last_down_ts __attribute__((aligned(64)));	/* C0 cluster-wide busy drop gate */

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
	u32 cpumask_gen;		/* Matches hotplug_gen when allowed_mask is valid */
	u16 uclamp_min;			/* Cached effective uclamp_min (0..1024) */
	u16 uclamp_max;			/* Cached effective uclamp_max (0..1024) */
	u16 tg_uclamp_min;		/* Cached task_group uclamp_min (0..1024) */
	u16 tg_uclamp_max;		/* Cached task_group uclamp_max (0..1024) */
	u8  allowed_mask;		/* Cached 8-bit allowed & online CPU bitmask */
	u8  last_cluster;		/* 0 = C0, 1 = C1 */
	u8  tier;			/* Last evaluated enum chaos_tier */
	u8  t0_direct;			/* 1 = direct user Tier 0 (grants 1-hop / preempt) */
	u8  vendor_hot;			/* Cached: ColorOS UX/IM/FBG critical task */
	u8  lat_sens;			/* Cached: task_group latency_sensitive flag */
	u8  last_want_c1;		/* Cached want_c1 from last eval_task() */
	u8  vendor_heavy;		/* Cached: ColorOS heavy/animator/game thread */
};

struct cpu_ctx {
	u64 perf_state;			/* Linearizable [gen:32 | busy:1 | perf:16] */
	u64 last_perf_ts;		/* Last scx_bpf_cpuperf_set() timestamp */
	u64 last_idle_ts;		/* Timestamp CPU entered idle */
	u64 win_start_ns;		/* Current 16 ms aggregation window start */
	u64 last_busy_ts;		/* Last timestamp CPU began/accounted busy time */
	u64 busy_ns;			/* Accumulated busy ns in current window */
	u64 fhint_any;			/* Cached scx_bpf_chaos_frame_hint(U32_MAX) */
	u64 fhint_any_ts;		/* Timestamp of last fhint_any read */
	u64 fhint_c1;			/* Cached scx_bpf_chaos_frame_hint(1) */
	u64 fhint_c1_ts;		/* Timestamp of last fhint_c1 read */
	u32 util_ewma;			/* Per-CPU aggregated util (0..1024, sys scale) */
	u32 disp_seq;			/* Anti-starvation fair-drain dispatch counter */
	u8  is_busy;
	u8  cur_tier;			/* Cached local tier (0=other/idle, 1=T3) */
	u8  sync_streak;		/* Consecutive SCX_WAKE_SYNC bypasses since dispatch */
	u8  pad[5];
} __attribute__((aligned(64)));

/* 64B cacheline-isolated per-CPU contexts in .bss (zero map lookup, timer-accessible). */
static struct cpu_ctx cpu_ctxs[CHAOS_NR_CPUS] __attribute__((aligned(64)));

struct drop_timer_val {
	struct bpf_timer timer;
};

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__type(key, u32);
	__type(value, struct drop_timer_val);
	__uint(max_entries, 1);
} drop_timer_map SEC(".maps");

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
	__uint(value_size, sizeof(struct chaos_stats));
	__uint(max_entries, 1);
} stats SEC(".maps");

static __always_inline struct chaos_stats *get_stats(void)
{
	u32 zero = 0;

	return bpf_map_lookup_elem(&stats, &zero);
}

static __always_inline void stat_add(struct chaos_stats *st, u32 idx, u64 n)
{
	if (st && idx < STAT_NR)
		st->cnt[idx] += n;
}

static __always_inline void stat_inc(struct chaos_stats *st, u32 idx)
{
	if (st && idx < STAT_NR)
		st->cnt[idx]++;
}

static __always_inline void stat_inc_tier(struct chaos_stats *st, u8 tier)
{
	if (st) {
		u32 t = (u32)(tier & 3U);

		st->cnt[STAT_TIER0 + t]++;
	}
}

static __always_inline bool is_c1_cpu(s32 cpu)
{
	return cpu >= CHAOS_C1_START && cpu <= CHAOS_C1_END;
}

static __always_inline bool is_c0_cpu(s32 cpu)
{
	return cpu >= CHAOS_C0_START && cpu <= CHAOS_C0_END;
}

static __always_inline struct cpu_ctx *get_cctx_cpu(s32 cpu)
{
	return &cpu_ctxs[cpu & 7];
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

/* Branch-minimal lowest set bit for an 8-bit non-zero mask (1..255). */
static __always_inline s32 first_bit8(u32 m)
{
	u32 c = 0;

	if (!(m & 0x0fU)) {
		c += 4;
		m >>= 4;
	}
	if (!(m & 0x03U)) {
		c += 2;
		m >>= 2;
	}
	if (!(m & 0x01U))
		c += 1;
	return (s32)c;
}

/* Single-load 8-bit mask extraction for SM8750 (NR_CPUS == 8, bits[0] holds all CPUs). */
static __always_inline u32 trusted_mask8(const struct cpumask *m)
{
	return (u32)(m->bits[0] & 0xffUL);
}

static __always_inline u32 probe_mask8(const struct cpumask *m)
{
	unsigned long bits = 0;

	if (m && bpf_probe_read_kernel(&bits, sizeof(bits), m) == 0)
		return (u32)(bits & 0xffUL);
	return 0;
}

static __always_inline u32 update_cpumask_cache(struct task_struct *p,
						const struct cpumask *mask,
						struct task_ctx *tctx,
						bool trust_nr_allowed)
{
	u32 om = CHAOS_READ_ONCE(online_mask);
	u32 am;

	if (trust_nr_allowed && p->nr_cpus_allowed >= CHAOS_NR_CPUS)
		am = om;
	else
		am = probe_mask8(mask) & om;

	if (tctx) {
		tctx->allowed_mask = (u8)am;
		tctx->cpumask_gen = CHAOS_READ_ONCE(hotplug_gen);
	}
	return am;
}

static __always_inline u32 get_allowed_mask(struct task_struct *p, struct task_ctx *tctx)
{
	u32 gen = CHAOS_READ_ONCE(hotplug_gen);

	if (tctx) {
		if (likely(tctx->cpumask_gen == gen))
			return (u32)tctx->allowed_mask;
		return update_cpumask_cache(p, p->cpus_ptr, tctx, true);
	}
	return update_cpumask_cache(p, p->cpus_ptr, NULL, true);
}

static __always_inline bool mask_allows_all_c0(u32 allowed)
{
	u32 om0 = CHAOS_READ_ONCE(online_mask) & CHAOS_C0_MASK;

	return om0 != 0 && (allowed & om0) == om0;
}

static __always_inline bool mask_allows_all_c1(u32 allowed)
{
	u32 om1 = CHAOS_READ_ONCE(online_mask) & CHAOS_C1_MASK;

	return om1 != 0 && (allowed & om1) == om1;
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

static __always_inline bool is_game_active(u64 now)
{
	u64 until = CHAOS_READ_ONCE(game_active_until_ts);

	return until != 0 && now < until;
}

static __noinline u64 read_vendor_frame_hint_slow(s32 cpu, u32 cluster_id, u64 now)
{
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	u64 val = scx_bpf_chaos_frame_hint(cluster_id);

	if (cluster_id == 1) {
		cctx->fhint_c1 = val;
		cctx->fhint_c1_ts = now;
	} else {
		cctx->fhint_any = val;
		cctx->fhint_any_ts = now;
		/* Latch active-game window for 50 ms when ColorOS reports GAME frame pressure. */
		u32 factive = (u32)((val >> 16) & 0xffffU);
		u32 fputil = (u32)(val & 0xffffU);

		if ((factive & CHAOS_FBG_GRP_GAME) && fputil >= 120)
			CHAOS_WRITE_ONCE(game_active_until_ts, now + GAME_ACTIVE_TTL_NS);
	}
	return val;
}

static __always_inline u64 read_vendor_frame_hint(s32 cpu, struct cpu_ctx *cctx,
						  u32 cluster_id, u64 now)
{
	if (!bpf_ksym_exists(scx_bpf_chaos_frame_hint))
		return 0;

	if (cluster_id == 1) {
		if (cctx->fhint_c1_ts && now >= cctx->fhint_c1_ts &&
		    (now - cctx->fhint_c1_ts) < VENDOR_FHINT_TTL_NS)
			return cctx->fhint_c1;
		return read_vendor_frame_hint_slow(cpu, 1, now);
	}
	if (cctx->fhint_any_ts && now >= cctx->fhint_any_ts &&
	    (now - cctx->fhint_any_ts) < VENDOR_FHINT_TTL_NS)
		return cctx->fhint_any;
	return read_vendor_frame_hint_slow(cpu, cluster_id, now);
}

static __always_inline void record_t0_latency(struct chaos_stats *st, u64 lat_ns)
{
	if (lat_ns < 50000ULL)
		stat_inc(st, STAT_LAT_LT50);
	else if (lat_ns < 200000ULL)
		stat_inc(st, STAT_LAT_LT200);
	else if (lat_ns < 500000ULL)
		stat_inc(st, STAT_LAT_LT500);
	else if (lat_ns < 2000000ULL)
		stat_inc(st, STAT_LAT_LT2M);
	else if (lat_ns < 8000000ULL)
		stat_inc(st, STAT_LAT_LT8M);
	else
		stat_inc(st, STAT_LAT_GE8M);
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

static __noinline void arm_drop_timer(u64 delay_ns)
{
	u32 zero = 0;

	if (CHAOS_READ_ONCE(drop_timer_armed))
		return;
	if (__sync_val_compare_and_swap(&drop_timer_armed, 0U, 1U) != 0U)
		return;

	struct drop_timer_val *v = bpf_map_lookup_elem(&drop_timer_map, &zero);

	if (v) {
		if (delay_ns < 500000ULL)
			delay_ns = 500000ULL;
		if (bpf_timer_start(&v->timer, delay_ns, 0) != 0)
			CHAOS_WRITE_ONCE(drop_timer_armed, 0U);
	} else {
		CHAOS_WRITE_ONCE(drop_timer_armed, 0U);
	}
}

/*
 * One-shot deferred idle-drop & post-attach/hotplug cpuperf(0) sweep.
 * Runs with NO rq lock held, so scx_bpf_cpuperf_set(k, 0) safely acquires
 * each target CPU's rq lock without waking sleeping CPUs via IPI.
 */
static int drop_timer_cb(void *map, int *key, struct drop_timer_val *val)
{
	struct chaos_stats *st = get_stats();
	u64 now = bpf_ktime_get_ns();
	u64 earliest_rem = 0;
	u32 om, flush, pend, work;

	/* Dekker release before re-reading masks so no concurrent defer is missed. */
	__sync_lock_test_and_set(&drop_timer_armed, 0U);

	om = CHAOS_READ_ONCE(online_mask);
	flush = CHAOS_READ_ONCE(cpu_flush_mask);
	pend = CHAOS_READ_ONCE(pending_drop_mask);
	work = flush | pend;

	for (s32 k = CHAOS_C0_START; k <= CHAOS_C1_END; k++) {
		u32 bit = 1U << k;

		if (!(work & bit))
			continue;

		if (!(om & bit)) {
			if (flush & bit)
				__sync_fetch_and_and(&cpu_flush_mask, ~bit);
			if (pend & bit)
				__sync_fetch_and_and(&pending_drop_mask, ~bit);
			continue;
		}

		struct cpu_ctx *cctx = get_cctx_cpu(k);
		u64 ps = CHAOS_READ_ONCE(cctx->perf_state);
		bool is_flush = (flush & bit) != 0;

		if (is_flush) {
			__sync_fetch_and_and(&cpu_flush_mask, ~bit);
			/*
			 * If CPU k was never visited since scx_enable()/online,
			 * its kernel rq->scx.cpuperf_target is still 1024 while
			 * perf_state is (busy=0, perf=0). Sweep it cleanly to 0.
			 */
			if (!PERF_STATE_BUSY(ps) && PERF_STATE_PERF(ps) == 0) {
				u64 zero_ps = PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, 0U);

				if (__sync_val_compare_and_swap(&cctx->perf_state, ps, zero_ps) == ps) {
					scx_bpf_cpuperf_set(k, 0);
					stat_inc(st, STAT_DVFS_TIMER_DROP);
					u64 ps2 = CHAOS_READ_ONCE(cctx->perf_state);

					if (unlikely(ps2 != zero_ps) &&
					    PERF_STATE_BUSY(ps2) && PERF_STATE_PERF(ps2))
						scx_bpf_cpuperf_set(k, PERF_STATE_PERF(ps2));
				}
				if (pend & bit)
					__sync_fetch_and_and(&pending_drop_mask, ~bit);
				continue;
			}
		}

		if (!(pend & bit))
			continue;

		if (PERF_STATE_BUSY(ps) || PERF_STATE_PERF(ps) == 0) {
			__sync_fetch_and_and(&pending_drop_mask, ~bit);
			continue;
		}

		u64 idle_ts = CHAOS_READ_ONCE(cctx->last_idle_ts);
		u64 grace_ns = is_game_active(now) ? DVFS_GAME_IDLE_GRACE_NS
						   : DVFS_IDLE_GRACE_NS;

		if (idle_ts && now > idle_ts && (now - idle_ts) < grace_ns) {
			u64 rem = grace_ns - (now - idle_ts);

			if (!earliest_rem || rem < earliest_rem)
				earliest_rem = rem;
			continue;
		}

		__sync_fetch_and_and(&pending_drop_mask, ~bit);
		u64 zero_ps = PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, 0U);

		if (__sync_val_compare_and_swap(&cctx->perf_state, ps, zero_ps) != ps)
			continue;

		CHAOS_WRITE_ONCE(cctx->last_perf_ts, now);
		scx_bpf_cpuperf_set(k, 0);
		stat_inc(st, STAT_DVFS_TIMER_DROP);

		/* Linearizability guard: restore target if CPU k woke during rq_lock(). */
		u64 ps2 = CHAOS_READ_ONCE(cctx->perf_state);

		if (unlikely(ps2 != zero_ps) &&
		    PERF_STATE_BUSY(ps2) && PERF_STATE_PERF(ps2))
			scx_bpf_cpuperf_set(k, PERF_STATE_PERF(ps2));
	}

	if (earliest_rem > 0)
		arm_drop_timer(earliest_rem);
	return 0;
}

/*
 * Read effective uclamp_min, uclamp_max (0..1024), and Android task_group
 * latency_sensitive flag.
 */
static __always_inline void read_task_hints(struct task_struct *p,
					    struct task_ctx *tctx, u64 now,
					    u32 *out_umin, u32 *out_umax,
					    bool *out_lat_sens)
{
	u32 umin, umax = 1024;
	u32 tg_min = 0, tg_max = 0;
	bool lat_sens = false;

	if (tctx && tctx->hints_ts && now >= tctx->hints_ts &&
	    (now - tctx->hints_ts) < TASK_HINTS_TTL_NS) {
		tg_min = tctx->tg_uclamp_min;
		tg_max = tctx->tg_uclamp_max;
		lat_sens = tctx->lat_sens != 0;
	} else {
		struct task_group *tg = BPF_CORE_READ(p, sched_task_group);

		if (tg) {
			struct task_group *parent = BPF_CORE_READ(tg, parent);

			lat_sens = BPF_CORE_READ(tg, latency_sensitive) != 0;
			/* Mirror uclamp_tg_restrict(): ignore root_task_group defaults. */
			if (parent && !(p->flags & CHAOS_PF_KTHREAD)) {
				struct uclamp_se tg_uc[2] = {};

				if (bpf_probe_read_kernel(&tg_uc, sizeof(tg_uc),
							  &tg->uclamp[0]) == 0) {
					tg_min = tg_uc[0].value;
					tg_max = tg_uc[1].value;
				}
			}
		}
		if (tctx) {
			tctx->tg_uclamp_min = (u16)tg_min;
			tctx->tg_uclamp_max = (u16)tg_max;
			tctx->lat_sens = lat_sens ? 1 : 0;
			tctx->hints_ts = now;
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

	*out_umin = umin;
	*out_umax = umax;
	*out_lat_sens = lat_sens;
}

static __noinline void cctx_rollover_slow(s32 cpu, u64 now, u64 elapsed, u32 force_sat)
{
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	u32 cap_cur = cpu_cap_cur(cpu);
	u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
	u64 raw = elapsed ? ((cctx->busy_ns << 10) / elapsed) : 0;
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

/*
 * Account busy time into per-CPU aggregated cctx->util_ewma (Track B).
 */
static __always_inline void cctx_account_busy(struct cpu_ctx *cctx, s32 cpu,
					      u64 now, bool is_stop, bool force_sat)
{
	u64 elapsed;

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
	if (unlikely(elapsed >= UTIL_WINDOW_NS))
		cctx_rollover_slow(cpu, now, elapsed, force_sat ? 1U : 0U);
}

/* Transition perf_state idle->busy atomically (zero atomic ops if already busy). */
static __always_inline u64 mark_cpu_busy(struct cpu_ctx *cctx)
{
	u64 ps = CHAOS_READ_ONCE(cctx->perf_state);

	if (likely(PERF_STATE_BUSY(ps)))
		return ps;

	#pragma unroll
	for (int i = 0; i < 2; i++) {
		u64 next = PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 1U,
					   PERF_STATE_PERF(ps));
		u64 old = __sync_val_compare_and_swap(&cctx->perf_state, ps, next);

		if (old == ps)
			return next;
		ps = old;
		if (PERF_STATE_BUSY(ps))
			return ps;
	}
	return ps;
}

/*
 * Single-layer DVFS update driving built-in cpufreq_chaos (exact 1:1 mapping).
 */
static __always_inline void update_cpuperf(s32 cpu, const struct chaos_cfg *c,
					   struct cpu_ctx *cctx,
					   struct chaos_stats *st, u64 now,
					   u32 task_util, u32 umin, u32 umax,
					   u8 tier, bool frame_elig)
{
	u32 cpu_util = cctx->util_ewma;
	u32 demand = task_util > cpu_util ? task_util : cpu_util;
	u32 headroom = c->headroom_pct;
	u32 c0_floor = c->c0_t0_floor;
	bool c0 = is_c0_cpu(cpu);
	u32 target;

	if (c->profile_id == PROFILE_AUTO && c->use_vendor_hints &&
	    tier != TIER_BACKGROUND && (frame_elig || demand >= 90)) {
		u64 fhint = read_vendor_frame_hint(cpu, cctx, 0xffffffffU, now);
		u32 factive = (u32)((fhint >> 16) & 0xffffU);
		u32 fputil = (u32)(fhint & 0xffffU);

		if ((factive & CHAOS_FBG_GRP_CRIT_MASK) && fputil >= 120) {
			if (factive & CHAOS_FBG_GRP_GAME) {
				/*
				 * Sustained game synergy: tighter 110% thermal headroom
				 * (avoids over-volting above SM8750 EM knee) + 1152 MHz
				 * (+0.15% EM cost) floor for frame-eligible game threads.
				 */
				if (headroom < 110)
					headroom = 110;
				if (tier == TIER_INTERACTIVE && frame_elig && c0_floor < 330U)
					c0_floor = 330U;
				stat_inc(st, STAT_GAME_BOOST_HIT);
			} else {
				if (headroom < 116)
					headroom = 116;
				if (tier == TIER_INTERACTIVE && frame_elig && fputil >= 160) {
					/*
					 * Proportional SM8750 EM sweet-spot floor from fputil:
					 * 1152 MHz (perf~330) up to 1555 MHz (perf~430).
					 */
					u32 f_floor = 260U + (fputil >> 2);

					if (f_floor < 330U)
						f_floor = 330U;
					else if (f_floor > 430U)
						f_floor = 430U;
					if (c0_floor < f_floor)
						c0_floor = f_floor;
				}
				stat_inc(st, STAT_FRAME_BOOST_HIT);
			}
		}
	}

	demand = (demand * headroom) / 100U;

	if (umin > demand)
		demand = umin;
	if (umax < 1024 && demand > umax)
		demand = umax;

	if (c0) {
		target = (demand * 1255U) >> 10;
		if (tier == TIER_INTERACTIVE && c0_floor > 0 && target < c0_floor)
			target = c0_floor;
		if (tier == TIER_BACKGROUND && c->t3_perf_cap > 0 && target > c->t3_perf_cap)
			target = c->t3_perf_cap;
		if (target <= CHAOS_C0_FMIN_PERF)
			target = 0;
	} else {
		target = demand;
		if (c->c1_min_perf > 0 && demand >= c->c1_demote_util &&
		    target < c->c1_min_perf)
			target = c->c1_min_perf;
		if (target <= CHAOS_C1_FMIN_PERF)
			target = 0;
	}

	if (target > SCX_CPUPERF_ONE)
		target = SCX_CPUPERF_ONE;

	u64 ps = CHAOS_READ_ONCE(cctx->perf_state);
	u32 prev = PERF_STATE_PERF(ps);
	u32 diff = target > prev ? target - prev : prev - target;

	if (target == prev ||
	    (diff < c->dvfs_deadband && target != 0 && target != SCX_CPUPERF_ONE)) {
		stat_inc(st, STAT_DVFS_SKIP);
		return;
	}

	u64 lts = CHAOS_READ_ONCE(cctx->last_perf_ts);

	if (target != SCX_CPUPERF_ONE && target <= prev + 128 && lts && now > lts) {
		u64 min_iv = target < prev ? DVFS_DOWN_INTERVAL_NS
					   : DVFS_MIN_INTERVAL_NS;
		if ((now - lts) < min_iv) {
			stat_inc(st, STAT_DVFS_RATELIMIT);
			return;
		}
	}

	/* Cluster-wide 4 ms gate on busy C0 downward steps (never blocks idle drops!). */
	if (c0 && target < prev && target > 0) {
		u64 cdl = CHAOS_READ_ONCE(c0_last_down_ts);

		if (cdl && now > cdl && (now - cdl) < DVFS_DOWN_INTERVAL_NS) {
			stat_inc(st, STAT_DVFS_RATELIMIT);
			return;
		}
		CHAOS_WRITE_ONCE(c0_last_down_ts, now);
	}

	CHAOS_WRITE_ONCE(cctx->perf_state,
			 PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 1U, target));
	CHAOS_WRITE_ONCE(cctx->last_perf_ts, now);
	stat_inc(st, STAT_DVFS_SET);
	scx_bpf_cpuperf_set(cpu, target);
}

static __always_inline void set_cpu_tier_mask(s32 cpu, struct cpu_ctx *cctx, u8 tier)
{
	u8 is_t3 = (tier == TIER_BACKGROUND) ? 1 : 0;
	u32 bit;

	if (cctx->cur_tier == is_t3)
		return;
	cctx->cur_tier = is_t3;
	bit = 1U << (cpu & 7);
	if (is_t3)
		__sync_fetch_and_or(&cpu_t3_mask, bit);
	else
		__sync_fetch_and_and(&cpu_t3_mask, ~bit);
}

static __always_inline void drop_cpuperf_idle(s32 cpu, struct cpu_ctx *cctx,
					      struct chaos_stats *st, u64 now)
{
	u32 bit = 1U << (cpu & 7);
	bool force_flush = false;

	if (unlikely(CHAOS_READ_ONCE(cpu_flush_mask) & bit))
		force_flush = (__sync_fetch_and_and(&cpu_flush_mask, ~bit) & bit) != 0;

	set_cpu_tier_mask(cpu, cctx, 0);
	cctx->is_busy = 0;

	u64 ps = CHAOS_READ_ONCE(cctx->perf_state);

	if (unlikely(force_flush)) {
		if (CHAOS_READ_ONCE(pending_drop_mask) & bit)
			__sync_fetch_and_and(&pending_drop_mask, ~bit);
		CHAOS_WRITE_ONCE(cctx->last_idle_ts, now);
		CHAOS_WRITE_ONCE(cctx->last_perf_ts, now);
		__sync_val_compare_and_swap(&cctx->perf_state, ps,
					    PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, 0U));
		stat_inc(st, STAT_DVFS_SET);
		scx_bpf_cpuperf_set(cpu, 0);
		return;
	}

	/* Already idle (e.g. spurious idle kick): don't reset last_idle_ts or race timer. */
	if (!PERF_STATE_BUSY(ps))
		return;

	CHAOS_WRITE_ONCE(cctx->last_idle_ts, now);
	u32 prev = PERF_STATE_PERF(ps);

	if (prev == 0) {
		CHAOS_WRITE_ONCE(cctx->perf_state,
				 PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, 0U));
		return;
	}

	u64 lts = CHAOS_READ_ONCE(cctx->last_perf_ts);
	u64 since_perf = (lts && now > lts) ? (now - lts) : DVFS_DOWN_INTERVAL_NS;

	u64 grace_ns = is_game_active(now) ? DVFS_GAME_IDLE_GRACE_NS
					   : DVFS_IDLE_GRACE_NS;
	u64 imm_thresh = grace_ns > DVFS_DOWN_INTERVAL_NS ? grace_ns : DVFS_DOWN_INTERVAL_NS;

	if (since_perf >= imm_thresh) {
		/* Long enough since last move: drop immediately with zero timer overhead. */
		CHAOS_WRITE_ONCE(cctx->perf_state,
				 PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, 0U));
		CHAOS_WRITE_ONCE(cctx->last_perf_ts, now);
		stat_inc(st, STAT_DVFS_SET);
		scx_bpf_cpuperf_set(cpu, 0);
		return;
	}

	/*
	 * Micro-idle grace (1.5 ms daily/UI, 8 ms game GPU-wait): keep cluster OPP
	 * steady across frame gaps; one-shot bpf_timer guarantees clean drop to 0.
	 */
	CHAOS_WRITE_ONCE(cctx->perf_state,
			 PERF_STATE_PACK(PERF_STATE_GEN(ps) + 1U, 0U, prev));
	__sync_fetch_and_or(&pending_drop_mask, bit);
	stat_inc(st, STAT_DVFS_IDLE_DEFER);
	arm_drop_timer(grace_ns);
}

/*
 * 4-Tier autonomous classification + EM-aligned C1 Prime promotion logic.
 */
static __always_inline void eval_task(struct task_struct *p, struct task_ctx *tctx,
				      const struct chaos_cfg *c,
				      struct chaos_stats *st,
				      u32 allowed, u64 now, bool is_wakeup,
				      u8 *out_tier, bool *out_want_c1,
				      u32 *out_umin, u32 *out_umax)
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
	bool allows_c1 = mask_allows_all_c1(allowed);

	read_task_hints(p, tctx, now, &umin, &umax, &lat_sens);
	*out_umin = umin;
	*out_umax = umax;

	/*
	 * Instant launch boost for newly spawned foreground/UI/display threads
	 * (lat_sens=1, e.g. WeChat/Bilibili/Chrome main & RenderThread): seed
	 * util_ewma=384 once on first wakeup so cold start hits ~1.8 GHz at t=0
	 * instead of crawling from 556 MHz over 16 ms. Zero cost for idle/BG tasks.
	 */
	if (tctx && tctx->last_run_ts == 0 && tctx->util_ewma == 0 &&
	    lat_sens && !is_kthread)
		tctx->util_ewma = 384;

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
	      (CHAOS_READ_ONCE(online_mask) & CHAOS_C1_MASK) && !allows_c1))) {
		tier = TIER_BACKGROUND;
	} else {
		/* Tier 0: Direct interactive/rendering signals. */
		if (umin >= c->t0_uclamp_min) {
			tier = TIER_INTERACTIVE;
			direct_t0 = !is_kthread;
			stat_inc(st, STAT_T0_UCLAMP);
		} else if (lat_sens && (umin > 0 || nice < 0 ||
					(tctx && tctx->util_ewma >= 200))) {
			tier = TIER_INTERACTIVE;
			direct_t0 = !is_kthread;
			stat_inc(st, STAT_T0_LATSENS);
		} else if (!is_kthread && nice <= -4) {
			tier = TIER_INTERACTIVE;
			direct_t0 = true;
			stat_inc(st, STAT_T0_NICE);
		} else if (is_kthread && nice <= -10) {
			/* Fast dispatch for high-prio kworkers without polluting 1-hop T0 inheritance. */
			tier = TIER_INTERACTIVE;
			direct_t0 = false;
			stat_inc(st, STAT_T0_NICE);
		} else if (vendor_crit) {
			tier = TIER_INTERACTIVE;
			direct_t0 = true;
			stat_inc(st, STAT_T0_VENDOR);
		} else if (tctx && now < tctx->inherit_until_ts) {
			tier = TIER_INTERACTIVE;
			stat_inc(st, STAT_T0_INHERIT);
		} else if (is_wakeup && tctx && c->crit_inherit_ms > 0) {
			struct task_struct *waker = bpf_get_current_task_btf();

			if (waker && waker != p) {
				struct task_ctx *wctx = get_tctx(waker);

				if (wctx && wctx->t0_direct) {
					tier = TIER_INTERACTIVE;
					tctx->inherit_until_ts =
						now + (u64)c->crit_inherit_ms * 1000000ULL;
					stat_inc(st, STAT_WAKER_INHERIT);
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

	/* Prime cluster (C1) promotion gated by SM8750 EM knee. */
	if (tier != TIER_BACKGROUND && tctx && allows_c1) {
		u32 promo_util = c->c1_promote_util;

		if (vendor_heavy && c->use_vendor_hints) {
			s32 cur_cpu = (s32)bpf_get_smp_processor_id();
			struct cpu_ctx *cur_cctx = get_cctx_cpu(cur_cpu);
			u64 fhint1 = read_vendor_frame_hint(cur_cpu, cur_cctx, 1, now);
			u32 fputil1 = (u32)(fhint1 & 0xffffU);
			u32 fpref1 = (u32)((fhint1 >> 32) & 0xffffU);

			if ((fpref1 & (CHAOS_FBG_GRP_SF | CHAOS_FBG_GRP_GAME)) &&
			    fputil1 >= 120) {
				promo_util = promo_util > 120 ? promo_util - 120 : 0;
				stat_inc(st, STAT_FRAME_BOOST_HIT);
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
		tctx->vendor_heavy = vendor_heavy ? 1 : 0;
		tctx->uclamp_min = (u16)umin;
		tctx->uclamp_max = (u16)umax;
		tctx->last_want_c1 = want_c1 ? 1 : 0;
		tctx->eval_ts = now;
	}

	*out_tier = tier;
	*out_want_c1 = want_c1;
}

static __always_inline u64 slice_for_task(const struct chaos_cfg *c, u8 tier,
					  bool on_c1, bool heavy_game)
{
	if (tier == TIER_BACKGROUND)
		return SLICE_T3_NS;
	if (tier == TIER_BURST)
		return SLICE_T1_NS;
	/* Give heavy/Prime game & compute threads full 6 ms uninterrupted frame slice. */
	if (on_c1)
		return (u64)c->slice_c1_us * 1000ULL;
	if (tier == TIER_INTERACTIVE)
		return heavy_game ? (u64)c->slice_t2_us * 1000ULL
				  : (u64)c->slice_t0_us * 1000ULL;
	return (u64)c->slice_t2_us * 1000ULL;
}

/* Claim the lowest idle CPU bit in @cand (compact subprog, single JIT copy). */
static __noinline s32 claim_idle_mask(u32 cand)
{
	for (int i = 0; i < CHAOS_NR_CPUS; i++) {
		if (!cand)
			return -1;
		s32 c = first_bit8(cand);

		cand &= cand - 1U;
		if (scx_bpf_test_and_clear_cpu_idle(c))
			return c;
	}
	return -1;
}

/* Try prev_cpu first (hot L1d + L2), then any bit in @cand. */
static __noinline s32 claim_prev_or_mask(s32 prev_cpu, u32 cand)
{
	if (!cand)
		return -1;
	u32 pbit = 1U << (prev_cpu & 7);

	if ((cand & pbit) && scx_bpf_test_and_clear_cpu_idle(prev_cpu))
		return prev_cpu;
	cand &= ~pbit;
	return claim_idle_mask(cand);
}

s32 BPF_STRUCT_OPS(chaos_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	const struct chaos_cfg *c = get_cfg();
	struct chaos_stats *st = get_stats();
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	u32 allowed = get_allowed_mask(p, tctx);
	u8 tier = TIER_NORMAL;
	bool want_c1 = false;
	u32 umin = 0, umax = 1024;
	s32 cpu = -1;

	eval_task(p, tctx, c, st, allowed, now, true, &tier, &want_c1, &umin, &umax);

	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	if (!idle_mask)
		return prev_cpu;

	u32 rt_busy = CHAOS_READ_ONCE(rt_busy_mask);
	u32 idle_avail = trusted_mask8(idle_mask) & allowed & ~rt_busy;

	scx_bpf_put_cpumask(idle_mask);

	if (!mask_allows_all_c0(allowed)) {
		/* Narrow-cpumask tasks: pack BG onto cpu0..1 when allowed, else prev/any idle. */
		if (tier == TIER_BACKGROUND && c->pack_enable) {
			u32 pm = idle_avail & CHAOS_PACK_MASK;

			if (pm) {
				cpu = claim_prev_or_mask(prev_cpu, pm);
				if (cpu >= 0)
					stat_inc(st, STAT_PACK_HIT);
			}
		}
		if (cpu < 0 && idle_avail)
			cpu = claim_prev_or_mask(prev_cpu, idle_avail);
		goto done;
	}

	if (want_c1) {
		u32 c1_idle = idle_avail & CHAOS_C1_MASK;

		if (c1_idle) {
			cpu = claim_prev_or_mask(prev_cpu, c1_idle);
			if (cpu >= 0) {
				if (is_c1_cpu(prev_cpu))
					stat_inc(st, STAT_L2_HIT);
				else
					stat_inc(st, STAT_C1_PROMOTE);
			}
		}
		if (cpu < 0)
			cpu = claim_idle_mask(idle_avail & CHAOS_C0_MASK);
		/*
		 * Synchronous wakeup on C1 when both Prime & Perf cores are busy.
		 * Bounded sync_streak (<3) when dhint!=0 guarantees <2 ms global drain.
		 */
		{
			u32 dhint1 = CHAOS_READ_ONCE(dsq_hint_mask);

			if (cpu < 0 && (wake_flags & SCX_WAKE_SYNC) && tier != TIER_BACKGROUND &&
			    !(dhint1 & (1U << DSQ_C1_CRIT))) {
				s32 wcpu = (s32)bpf_get_smp_processor_id();

				if (is_c1_cpu(wcpu) && ((allowed & ~rt_busy) & (1U << wcpu))) {
					struct cpu_ctx *wcctx = get_cctx_cpu(wcpu);

					if (dhint1 == 0 || tier == TIER_INTERACTIVE ||
					    wcctx->sync_streak < WAKE_SYNC_STREAK_MAX) {
						struct task_struct *waker = bpf_get_current_task_btf();

						if (waker && waker != p &&
						    scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL_ON | wcpu) == 0) {
							if (dhint1 != 0)
								wcctx->sync_streak++;
							cpu = wcpu;
							stat_inc(st, STAT_WAKE_SYNC_HIT);
							if (is_c1_cpu(prev_cpu))
								stat_inc(st, STAT_L2_HIT);
						}
					}
				}
			}
		}
	} else {
		bool do_pack = false;
		u32 dhint = CHAOS_READ_ONCE(dsq_hint_mask);

		if (c->pack_enable) {
			if (tier == TIER_BACKGROUND) {
				do_pack = true;
			} else if (tier != TIER_INTERACTIVE && tctx &&
				   tctx->util_ewma < c->pack_util_thresh &&
				   !(dhint & ((1U << DSQ_C0_CRIT) | (1U << DSQ_C0_NORM)))) {
				do_pack = true;
			}
		}

		if (do_pack) {
			u32 pm = idle_avail & CHAOS_PACK_MASK;

			if (pm) {
				cpu = claim_prev_or_mask(prev_cpu, pm);
				if (cpu >= 0) {
					stat_inc(st, STAT_PACK_HIT);
					if (is_c0_cpu(prev_cpu))
						stat_inc(st, STAT_L2_HIT);
				}
			}
		}

		if (cpu < 0) {
			u32 c0_idle = idle_avail & CHAOS_C0_MASK;

			if (c0_idle) {
				cpu = claim_prev_or_mask(prev_cpu, c0_idle);
				if (cpu >= 0 && is_c0_cpu(prev_cpu))
					stat_inc(st, STAT_L2_HIT);
			}
		}

		/*
		 * All 6 C0 cores are busy.
		 * 1) Synchronous Binder/UI/Pipe IPC (SCX_WAKE_SYNC): direct hot-L1d
		 *    local handoff on waker CPU. Unlimited when dhint==0; bounded by
		 *    per-CPU sync_streak < 3 when any global DSQ is non-empty (and
		 *    never bypasses waiting DSQ_C0_CRIT), guaranteeing <2 ms drain
		 *    and zero watchdog starvation while preserving full pipe throughput.
		 */
		if (cpu < 0 && (wake_flags & SCX_WAKE_SYNC) && tier != TIER_BACKGROUND &&
		    !(dhint & (1U << DSQ_C0_CRIT))) {
			s32 wcpu = (s32)bpf_get_smp_processor_id();

			if (is_c0_cpu(wcpu) && ((allowed & ~rt_busy) & (1U << wcpu))) {
				struct cpu_ctx *wcctx = get_cctx_cpu(wcpu);

				if (dhint == 0 || tier == TIER_INTERACTIVE ||
				    wcctx->sync_streak < WAKE_SYNC_STREAK_MAX) {
					struct task_struct *waker = bpf_get_current_task_btf();

					if (waker && waker != p &&
					    scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL_ON | wcpu) == 0) {
						if (dhint != 0)
							wcctx->sync_streak++;
						cpu = wcpu;
						stat_inc(st, STAT_WAKE_SYNC_HIT);
						if (is_c0_cpu(prev_cpu))
							stat_inc(st, STAT_L2_HIT);
					}
				}
			}
		}

		/*
		 * 2) Overflow to idle Prime C1 only if:
		 *    - Not Tier 3 background;
		 *    - For direct Tier 0: DO NOT wake C1 when a Tier 3 background
		 *      victim on C0 can be preempted instead (stay in C0 12 MiB L2!);
		 *    - For Tier 1/2: require real C0 backlog (>=2 queued or util>=250)
		 *      so transient 100 us micro-bursts never wake Prime C1.
		 */
		if (cpu < 0 && tier != TIER_BACKGROUND && c->c1_overflow_t0 &&
		    (idle_avail & CHAOS_C1_MASK)) {
			u32 t3_c0 = CHAOS_READ_ONCE(cpu_t3_mask) & CHAOS_C0_MASK &
				    allowed & ~rt_busy;
			bool prefer_c0_preempt = (tier == TIER_INTERACTIVE && tctx &&
						  tctx->t0_direct && t3_c0 != 0);

			if (!prefer_c0_preempt &&
			    (tier == TIER_INTERACTIVE ||
			     (tctx && tctx->util_ewma >= 250) ||
			     ((dhint & (1U << DSQ_C0_CRIT)) &&
			      scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) > 0) ||
			     ((dhint & (1U << DSQ_C0_NORM)) &&
			      scx_bpf_dsq_nr_queued(DSQ_C0_NORM) >= 2))) {
				cpu = claim_idle_mask(idle_avail & CHAOS_C1_MASK);
				if (cpu >= 0)
					stat_inc(st, STAT_C1_PROMOTE);
			}
		}
	}

done:
	if (cpu >= 0) {
		bool heavy_game = tctx && tctx->vendor_heavy && is_game_active(now);

		if (tctx)
			tctx->enq_ts = now;
		stat_inc(st, STAT_LOCAL_FAST);
		stat_inc_tier(st, tier);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
				   slice_for_task(c, tier, is_c1_cpu(cpu), heavy_game), 0);
		return cpu;
	}

	return prev_cpu;
}

/* O(1) idle kick in @range_mask using single-load bitmasks (compact subprog). */
static __noinline bool kick_idle_mask(u32 allowed, u32 range_mask)
{
	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	u32 cand;

	if (!idle_mask)
		return false;
	cand = trusted_mask8(idle_mask) & allowed & range_mask & ~CHAOS_READ_ONCE(rt_busy_mask);
	scx_bpf_put_cpumask(idle_mask);

	if (cand) {
		scx_bpf_kick_cpu(first_bit8(cand), SCX_KICK_IDLE);
		return true;
	}
	return false;
}

/* O(1) Tier 3 preemption in @range_mask (compact subprog, atomic bit-claim). */
static __noinline bool preempt_t3_mask(u32 allowed, u32 range_mask)
{
	u32 t3 = CHAOS_READ_ONCE(cpu_t3_mask);

	if (!t3)
		return false;
	s32 cur_cpu = (s32)bpf_get_smp_processor_id();
	u32 avail = CHAOS_READ_ONCE(online_mask) & ~CHAOS_READ_ONCE(rt_busy_mask) &
		    allowed & range_mask;

	if (cur_cpu >= 0 && cur_cpu < CHAOS_NR_CPUS)
		avail &= ~(1U << cur_cpu);

	u32 cand = t3 & avail;

	if (!cand)
		return false;
	s32 victim = first_bit8(cand);

	if (__sync_fetch_and_and(&cpu_t3_mask, ~(1U << victim)) & (1U << victim)) {
		stat_inc(get_stats(), STAT_T0_PREEMPT);
		scx_bpf_kick_cpu(victim, SCX_KICK_PREEMPT);
		return true;
	}
	return false;
}

/* Dekker-safe non-empty DSQ bitmark (full seq_cst barrier after dsq_insert). */
static __always_inline void dsq_mark_nonempty(u32 id)
{
	__sync_fetch_and_or(&dsq_hint_mask, 1U << id);
}

/*
 * O(1) empty-skipping DSQ consumer with Dekker re-check (zero false negatives).
 * When all 7 DSQs are empty (89% of daily UI dispatches), skips all 7 kernel
 * rhashtable_lookup() kfunc calls in 2 instructions.
 */
static __noinline bool dsq_try_consume(u32 id)
{
	u32 bit = 1U << id;

	if (!(CHAOS_READ_ONCE(dsq_hint_mask) & bit))
		return false;
	if (scx_bpf_dsq_move_to_local(id))
		return true;
	/* Only clear hint bit if queue is actually empty (handles narrow-cpumask skips). */
	if (scx_bpf_dsq_nr_queued(id) == 0) {
		__sync_fetch_and_and(&dsq_hint_mask, ~bit);
		/* Dekker re-check after full-barrier clear: guarantees zero missed tasks. */
		if (unlikely(scx_bpf_dsq_nr_queued(id) > 0)) {
			__sync_fetch_and_or(&dsq_hint_mask, bit);
			return scx_bpf_dsq_move_to_local(id);
		}
	}
	return false;
}

void BPF_STRUCT_OPS(chaos_enqueue, struct task_struct *p, u64 enq_flags)
{
	const struct chaos_cfg *c = get_cfg();
	struct chaos_stats *st = get_stats();
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	u32 allowed = get_allowed_mask(p, tctx);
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
		eval_task(p, tctx, c, st, allowed, now, (enq_flags & SCX_ENQ_WAKEUP) != 0,
			  &tier, &want_c1, &umin, &umax);
	}
	if (tctx)
		tctx->enq_ts = now;
	stat_inc_tier(st, tier);

	bool heavy_game = tctx && tctx->vendor_heavy && is_game_active(now);

	/*
	 * Zero-contention fast path for per-CPU pinned tasks (ksoftirqd/N,
	 * kworker/N:*, erofs_worker/N): dispatch straight to their sole CPU's
	 * SCX_DSQ_LOCAL instead of bouncing through global DSQ_FALLBACK.
	 */
	if (p->nr_cpus_allowed == 1) {
		s32 tcpu = scx_bpf_task_cpu(p);

		if (tcpu >= 0 && tcpu < CHAOS_NR_CPUS && allowed == (1U << tcpu)) {
			stat_inc(st, STAT_PINNED_LOCAL);
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
					   slice_for_task(c, tier, is_c1_cpu(tcpu), heavy_game),
					   enq_flags);
			return;
		}
	}

	/* Multi-CPU narrow-cpumask guard (e.g. cpuset 1-5 / 0-3): safe DSQ_FALLBACK*. */
	if (!mask_allows_all_c0(allowed)) {
		if (tier == TIER_BACKGROUND) {
			stat_inc(st, STAT_ENQ_FALLBACK_BG);
			scx_bpf_dsq_insert(p, DSQ_FALLBACK_BG,
					   slice_for_task(c, tier, false, false), enq_flags);
			dsq_mark_nonempty(DSQ_FALLBACK_BG);
			if (!c->pack_enable || !kick_idle_mask(allowed, CHAOS_PACK_MASK))
				kick_idle_mask(allowed, 0xffU);
		} else {
			stat_inc(st, STAT_ENQ_FALLBACK);
			scx_bpf_dsq_insert(p, DSQ_FALLBACK,
					   slice_for_task(c, tier, false, heavy_game), enq_flags);
			dsq_mark_nonempty(DSQ_FALLBACK);
			kick_idle_mask(allowed, 0xffU);
		}
		return;
	}

	/*
	 * Anti-C1-pileup: when both Prime cores are busy and DSQ_C1_CRIT already
	 * has waiting threads (>=1 in active game, >=2 for general UI/launch bursts),
	 * steer excess heavy threads onto C0 Perf (3.53 GHz, 6 cores, 12 MiB L2).
	 */
	if (want_c1 && mask_allows_all_c1(allowed)) {
		if (CHAOS_READ_ONCE(dsq_hint_mask) & (1U << DSQ_C1_CRIT)) {
			s32 c1_q = scx_bpf_dsq_nr_queued(DSQ_C1_CRIT);
			s32 pileup_lim = is_game_active(now) ? 1 : 2;

			if (c1_q >= pileup_lim) {
				stat_inc(st, STAT_C1_ANTI_PILEUP);
				want_c1 = false;
			}
		}
	}

	if (want_c1 && mask_allows_all_c1(allowed)) {
		u64 vnow = CHAOS_READ_ONCE(vtime_c1);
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
			stat_inc(st, STAT_ENQ_C1_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_CRIT,
						 slice_for_task(c, tier, true, heavy_game),
						 vtime, enq_flags);
			dsq_mark_nonempty(DSQ_C1_CRIT);
		} else {
			if (tier == TIER_BURST && vtime > VTIME_T1_CREDIT_NS)
				vtime -= VTIME_T1_CREDIT_NS;
			stat_inc(st, STAT_ENQ_C1_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_NORM,
						 slice_for_task(c, tier, true, heavy_game),
						 vtime, enq_flags);
			dsq_mark_nonempty(DSQ_C1_NORM);
		}
		if (!kick_idle_mask(allowed, CHAOS_C1_MASK) &&
		    tier == TIER_INTERACTIVE && tctx && tctx->t0_direct)
			preempt_t3_mask(allowed, CHAOS_C1_MASK);
		return;
	}

	/* Default: Cluster 0 (6x Perf, shared 12 MiB L2). */
	{
		u64 vnow = CHAOS_READ_ONCE(vtime_c0);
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
			stat_inc(st, STAT_ENQ_C0_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_CRIT,
						 slice_for_task(c, tier, false, heavy_game),
						 vtime, enq_flags);
			dsq_mark_nonempty(DSQ_C0_CRIT);
			if (!kick_idle_mask(allowed, CHAOS_C0_MASK) &&
			    tctx && tctx->t0_direct)
				preempt_t3_mask(allowed, CHAOS_C0_MASK);
		} else if (tier == TIER_BACKGROUND) {
			stat_inc(st, STAT_ENQ_C0_BG);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_BG,
						 slice_for_task(c, tier, false, false),
						 vtime, enq_flags);
			dsq_mark_nonempty(DSQ_C0_BG);
			if (!c->pack_enable ||
			    scx_bpf_dsq_nr_queued(DSQ_C0_BG) >= 3 ||
			    !kick_idle_mask(allowed, CHAOS_PACK_MASK))
				kick_idle_mask(allowed, CHAOS_C0_MASK);
		} else {
			if (tier == TIER_BURST && vtime > VTIME_T1_CREDIT_NS)
				vtime -= VTIME_T1_CREDIT_NS;
			stat_inc(st, STAT_ENQ_C0_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_NORM,
						 slice_for_task(c, tier, false, heavy_game),
						 vtime, enq_flags);
			dsq_mark_nonempty(DSQ_C0_NORM);
			kick_idle_mask(allowed, CHAOS_C0_MASK);
		}
	}
}

static __always_inline bool c0_has_idle_cpu(void)
{
	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	bool found;

	if (!idle_mask)
		return false;
	found = (trusted_mask8(idle_mask) & CHAOS_C0_MASK & ~CHAOS_READ_ONCE(rt_busy_mask)) != 0;
	scx_bpf_put_cpumask(idle_mask);
	return found;
}

void BPF_STRUCT_OPS(chaos_dispatch, s32 cpu, struct task_struct *prev)
{
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	struct chaos_stats *st = get_stats();
	u32 dhint = CHAOS_READ_ONCE(dsq_hint_mask);

	/* Reset bounded SCX_WAKE_SYNC budget whenever CPU enters dispatch(). */
	cctx->sync_streak = 0;

	/* Ultra-fast empty path (~89% of daily UI dispatches): zero rhashtable lookups! */
	if (likely(!dhint)) {
		drop_cpuperf_idle(cpu, cctx, st, bpf_ktime_get_ns());
		return;
	}

	u32 seq = cctx->disp_seq++;

	if (is_c1_cpu(cpu)) {
		if ((seq & 7) == 0 && dsq_try_consume(DSQ_FALLBACK_BG))
			return;
		if ((seq & 7) == 4 && dsq_try_consume(DSQ_C1_NORM))
			return;

		if (dsq_try_consume(DSQ_C1_CRIT))
			return;
		if (dsq_try_consume(DSQ_C1_NORM))
			return;
		if (dsq_try_consume(DSQ_FALLBACK))
			return;

		if ((dhint & ((1U << DSQ_C0_CRIT) | (1U << DSQ_C0_NORM))) &&
		    !c0_has_idle_cpu()) {
			const struct chaos_cfg *c = get_cfg();

			if (c->c1_overflow_t0 && dsq_try_consume(DSQ_C0_CRIT)) {
				stat_inc(st, STAT_C1_STEAL);
				return;
			}

			if (dhint & (1U << DSQ_C0_NORM)) {
				s32 c0_norm_nr = scx_bpf_dsq_nr_queued(DSQ_C0_NORM);
				s32 steal_min = 1;

				if (c0_norm_nr > 0) {
					u64 now_c1 = bpf_ktime_get_ns();

					if (is_game_active(now_c1)) {
						/* Keep C1 12 MiB L2 clean for game threads. */
						steal_min = 2;
					} else if (c->profile_id == PROFILE_AUTO) {
						if (c->use_vendor_hints) {
							u64 fhint1 = read_vendor_frame_hint(cpu, cctx, 1,
											    now_c1);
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
					    dsq_try_consume(DSQ_C0_NORM)) {
						stat_inc(st, STAT_C1_STEAL);
						return;
					}
				} else {
					/* Clear stale C0_NORM hint with Dekker re-check. */
					__sync_fetch_and_and(&dsq_hint_mask, ~(1U << DSQ_C0_NORM));
					if (unlikely(scx_bpf_dsq_nr_queued(DSQ_C0_NORM) > 0))
						__sync_fetch_and_or(&dsq_hint_mask, 1U << DSQ_C0_NORM);
				}
			}
		}

		if (dsq_try_consume(DSQ_FALLBACK_BG))
			return;
		if ((CHAOS_READ_ONCE(online_mask) & CHAOS_C0_MASK) == 0 &&
		    dsq_try_consume(DSQ_C0_BG))
			return;

		drop_cpuperf_idle(cpu, cctx, st, bpf_ktime_get_ns());
		return;
	}

	/* Cluster 0 (cpu0..5) starvation-free fair slots (O(1) bitmask gated). */
	if ((seq & 15) == 0 && dsq_try_consume(DSQ_FALLBACK_BG))
		return;
	if ((seq & 15) == 8 && dsq_try_consume(DSQ_C0_BG))
		return;
	if ((seq & 7) == 3 && dsq_try_consume(DSQ_FALLBACK))
		return;
	if ((seq & 7) == 6 && dsq_try_consume(DSQ_C0_NORM))
		return;

	if (dsq_try_consume(DSQ_C0_CRIT))
		return;
	if (dsq_try_consume(DSQ_C0_NORM))
		return;
	if (dsq_try_consume(DSQ_FALLBACK))
		return;
	if (dsq_try_consume(DSQ_C0_BG))
		return;
	if (dsq_try_consume(DSQ_FALLBACK_BG))
		return;
	if (dsq_try_consume(DSQ_C1_CRIT))
		return;
	if (dsq_try_consume(DSQ_C1_NORM))
		return;

	drop_cpuperf_idle(cpu, cctx, st, bpf_ktime_get_ns());
}

void BPF_STRUCT_OPS(chaos_running, struct task_struct *p)
{
	const struct chaos_cfg *c = get_cfg();
	struct chaos_stats *st = get_stats();
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	u32 bit = 1U << (cpu & 7);
	u32 umin = p->uclamp[0].active ? p->uclamp[0].value
				       : (tctx ? tctx->uclamp_min : 0);
	u32 umax = p->uclamp[1].active ? p->uclamp[1].value
				       : (tctx && tctx->uclamp_max ? tctx->uclamp_max : 1024);

	if (umin > 1024)
		umin = 1024;
	if (umax == 0 || umax > 1024)
		umax = 1024;

	/* Linearizable idle->busy claim before driving DVFS. */
	mark_cpu_busy(cctx);
	if (unlikely(CHAOS_READ_ONCE(pending_drop_mask) & bit))
		__sync_fetch_and_and(&pending_drop_mask, ~bit);

	set_cpu_tier_mask(cpu, cctx, tctx ? tctx->tier : TIER_NORMAL);

	/* Decay per-CPU EWMA across idle gap and mark CPU busy. */
	{
		u64 idle_ts = CHAOS_READ_ONCE(cctx->last_idle_ts);

		if (!cctx->is_busy && idle_ts && now > idle_ts) {
			u64 idle_ns = now - idle_ts;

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
		CHAOS_WRITE_ONCE(cctx->last_idle_ts, 0);
		if (!cctx->win_start_ns)
			cctx->win_start_ns = now;
		cctx->last_busy_ts = now;
		cctx->is_busy = 1;
	}

	if (tctx) {
		u8 cur_cluster = is_c1_cpu(cpu) ? 1 : 0;

		if (cur_cluster == 1) {
			if (time_before(CHAOS_READ_ONCE(vtime_c1), tctx->vtime))
				CHAOS_WRITE_ONCE(vtime_c1, tctx->vtime);
		} else {
			if (time_before(CHAOS_READ_ONCE(vtime_c0), tctx->vtime))
				CHAOS_WRITE_ONCE(vtime_c0, tctx->vtime);
		}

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
				record_t0_latency(st, now - tctx->enq_ts);
			tctx->enq_ts = 0;
		}
		{
			bool frame_elig = (tctx->vendor_hot != 0) || (umin > 0) ||
					  (tctx->lat_sens != 0 && tctx->t0_direct != 0);

			update_cpuperf(cpu, c, cctx, st, now, tctx->util_ewma, umin, umax,
				       tctx->tier, frame_elig);
		}
	} else {
		update_cpuperf(cpu, c, cctx, st, now, 64, umin, umax, TIER_NORMAL, umin > 0);
	}
}

void BPF_STRUCT_OPS(chaos_stopping, struct task_struct *p, bool runnable)
{
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	u64 dur = 0;

	set_cpu_tier_mask(cpu, cctx, 0);
	cctx_account_busy(cctx, cpu, now, true, false);

	if (tctx && tctx->last_run_ts && now > tctx->last_run_ts) {
		dur = now - tctx->last_run_ts;
		if (dur > MAX_DUR_CLAMP_NS)
			dur = MAX_DUR_CLAMP_NS;

		tctx->run_avg_ns = tctx->run_avg_ns
			? (tctx->run_avg_ns * 3 + dur) >> 2
			: dur;

		if (!tctx->win_start_ns || now < tctx->win_start_ns) {
			tctx->win_start_ns = now - dur;
			tctx->win_busy_ns = dur;
		} else {
			tctx->win_busy_ns += dur;
			u64 elapsed = now - tctx->win_start_ns;

			if (elapsed >= UTIL_WINDOW_NS) {
				u32 cap_cur = cpu_cap_cur(cpu);
				u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
				u64 raw = (tctx->win_busy_ns << 10) / elapsed;
				u32 sample;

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
	struct chaos_stats *st = get_stats();
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	struct cpu_ctx *cctx = get_cctx_cpu(cpu);
	u32 umin = p->uclamp[0].active ? p->uclamp[0].value
				       : (tctx ? tctx->uclamp_min : 0);
	u32 umax = p->uclamp[1].active ? p->uclamp[1].value
				       : (tctx && tctx->uclamp_max ? tctx->uclamp_max : 1024);
	u32 cap_cur = cpu_cap_cur(cpu);
	u32 cluster_cap = is_c1_cpu(cpu) ? CHAOS_C1_CAP : CHAOS_C0_CAP;
	bool heavy_sat = (cctx->util_ewma >= 400) || (tctx && tctx->util_ewma >= 400);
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
	u64 c_elapsed = (cctx->win_start_ns && now > cctx->win_start_ns)
			? (now - cctx->win_start_ns) : 0;
	u64 c_busy_est = cctx->busy_ns;
	bool cpu_hot;
	bool sustained;

	if (cctx->is_busy && cctx->last_busy_ts && now > cctx->last_busy_ts) {
		u64 d = now - cctx->last_busy_ts;

		if (d > MAX_DUR_CLAMP_NS)
			d = MAX_DUR_CLAMP_NS;
		c_busy_est += d;
	}
	cpu_hot = c_elapsed >= 4000000ULL && (c_busy_est * 100ULL >= c_elapsed * 75ULL);
	sustained = run_ns >= 2500000ULL || cpu_hot;

	cctx_account_busy(cctx, cpu, now, false, sustained);

	if (cpu_hot && sat > cctx->util_ewma) {
		cctx->util_ewma = heavy_sat
			? ((cctx->util_ewma + sat * 3) >> 2)
			: ((cctx->util_ewma + sat) >> 1);
	}

	if (tctx) {
		if (tctx->tier == TIER_BACKGROUND &&
		    (CHAOS_READ_ONCE(dsq_hint_mask) &
		     (is_c1_cpu(cpu) ? (1U << DSQ_C1_CRIT) : (1U << DSQ_C0_CRIT))))
			p->scx.slice = 0;
		if (sustained && sat > tctx->util_ewma) {
			tctx->util_ewma = heavy_sat
				? ((tctx->util_ewma + sat * 3) >> 2)
				: ((tctx->util_ewma + sat) >> 1);
		}
		{
			bool frame_elig = (tctx->vendor_hot != 0) || (umin > 0) ||
					  (tctx->lat_sens != 0 && tctx->t0_direct != 0);

			update_cpuperf(cpu, c, cctx, st, now, tctx->util_ewma, umin, umax,
				       tctx->tier, frame_elig);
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
		tctx->vtime = CHAOS_READ_ONCE(vtime_c0);
}

bool BPF_STRUCT_OPS(chaos_yield, struct task_struct *from,
		    struct task_struct *to)
{
	struct task_ctx *tctx = get_tctx(from);
	struct chaos_stats *st = get_stats();

	if (tctx) {
		u64 vnow = tctx->last_cluster ? CHAOS_READ_ONCE(vtime_c1)
					      : CHAOS_READ_ONCE(vtime_c0);
		u64 max_vt = vnow + VTIME_MAX_LAG_NS;

		tctx->vtime += (SLICE_T1_NS >> 1);
		if (time_after(tctx->vtime, max_vt))
			tctx->vtime = max_vt;
	}
	stat_inc(st, STAT_YIELD);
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
	struct chaos_stats *st = get_stats();
	u32 moved;

	if (cpu >= 0 && cpu < CHAOS_NR_CPUS)
		__sync_fetch_and_or(&rt_busy_mask, 1U << cpu);

	stat_inc(st, STAT_RT_PREEMPT);
	moved = scx_bpf_reenqueue_local();
	if (moved)
		stat_add(st, STAT_RT_REENQ, moved);
}

void BPF_STRUCT_OPS(chaos_cpu_online, s32 cpu)
{
	if (cpu >= 0 && cpu < CHAOS_NR_CPUS) {
		u32 bit = 1U << cpu;

		__sync_fetch_and_or(&online_mask, bit);
		__sync_fetch_and_or(&cpu_flush_mask, bit);
		__sync_fetch_and_add(&hotplug_gen, 1U);
		arm_drop_timer(INIT_FLUSH_NS);
	}
}

void BPF_STRUCT_OPS(chaos_cpu_offline, s32 cpu)
{
	if (cpu >= 0 && cpu < CHAOS_NR_CPUS) {
		u32 bit = 1U << cpu;

		__sync_fetch_and_and(&online_mask, ~bit);
		__sync_fetch_and_and(&rt_busy_mask, ~bit);
		__sync_fetch_and_and(&cpu_t3_mask, ~bit);
		__sync_fetch_and_and(&pending_drop_mask, ~bit);
		__sync_fetch_and_add(&hotplug_gen, 1U);
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(chaos_init)
{
	const struct cpumask *om;
	u32 zero = 0;
	struct drop_timer_val *tv;
	s32 err;

	/* Snapshot actual online CPUs at attach time. */
	om = scx_bpf_get_online_cpumask();
	if (om) {
		u32 mask = trusted_mask8(om);

		scx_bpf_put_cpumask(om);
		if (mask)
			online_mask = mask;
	}

	/* Arm one-shot timer to sweep scx_enable()'s cpuperf=1024 without waking CPUs. */
	cpu_flush_mask = online_mask;
	tv = bpf_map_lookup_elem(&drop_timer_map, &zero);
	if (tv) {
		err = bpf_timer_init(&tv->timer, &drop_timer_map, CHAOS_CLOCK_MONOTONIC);
		if (err)
			return err;
		err = bpf_timer_set_callback(&tv->timer, drop_timer_cb);
		if (err)
			return err;
		CHAOS_WRITE_ONCE(drop_timer_armed, 1U);
		bpf_timer_start(&tv->timer, INIT_FLUSH_NS, 0);
	}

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
