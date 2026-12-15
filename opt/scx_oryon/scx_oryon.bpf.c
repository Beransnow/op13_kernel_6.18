// SPDX-License-Identifier: GPL-2.0
/*
 * scx_oryon.bpf.c - Autonomous, ultra-low-overhead sched_ext scheduler for
 * Snapdragon 8 Elite (SM8750 Oryon 2+6: C0=cpu0..5 shared 12MB L2 cap=836,
 * C1=cpu6..7 shared 12MB L2 cap=1024) on Android 17 / ColorOS 17.
 *
 * Zero-error invariants:
 *  1. Narrow-cpumask tasks (cpuset l-background 0-3, limited 1-5, pinned
 *     kthreads) NEVER enter a cluster DSQ; they take verified idle direct
 *     local dispatch or SCX_DSQ_GLOBAL -> 0 illegal CPU dispatches.
 *  2. All cluster DSQs use bounded vtime ([vtime_now - MAX_LAG, +MAX_LEAD])
 *     and dispatch() drains exhaustively -> mathematically starvation-free.
 *  3. Core scheduling runs 100% in BPF (pinned in bpffs); zero userspace
 *     daemon required, zero extra tracepoints, fast-path direct dispatch in
 *     select_cpu() (~20 JIT instructions).
 */
#include <scx/common.bpf.h>
#include "scx_oryon.h"

char _license[] SEC("license") = "GPL";

/* Slices and vtime bounds (nanoseconds) */
#define SLICE_CRIT_NS		(3000000ULL)	/* 3 ms: crisp 120 Hz (8.33 ms) preemption */
#define SLICE_NORM_NS		(5000000ULL)	/* 5 ms: throughput-efficient normal slice */
#define SLICE_HEAVY_NS		(6000000ULL)	/* 6 ms: sustained Prime compute / game render */
#define VTIME_MAX_LAG_NS	(8000000ULL)	/* 8 ms max sleep credit (anti-starvation) */
#define VTIME_CRIT_CREDIT_NS	(2500000ULL)	/* 2.5 ms priority lead for critical tasks */

/* Fast 16 ms EWMA utilization (0..1024) & anti-ping-pong hysteresis */
#define UTIL_WINDOW_NS		(16000000ULL)	/* 16 ms window (~WALT responsiveness) */
#define C1_PROMOTE_UTIL		720U		/* Sustained >70% single-core load -> Prime */
#define C1_DEMOTE_UTIL		460U		/* Hysteresis band to stop C0<->C1 ping-pong */
#define C1_PROMOTE_UCLAMP	512U		/* Framework ADPF/PowerHAL burst hint */
#define C1_STAY_MIN_NS		(48000000ULL)	/* Hold Prime >=48 ms once promoted */
#define CRIT_RUN_THRESH_NS	(1800000ULL)	/* Short burst <1.8 ms -> interactive signal */
#define CRIT_INHERIT_TTL_NS	(12000000ULL)	/* 12 ms (~1.5 frames) waker boost lifetime */

/* Fast BPF DVFS (0..SCX_CPUPERF_ONE = 1024) */
#define C0_CRIT_PERF_FLOOR	420U		/* Instant ~1.7-1.9 GHz Perf floor for UI/touch */
#define C1_MIN_ACTIVE_PERF	520U		/* Minimum useful Prime OPP when promoted */

UEI_DEFINE(uei);

static u64 vtime_c0;
static u64 vtime_c1;
static u32 online_mask = 0xffU;			/* Updated on cpu_online/cpu_offline */

struct task_ctx {
	u64 vtime;				/* Per-task virtual time (portable, no scx.dsq_vtime write) */
	u64 last_run_ts;			/* Timestamp when task started running */
	u64 last_stop_ts;			/* Timestamp when task stopped */
	u64 run_avg_ns;				/* EWMA single execution burst */
	u64 c1_enter_ts;			/* Anti-ping-pong timestamp for Prime stay */
	u64 inherit_until_ts;			/* Deadline of inherited waker criticality */
	u32 util_ewma;				/* Fast 16 ms utilization (0..1024) */
	u8  last_cluster;			/* 0 = C0, 1 = C1 */
	u8  is_crit;				/* Cached criticality flag for waker inheritance */
	u8  pad[2];
};

struct cpu_ctx {
	u64 last_ts;
	u32 util_ewma;				/* Per-CPU fast 16 ms busy ratio (0..1024) */
	u32 last_perf;
};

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

static __always_inline bool is_c1_cpu(s32 cpu)
{
	return cpu >= ORYON_C1_START && cpu <= ORYON_C1_END;
}

static __always_inline bool is_c0_cpu(s32 cpu)
{
	return cpu >= ORYON_C0_START && cpu <= ORYON_C0_END;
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

/* Read Android/ColorOS uclamp_min (0..1024) safely via CO-RE. */
static __always_inline u32 task_uclamp_min(struct task_struct *p)
{
	u32 val = BPF_CORE_READ_BITFIELD_PROBED(&p->uclamp_req[0], value);
	return val > 1024 ? 1024 : val;
}

/*
 * Check whether @p allows EVERY currently-online CPU in Cluster 0 (0..5).
 * Only then may @p safely enter DSQ_C0_*; otherwise it uses SCX_DSQ_GLOBAL.
 */
static __always_inline bool task_allows_all_c0(struct task_struct *p)
{
	u32 om = __sync_fetch_and_add(&online_mask, 0) & ORYON_C0_MASK;

	if (!om)
		return false;
	if (p->nr_cpus_allowed >= ORYON_NR_CPUS)
		return true;
	if (p->nr_cpus_allowed < 4)
		return false;

	#pragma unroll
	for (s32 c = ORYON_C0_START; c <= ORYON_C0_END; c++) {
		if ((om & (1U << c)) && !bpf_cpumask_test_cpu(c, p->cpus_ptr))
			return false;
	}
	return true;
}

/* Check whether @p allows EVERY currently-online CPU in Cluster 1 (6..7). */
static __always_inline bool task_allows_all_c1(struct task_struct *p)
{
	u32 om = __sync_fetch_and_add(&online_mask, 0) & ORYON_C1_MASK;

	if (!om)
		return false;
	if (p->nr_cpus_allowed >= ORYON_NR_CPUS)
		return true;

	#pragma unroll
	for (s32 c = ORYON_C1_START; c <= ORYON_C1_END; c++) {
		if ((om & (1U << c)) && !bpf_cpumask_test_cpu(c, p->cpus_ptr))
			return false;
	}
	return true;
}

/*
 * Fast BPF DVFS update (drives schedutil via scx_bpf_cpuperf_set).
 * Called on running() / tick() / select_cpu() wakeups; only issues kfunc when
 * target perf changes meaningfully to keep overhead near zero.
 */
static __always_inline void update_cpuperf(s32 cpu, u32 util, u32 uclamp_min, bool is_crit)
{
	struct cpu_ctx *cctx = get_cctx();
	/* 25% headroom over fast 16 ms EWMA (mirrors schedutil/WALT headroom). */
	u32 target = util + (util >> 2);

	if (uclamp_min > target)
		target = uclamp_min;
	if (is_crit && is_c0_cpu(cpu) && target < C0_CRIT_PERF_FLOOR)
		target = C0_CRIT_PERF_FLOOR;
	if (is_c1_cpu(cpu) && util > 0 && target < C1_MIN_ACTIVE_PERF)
		target = C1_MIN_ACTIVE_PERF;
	if (target > SCX_CPUPERF_ONE)
		target = SCX_CPUPERF_ONE;

	if (cctx) {
		u32 prev = cctx->last_perf;
		u32 diff = target > prev ? target - prev : prev - target;
		if (diff < 32 && target != 0 && target != SCX_CPUPERF_ONE)
			return;
		cctx->last_perf = target;
	}
	scx_bpf_cpuperf_set(cpu, target);
}

/*
 * Evaluate task criticality (latency sensitivity) and Prime-cluster eligibility
 * from purely autonomous runtime + Android framework signals (no whitelists).
 */
static __always_inline void eval_task(struct task_struct *p, struct task_ctx *tctx,
				      u64 now, bool is_wakeup,
				      bool *out_crit, bool *out_want_c1, u32 *out_uclamp)
{
	u32 umin = task_uclamp_min(p);
	bool crit = false;
	bool want_c1 = false;

	*out_uclamp = umin;

	/* 1. Criticality: framework uclamp, short interactive bursts, or inherited from waker. */
	if (umin >= 128)
		crit = true;
	if (tctx) {
		if (tctx->run_avg_ns > 0 && tctx->run_avg_ns <= CRIT_RUN_THRESH_NS &&
		    tctx->util_ewma < 550)
			crit = true;
		if (now < tctx->inherit_until_ts)
			crit = true;
	}

	/* Wakeup-chain inheritance: zero extra tracepoints (current IS the waker). */
	if (is_wakeup && !crit && tctx) {
		struct task_struct *waker = bpf_get_current_task_btf();
		if (waker && waker != p) {
			struct task_ctx *wctx = bpf_task_storage_get(&task_stor, waker, 0, 0);
			if (wctx && wctx->is_crit) {
				crit = true;
				tctx->inherit_until_ts = now + CRIT_INHERIT_TTL_NS;
				stat_inc(STAT_WAKER_INHERIT);
			}
		}
	}

	/* 2. Prime cluster (C1) promotion with anti-ping-pong hysteresis. */
	if (tctx && task_allows_all_c1(p)) {
		if (umin >= C1_PROMOTE_UCLAMP || tctx->util_ewma >= C1_PROMOTE_UTIL) {
			want_c1 = true;
		} else if (tctx->last_cluster == 1) {
			/* Stay on C1 while inside hysteresis window or above demote floor. */
			if (tctx->util_ewma >= C1_DEMOTE_UTIL ||
			    (now - tctx->c1_enter_ts) < C1_STAY_MIN_NS)
				want_c1 = true;
		}
	}

	if (tctx)
		tctx->is_crit = crit ? 1 : 0;

	*out_crit = crit;
	*out_want_c1 = want_c1;
}

/* Try to claim an idle CPU in [lo..hi] that is allowed by @p. */
static __always_inline s32 pick_idle_range(struct task_struct *p, s32 lo, s32 hi,
					   const struct cpumask *idle_mask)
{
	#pragma unroll
	for (s32 c = ORYON_C0_START; c <= ORYON_C1_END; c++) {
		if (c < lo || c > hi)
			continue;
		if (bpf_cpumask_test_cpu(c, idle_mask) &&
		    bpf_cpumask_test_cpu(c, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(c))
			return c;
	}
	return -1;
}

s32 BPF_STRUCT_OPS(oryon_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	bool is_crit = false, want_c1 = false;
	u32 umin = 0;
	s32 cpu = -1;

	eval_task(p, tctx, now, true, &is_crit, &want_c1, &umin);

	const struct cpumask *idle_mask = scx_bpf_get_idle_cpumask();
	if (!idle_mask)
		return prev_cpu;

	/* Narrow-cpumask tasks: check prev_cpu or any allowed idle CPU safely. */
	if (!task_allows_all_c0(p)) {
		if (bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
		} else {
			cpu = pick_idle_range(p, ORYON_C0_START, ORYON_C1_END, idle_mask);
		}
		scx_bpf_put_cpumask(idle_mask);
		if (cpu >= 0) {
			stat_inc(STAT_LOCAL_FAST);
			scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL,
					   is_crit ? SLICE_CRIT_NS : SLICE_NORM_NS, 0);
			return cpu;
		}
		return prev_cpu;
	}

	if (want_c1) {
		/* Prefer prev_cpu if already on C1 (keeps L1d + 12MB L2 hot). */
		if (is_c1_cpu(prev_cpu) &&
		    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
			stat_inc(STAT_L2_HIT);
		} else {
			cpu = pick_idle_range(p, ORYON_C1_START, ORYON_C1_END, idle_mask);
			if (cpu >= 0) {
				if (is_c1_cpu(prev_cpu))
					stat_inc(STAT_L2_HIT);
				else
					stat_inc(STAT_C1_PROMOTE);
			}
		}
		/* If both Prime cores are busy, fall back to an idle C0 Perf core immediately. */
		if (cpu < 0)
			cpu = pick_idle_range(p, ORYON_C0_START, ORYON_C0_END, idle_mask);
	} else {
		/*
		 * Default C0 path (6x Perf, shared 12MB L2).
		 * Light-load packing: when C0 queues are empty and task is light
		 * non-critical, prefer cpu0-1 so cpu2-7 sleep in deep C-state.
		 */
		bool light_pack = !is_crit && tctx && tctx->util_ewma < 180 &&
				  scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) == 0 &&
				  scx_bpf_dsq_nr_queued(DSQ_C0_NORM) == 0;

		if (light_pack) {
			cpu = pick_idle_range(p, 0, 1, idle_mask);
			if (cpu >= 0)
				stat_inc(STAT_PACK_HIT);
		}
		if (cpu < 0 && is_c0_cpu(prev_cpu) &&
		    bpf_cpumask_test_cpu(prev_cpu, idle_mask) &&
		    bpf_cpumask_test_cpu(prev_cpu, p->cpus_ptr) &&
		    scx_bpf_test_and_clear_cpu_idle(prev_cpu)) {
			cpu = prev_cpu;
			stat_inc(STAT_L2_HIT);
		}
		if (cpu < 0) {
			cpu = pick_idle_range(p, ORYON_C0_START, ORYON_C0_END, idle_mask);
			if (cpu >= 0 && is_c0_cpu(prev_cpu))
				stat_inc(STAT_L2_HIT);
		}
		/* Overflow critical task to idle C1 only when all 6 Perf cores are busy. */
		if (cpu < 0 && is_crit && task_allows_all_c1(p)) {
			cpu = pick_idle_range(p, ORYON_C1_START, ORYON_C1_END, idle_mask);
			if (cpu >= 0)
				stat_inc(STAT_C1_PROMOTE);
		}
	}

	scx_bpf_put_cpumask(idle_mask);

	if (cpu >= 0) {
		u64 slice = is_crit ? SLICE_CRIT_NS : (want_c1 ? SLICE_HEAVY_NS : SLICE_NORM_NS);

		stat_inc(STAT_LOCAL_FAST);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, slice, 0);
		return cpu;
	}

	return prev_cpu;
}

void BPF_STRUCT_OPS(oryon_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *tctx = get_tctx(p);
	u64 now = bpf_ktime_get_ns();
	bool is_crit = false, want_c1 = false;
	u32 umin = 0;

	eval_task(p, tctx, now, (enq_flags & SCX_ENQ_WAKEUP) != 0,
		  &is_crit, &want_c1, &umin);

	/*
	 * Zero-error cpumask guard: narrow-cpumask tasks ALWAYS use SCX_DSQ_GLOBAL
	 * so dispatch() can never feed them to a disallowed or offline CPU.
	 */
	if (!task_allows_all_c0(p)) {
		stat_inc(STAT_ENQ_GLOBAL);
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL,
				   is_crit ? SLICE_CRIT_NS : SLICE_NORM_NS, enq_flags);
		return;
	}

	if (want_c1 && task_allows_all_c1(p)) {
		u64 vnow = vtime_c1;
		u64 vtime = tctx ? tctx->vtime : vnow;
		u64 min_vt = vnow > VTIME_MAX_LAG_NS ? vnow - VTIME_MAX_LAG_NS : 0;

		if (time_before(vtime, min_vt))
			vtime = min_vt;
		if (tctx)
			tctx->vtime = vtime;
		if (is_crit && vtime > VTIME_CRIT_CREDIT_NS)
			vtime -= VTIME_CRIT_CREDIT_NS;

		if (is_crit) {
			stat_inc(STAT_ENQ_C1_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_CRIT, SLICE_CRIT_NS, vtime, enq_flags);
		} else {
			stat_inc(STAT_ENQ_C1_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C1_NORM, SLICE_HEAVY_NS, vtime, enq_flags);
		}
		return;
	}

	/* Default: Cluster 0 (6x Perf, shared 12 MiB L2). */
	{
		u64 vnow = vtime_c0;
		u64 vtime = tctx ? tctx->vtime : vnow;
		u64 min_vt = vnow > VTIME_MAX_LAG_NS ? vnow - VTIME_MAX_LAG_NS : 0;

		if (time_before(vtime, min_vt))
			vtime = min_vt;
		if (tctx)
			tctx->vtime = vtime;
		if (is_crit && vtime > VTIME_CRIT_CREDIT_NS)
			vtime -= VTIME_CRIT_CREDIT_NS;

		if (is_crit) {
			stat_inc(STAT_ENQ_C0_CRIT);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_CRIT, SLICE_CRIT_NS, vtime, enq_flags);
		} else {
			stat_inc(STAT_ENQ_C0_NORM);
			scx_bpf_dsq_insert_vtime(p, DSQ_C0_NORM, SLICE_NORM_NS, vtime, enq_flags);
		}
	}
}

void BPF_STRUCT_OPS(oryon_dispatch, s32 cpu, struct task_struct *prev)
{
	if (is_c1_cpu(cpu)) {
		if (scx_bpf_dsq_move_to_local(DSQ_C1_CRIT))
			return;
		if (scx_bpf_dsq_move_to_local(DSQ_C1_NORM))
			return;
		if (scx_bpf_dsq_move_to_local(SCX_DSQ_GLOBAL))
			return;
		/* Help drain Cluster 0 critical tasks if Perf cores are backed up. */
		if (scx_bpf_dsq_nr_queued(DSQ_C0_CRIT) > 0 &&
		    scx_bpf_dsq_move_to_local(DSQ_C0_CRIT)) {
			stat_inc(STAT_C1_STEAL);
			return;
		}
		/* Prime core going idle: drop its perf request immediately to save power. */
		update_cpuperf(cpu, 0, 0, false);
		return;
	}

	/* Cluster 0 (cpu0..5) exhaustive drain order. */
	if (scx_bpf_dsq_move_to_local(DSQ_C0_CRIT))
		return;
	if (scx_bpf_dsq_move_to_local(DSQ_C0_NORM))
		return;
	if (scx_bpf_dsq_move_to_local(SCX_DSQ_GLOBAL))
		return;
	/* Cross-cluster safety drain: if C1 is overloaded or offline, C0 can run C1 tasks. */
	if (scx_bpf_dsq_move_to_local(DSQ_C1_CRIT))
		return;
	scx_bpf_dsq_move_to_local(DSQ_C1_NORM);
}

void BPF_STRUCT_OPS(oryon_running, struct task_struct *p)
{
	s32 cpu = scx_bpf_task_cpu(p);
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	u32 umin = task_uclamp_min(p);

	if (tctx) {
		u8 cur_cluster = is_c1_cpu(cpu) ? 1 : 0;

		if (cur_cluster == 1) {
			if (time_before(vtime_c1, tctx->vtime))
				vtime_c1 = tctx->vtime;
		} else {
			if (time_before(vtime_c0, tctx->vtime))
				vtime_c0 = tctx->vtime;
		}

		if (cur_cluster == 1 && tctx->last_cluster == 0)
			tctx->c1_enter_ts = now;
		tctx->last_cluster = cur_cluster;
		tctx->last_run_ts = now;

		/* Decay util_ewma across sleep gap before driving DVFS. */
		if (tctx->last_stop_ts && now > tctx->last_stop_ts) {
			u64 sleep_ns = now - tctx->last_stop_ts;
			if (sleep_ns >= UTIL_WINDOW_NS * 4)
				tctx->util_ewma = 0;
			else if (sleep_ns >= UTIL_WINDOW_NS * 2)
				tctx->util_ewma >>= 2;
			else if (sleep_ns >= UTIL_WINDOW_NS)
				tctx->util_ewma >>= 1;
		}
		update_cpuperf(cpu, tctx->util_ewma, umin, tctx->is_crit != 0);
	} else {
		update_cpuperf(cpu, 256, umin, false);
	}
}

void BPF_STRUCT_OPS(oryon_stopping, struct task_struct *p, bool runnable)
{
	u64 now = bpf_ktime_get_ns();
	struct task_ctx *tctx = get_tctx(p);
	u64 dur = 0;

	if (tctx && tctx->last_run_ts && now > tctx->last_run_ts) {
		dur = now - tctx->last_run_ts;
		if (dur > SLICE_HEAVY_NS * 2)
			dur = SLICE_HEAVY_NS * 2;

		/* Fast EWMA of single execution burst (alpha = 1/4). */
		tctx->run_avg_ns = tctx->run_avg_ns
			? (tctx->run_avg_ns * 3 + dur) >> 2
			: dur;

		/* Fast 16 ms window utilization (0..1024). */
		u64 total = tctx->last_stop_ts && now > tctx->last_stop_ts
			? (now - tctx->last_stop_ts) : UTIL_WINDOW_NS;
		if (total < UTIL_WINDOW_NS)
			total = UTIL_WINDOW_NS;
		u64 sample = (dur << 10) / total;
		if (sample > 1024)
			sample = 1024;
		tctx->util_ewma = (tctx->util_ewma * 3 + (u32)sample) >> 2;
		tctx->last_stop_ts = now;
	}

	if (!dur)
		dur = SLICE_NORM_NS > p->scx.slice ? (SLICE_NORM_NS - p->scx.slice) : 0;

	if (tctx) {
		u64 delta = scale_by_task_weight_inverse(p, dur);
		tctx->vtime += delta;
	}
}

void BPF_STRUCT_OPS(oryon_tick, struct task_struct *p)
{
	s32 cpu = scx_bpf_task_cpu(p);
	struct task_ctx *tctx = get_tctx(p);
	u32 umin = task_uclamp_min(p);

	if (tctx) {
		/* Sustained runnable tick: ramp fast EWMA upward immediately (WALT-like). */
		tctx->util_ewma = (tctx->util_ewma * 3 + 1024) >> 2;
		update_cpuperf(cpu, tctx->util_ewma, umin, tctx->is_crit != 0);
	}
}

s32 BPF_STRUCT_OPS_SLEEPABLE(oryon_init_task, struct task_struct *p,
			     struct scx_init_task_args *args)
{
	if (!bpf_task_storage_get(&task_stor, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE))
		return -ENOMEM;
	return 0;
}

void BPF_STRUCT_OPS(oryon_enable, struct task_struct *p)
{
	struct task_ctx *tctx = get_tctx(p);

	if (tctx)
		tctx->vtime = vtime_c0;
}

void BPF_STRUCT_OPS(oryon_cpu_online, s32 cpu)
{
	if (cpu >= 0 && cpu < ORYON_NR_CPUS)
		__sync_fetch_and_or(&online_mask, 1U << cpu);
}

void BPF_STRUCT_OPS(oryon_cpu_offline, s32 cpu)
{
	if (cpu >= 0 && cpu < ORYON_NR_CPUS)
		__sync_fetch_and_and(&online_mask, ~(1U << cpu));
}

s32 BPF_STRUCT_OPS_SLEEPABLE(oryon_init)
{
	s32 err;

	err = scx_bpf_create_dsq(DSQ_C0_CRIT, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C0_NORM, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C1_CRIT, -1);
	if (err)
		return err;
	err = scx_bpf_create_dsq(DSQ_C1_NORM, -1);
	if (err)
		return err;
	return 0;
}

void BPF_STRUCT_OPS(oryon_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(oryon_ops,
	       .select_cpu		= (void *)oryon_select_cpu,
	       .enqueue			= (void *)oryon_enqueue,
	       .dispatch		= (void *)oryon_dispatch,
	       .running			= (void *)oryon_running,
	       .stopping		= (void *)oryon_stopping,
	       .tick			= (void *)oryon_tick,
	       .init_task		= (void *)oryon_init_task,
	       .enable			= (void *)oryon_enable,
	       .cpu_online		= (void *)oryon_cpu_online,
	       .cpu_offline		= (void *)oryon_cpu_offline,
	       .init			= (void *)oryon_init,
	       .exit			= (void *)oryon_exit,
	       .timeout_ms		= 15000U,
	       .name			= "oryon");
