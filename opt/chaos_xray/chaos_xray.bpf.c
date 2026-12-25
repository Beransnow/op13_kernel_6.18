// SPDX-License-Identifier: GPL-2.0
/* chaos-xray: zero-overhead ARM64 CO-RE eBPF stall & power blackbox.
 * All helpers stay __always_inline so .text == 00000000 (ARM64 PAC safe). */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include "xray.h"

char _license[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct xray_cfg);
} cfg_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct xray_global_stats);
} stats_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 256 * 1024);
} rb SEC(".maps");

struct waking_info {
	u64 ts_ns;
	u32 waker_pid;
	s32 prio;
	char waker_comm[XRAY_COMM_LEN];
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 8192);
	__type(key, u32);
	__type(value, struct waking_info);
} waking_map SEC(".maps");

struct cpu_run_info {
	u64 start_ns;
	u32 pid;
	u32 tgid;
	char comm[XRAY_COMM_LEN];
};

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(max_entries, 1);
	__type(key, u32);
	__type(value, struct cpu_run_info);
} cpu_run_map SEC(".maps");

struct binder_inflight {
	u64 ts_ns;
	u32 from_pid;
	u32 from_tgid;
	u32 to_proc;
	u32 code;
	char from_comm[XRAY_COMM_LEN];
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 4096);
	__type(key, u32);
	__type(value, struct binder_inflight);
} binder_map SEC(".maps");

struct gpu_wait_info {
	u64 ts_ns;
	u32 ctx_id;
	u32 tgid;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 2048);
	__type(key, u32);
	__type(value, struct gpu_wait_info);
} gpu_wait_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 2048);
	__type(key, u64);
	__type(value, u64);
} gpu_batch_map SEC(".maps");

struct io_inflight {
	u64 ts_ns;
	u32 pid;
	u32 tgid;
	u32 bytes;
	u32 rw_tag;
	char comm[XRAY_COMM_LEN];
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 4096);
	__type(key, u64);
	__type(value, struct io_inflight);
} io_map SEC(".maps");

struct reclaim_info {
	u64 ts_ns;
	u32 order;
	u32 tgid;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 1024);
	__type(key, u32);
	__type(value, struct reclaim_info);
} reclaim_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 512);
	__type(key, u32);
	__type(value, struct xray_proc_stat);
} proc_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 128);
	__type(key, struct xray_ws_key);
	__type(value, struct xray_ws_stat);
} ws_map SEC(".maps");

static __always_inline struct xray_cfg *get_cfg(void)
{
	u32 zero = 0;
	return bpf_map_lookup_elem(&cfg_map, &zero);
}

static __always_inline struct xray_global_stats *get_stats(void)
{
	u32 zero = 0;
	return bpf_map_lookup_elem(&stats_map, &zero);
}

static __always_inline void copy_comm(char dst[XRAY_COMM_LEN], const char src[XRAY_COMM_LEN])
{
	__builtin_memcpy(dst, src, XRAY_COMM_LEN);
	dst[XRAY_COMM_LEN - 1] = '\0';
}

static __always_inline struct xray_proc_stat *get_or_init_proc(u32 tgid, const char comm[XRAY_COMM_LEN])
{
	struct xray_proc_stat *ps = bpf_map_lookup_elem(&proc_map, &tgid);
	if (ps)
		return ps;
	struct xray_proc_stat init = {};
	copy_comm(init.comm, comm);
	bpf_map_update_elem(&proc_map, &tgid, &init, BPF_NOEXIST);
	return bpf_map_lookup_elem(&proc_map, &tgid);
}

struct tp_sched_waking {
	u64 pad0;
	char comm[16];
	s32 pid;
	s32 prio;
	s32 target_cpu;
};

SEC("tp/sched/sched_waking")
int tp_sched_waking_prog(struct tp_sched_waking *ctx)
{
	s32 vpid = ctx->pid;
	if (vpid <= 0)
		return 0;

	u32 key = (u32)vpid;
	u64 pid_tgid = bpf_get_current_pid_tgid();
	struct waking_info wi = {};
	wi.ts_ns = bpf_ktime_get_ns();
	wi.waker_pid = (u32)pid_tgid;
	wi.prio = ctx->prio;
	bpf_get_current_comm(wi.waker_comm, sizeof(wi.waker_comm));
	bpf_map_update_elem(&waking_map, &key, &wi, BPF_ANY);

	u32 wtgid = (u32)(pid_tgid >> 32);
	if (wtgid > 0) {
		struct xray_proc_stat *ps = get_or_init_proc(wtgid, wi.waker_comm);
		if (ps)
			__sync_fetch_and_add(&ps->wakeups, 1);
	}
	return 0;
}

SEC("raw_tp/sched_switch")
int BPF_PROG(tp_sched_switch_prog, bool preempt, struct task_struct *prev,
	     struct task_struct *next)
{
	u64 now = bpf_ktime_get_ns();
	u32 zero = 0;
	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->switches, 1);

	struct cpu_run_info *cr = bpf_map_lookup_elem(&cpu_run_map, &zero);
	if (cr && cr->tgid > 0 && cr->start_ns > 0 && now > cr->start_ns) {
		u64 delta = now - cr->start_ns;
		if (delta < 2000000000ULL) {
			struct xray_proc_stat *ps = get_or_init_proc(cr->tgid, cr->comm);
			if (ps)
				__sync_fetch_and_add(&ps->cpu_ns, delta);
		}
	}

	s32 npid = BPF_CORE_READ(next, pid);
	s32 ntgid = BPF_CORE_READ(next, tgid);
	s32 nprio = BPF_CORE_READ(next, prio);
	s32 ppid = BPF_CORE_READ(prev, pid);
	char ncomm[16] = {};
	char pcomm[16] = {};

	BPF_CORE_READ_STR_INTO(&ncomm, next, comm);
	BPF_CORE_READ_STR_INTO(&pcomm, prev, comm);

	if (npid > 0) {
		u32 nkey = (u32)npid;
		u32 tgid_key = ntgid > 0 ? (u32)ntgid : nkey;
		struct waking_info *wi = bpf_map_lookup_elem(&waking_map, &nkey);
		if (wi && wi->ts_ns > 0 && now > wi->ts_ns) {
			u32 delay_us = (u32)((now - wi->ts_ns) / 1000ULL);
			struct xray_cfg *c = get_cfg();
			u32 thresh = (c && c->sched_thresh_us) ? c->sched_thresh_us : 4000U;
			u32 filter = c ? c->filter_tgid : 0;

			if (delay_us >= thresh && nprio <= 125) {
				struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
				if (ev) {
					__builtin_memset(ev, 0, sizeof(*ev));
					ev->ts_ns = now;
					ev->kind = XRAY_EV_SCHED_STALL;
					ev->delay_us = delay_us;
					ev->pid = nkey;
					ev->tgid = tgid_key;
					ev->peer_pid = wi->waker_pid;
					ev->hog_pid = ppid > 0 ? (u32)ppid : 0;
					ev->cpu = bpf_get_smp_processor_id();
					ev->aux0 = (u32)nprio;
					copy_comm(ev->comm, ncomm);
					copy_comm(ev->peer_comm, wi->waker_comm);
					copy_comm(ev->hog_comm, pcomm);
					if (filter == 0 || filter == tgid_key) {
						bpf_ringbuf_submit(ev, 0);
						if (st)
							__sync_fetch_and_add(&st->ev_sched, 1);
					} else {
						bpf_ringbuf_discard(ev, 0);
					}
				} else if (st) {
					__sync_fetch_and_add(&st->rb_drops, 1);
				}
				struct xray_proc_stat *nps = get_or_init_proc(tgid_key, ncomm);
				if (nps)
					__sync_fetch_and_add(&nps->sched_stalls, 1);
			}
			bpf_map_delete_elem(&waking_map, &nkey);
		}
	}

	if (cr) {
		cr->start_ns = now;
		if (npid > 0) {
			cr->pid = (u32)npid;
			cr->tgid = ntgid > 0 ? (u32)ntgid : (u32)npid;
			copy_comm(cr->comm, ncomm);
		} else {
			cr->pid = 0;
			cr->tgid = 0;
		}
	}
	return 0;
}

struct tp_binder_tx {
	u64 pad0;
	s32 debug_id;
	s32 target_node;
	s32 to_proc;
	s32 to_thread;
	s32 reply;
	u32 code;
	u32 flags;
};

struct tp_binder_recv {
	u64 pad0;
	s32 debug_id;
};

SEC("tp/binder/binder_transaction")
int tp_binder_tx_prog(struct tp_binder_tx *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->binder_tx, 1);
	if (ctx->reply || (ctx->flags & 1U))
		return 0;

	u32 did = (u32)ctx->debug_id;
	u64 pid_tgid = bpf_get_current_pid_tgid();
	struct binder_inflight bi = {};
	bi.ts_ns = bpf_ktime_get_ns();
	bi.from_pid = (u32)pid_tgid;
	bi.from_tgid = (u32)(pid_tgid >> 32);
	bi.to_proc = ctx->to_proc > 0 ? (u32)ctx->to_proc : 0;
	bi.code = ctx->code;
	bpf_get_current_comm(bi.from_comm, sizeof(bi.from_comm));
	bpf_map_update_elem(&binder_map, &did, &bi, BPF_ANY);
	return 0;
}

SEC("tp/binder/binder_transaction_received")
int tp_binder_recv_prog(struct tp_binder_recv *ctx)
{
	u32 did = (u32)ctx->debug_id;
	struct binder_inflight *bi = bpf_map_lookup_elem(&binder_map, &did);
	if (!bi)
		return 0;

	u64 now = bpf_ktime_get_ns();
	if (now > bi->ts_ns) {
		u32 delay_us = (u32)((now - bi->ts_ns) / 1000ULL);
		struct xray_cfg *c = get_cfg();
		u32 thresh = (c && c->binder_thresh_us) ? c->binder_thresh_us : 8000U;
		u32 filter = c ? c->filter_tgid : 0;
		struct xray_global_stats *st = get_stats();

		if (delay_us >= thresh) {
			u64 cur = bpf_get_current_pid_tgid();
			u32 to_tid = (u32)cur;
			u32 to_tgid = (u32)(cur >> 32);
			if (filter == 0 || filter == bi->from_tgid || filter == to_tgid) {
				struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
				if (ev) {
					__builtin_memset(ev, 0, sizeof(*ev));
					ev->ts_ns = now;
					ev->kind = XRAY_EV_BINDER_STALL;
					ev->delay_us = delay_us;
					ev->pid = bi->from_pid;
					ev->tgid = bi->from_tgid;
					ev->peer_pid = to_tgid ? to_tgid : bi->to_proc;
					ev->hog_pid = to_tid;
					ev->cpu = bpf_get_smp_processor_id();
					ev->aux0 = bi->code;
					copy_comm(ev->comm, bi->from_comm);
					bpf_get_current_comm(ev->peer_comm, sizeof(ev->peer_comm));
					bpf_ringbuf_submit(ev, 0);
					if (st)
						__sync_fetch_and_add(&st->ev_binder, 1);
				} else if (st) {
					__sync_fetch_and_add(&st->rb_drops, 1);
				}
			}
			struct xray_proc_stat *ps = get_or_init_proc(bi->from_tgid, bi->from_comm);
			if (ps)
				__sync_fetch_and_add(&ps->binder_stalls, 1);
		}
	}
	bpf_map_delete_elem(&binder_map, &did);
	return 0;
}

struct tp_kgsl_gpubusy {
	u64 pad0;
	u32 pad1;
	u32 busy;
	u32 elapsed;
};

struct tp_kgsl_pwrlevel {
	u64 pad0;
	u32 pad1;
	u32 pwrlevel;
	u32 freq;
};

struct tp_kgsl_thermal {
	u64 pad0;
	s32 max_freq;
};

struct tp_kgsl_wait_entry {
	u64 pad0;
	u32 pad1;
	u32 context_id;
	u32 curr_ts;
	u32 wait_ts;
};

struct tp_kgsl_wait_exit {
	u64 pad0;
	u32 pad1;
	u32 curr_ts;
	s32 result;
};

struct tp_adreno_queued {
	u64 pad0;
	u32 id;
	u32 timestamp;
	u32 queued;
	u32 flags;
	u32 prio;
};

struct tp_adreno_retired {
	u64 pad0;
	u32 id;
	u32 timestamp;
	s32 inflight;
	u32 recovery;
	u32 flags;
	u64 start;
	u64 retire;
};

SEC("tp/kgsl/kgsl_gpubusy")
int tp_kgsl_gpubusy_prog(struct tp_kgsl_gpubusy *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st && ctx->elapsed > 0) {
		u32 pct = (u32)(((u64)ctx->busy * 100ULL) / (u64)ctx->elapsed);
		st->gpu_busy_pct = pct > 100U ? 100U : pct;
	}
	return 0;
}

SEC("tp/kgsl/kgsl_pwrlevel")
int tp_kgsl_pwrlevel_prog(struct tp_kgsl_pwrlevel *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st) {
		u32 f = ctx->freq;
		st->gpu_freq_mhz = f > 100000U ? (f / 1000000U) : f;
	}
	return 0;
}

SEC("tp/kgsl/kgsl_thermal_constraint")
int tp_kgsl_thermal_prog(struct tp_kgsl_thermal *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st) {
		s32 mf = ctx->max_freq;
		st->gpu_therm_mhz = mf > 100000 ? (u32)(mf / 1000000) : (mf > 0 ? (u32)mf : 0);
	}
	return 0;
}

SEC("tp/kgsl/kgsl_waittimestamp_entry")
int tp_kgsl_wait_entry_prog(struct tp_kgsl_wait_entry *ctx)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	u32 pid = (u32)pid_tgid;
	struct gpu_wait_info gw = {
		.ts_ns = bpf_ktime_get_ns(),
		.ctx_id = ctx->context_id,
		.tgid = (u32)(pid_tgid >> 32),
	};
	bpf_map_update_elem(&gpu_wait_map, &pid, &gw, BPF_ANY);
	return 0;
}

SEC("tp/kgsl/kgsl_waittimestamp_exit")
int tp_kgsl_wait_exit_prog(struct tp_kgsl_wait_exit *ctx)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	u32 pid = (u32)pid_tgid;
	struct gpu_wait_info *gw = bpf_map_lookup_elem(&gpu_wait_map, &pid);
	if (!gw)
		return 0;

	u64 now = bpf_ktime_get_ns();
	if (now > gw->ts_ns) {
		u32 delay_us = (u32)((now - gw->ts_ns) / 1000ULL);
		struct xray_cfg *c = get_cfg();
		u32 thresh = (c && c->gpu_thresh_us) ? c->gpu_thresh_us : 8000U;
		u32 filter = c ? c->filter_tgid : 0;
		struct xray_global_stats *st = get_stats();

		if (delay_us >= thresh && (filter == 0 || filter == gw->tgid)) {
			struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
			if (ev) {
				__builtin_memset(ev, 0, sizeof(*ev));
				ev->ts_ns = now;
				ev->kind = XRAY_EV_GPU_WAIT;
				ev->delay_us = delay_us;
				ev->pid = pid;
				ev->tgid = gw->tgid;
				ev->cpu = bpf_get_smp_processor_id();
				ev->aux0 = gw->ctx_id;
				ev->aux1 = st ? st->gpu_freq_mhz : 0;
				ev->aux2 = st ? st->gpu_busy_pct : 0;
				bpf_get_current_comm(ev->comm, sizeof(ev->comm));
				bpf_ringbuf_submit(ev, 0);
				if (st)
					__sync_fetch_and_add(&st->ev_gpu_wait, 1);
			} else if (st) {
				__sync_fetch_and_add(&st->rb_drops, 1);
			}
			char comm[XRAY_COMM_LEN] = {};
			bpf_get_current_comm(comm, sizeof(comm));
			struct xray_proc_stat *ps = get_or_init_proc(gw->tgid, comm);
			if (ps)
				__sync_fetch_and_add(&ps->gpu_stalls, 1);
		}
	}
	bpf_map_delete_elem(&gpu_wait_map, &pid);
	return 0;
}

SEC("tp/kgsl/adreno_cmdbatch_queued")
int tp_adreno_queued_prog(struct tp_adreno_queued *ctx)
{
	u64 key = ((u64)ctx->id << 32) | (u64)ctx->timestamp;
	u64 now = bpf_ktime_get_ns();
	bpf_map_update_elem(&gpu_batch_map, &key, &now, BPF_ANY);
	return 0;
}

SEC("tp/kgsl/adreno_cmdbatch_retired")
int tp_adreno_retired_prog(struct tp_adreno_retired *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->gpu_batches, 1);

	u64 key = ((u64)ctx->id << 32) | (u64)ctx->timestamp;
	u64 *qts = bpf_map_lookup_elem(&gpu_batch_map, &key);
	if (!qts)
		return 0;

	u64 now = bpf_ktime_get_ns();
	if (now > *qts) {
		u32 delay_us = (u32)((now - *qts) / 1000ULL);
		struct xray_cfg *c = get_cfg();
		u32 thresh = (c && c->gpu_thresh_us) ? c->gpu_thresh_us : 8000U;
		if (delay_us >= thresh) {
			struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
			if (ev) {
				__builtin_memset(ev, 0, sizeof(*ev));
				ev->ts_ns = now;
				ev->kind = XRAY_EV_GPU_BATCH;
				ev->delay_us = delay_us;
				ev->cpu = bpf_get_smp_processor_id();
				ev->aux0 = ctx->id;
				ev->aux1 = st ? st->gpu_freq_mhz : 0;
				ev->aux2 = ctx->inflight > 0 ? (u32)ctx->inflight : 0;
				__builtin_memcpy(ev->comm, "adreno_batch", 13);
				bpf_ringbuf_submit(ev, 0);
				if (st)
					__sync_fetch_and_add(&st->ev_gpu_batch, 1);
			} else if (st) {
				__sync_fetch_and_add(&st->rb_drops, 1);
			}
		}
	}
	bpf_map_delete_elem(&gpu_batch_map, &key);
	return 0;
}

struct tp_block_rq_issue {
	u64 pad0;
	u32 dev;
	u32 pad1;
	u64 sector;
	u32 nr_sector;
	u32 bytes;
	u16 ioprio;
	char rwbs[10];
};

struct tp_block_rq_complete {
	u64 pad0;
	u32 dev;
	u32 pad1;
	u64 sector;
	u32 nr_sector;
	s32 error;
	u16 ioprio;
	char rwbs[10];
};

SEC("tp/block/block_rq_issue")
int tp_block_issue_prog(struct tp_block_rq_issue *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->block_reqs, 1);

	u64 key = ((u64)ctx->dev << 40) ^ ctx->sector;
	u64 pid_tgid = bpf_get_current_pid_tgid();
	struct io_inflight io = {};
	io.ts_ns = bpf_ktime_get_ns();
	io.pid = (u32)pid_tgid;
	io.tgid = (u32)(pid_tgid >> 32);
	io.bytes = ctx->bytes;
	io.rw_tag = (u32)(u8)ctx->rwbs[0] | ((u32)(u8)ctx->rwbs[1] << 8);
	bpf_get_current_comm(io.comm, sizeof(io.comm));
	bpf_map_update_elem(&io_map, &key, &io, BPF_ANY);
	return 0;
}

SEC("tp/block/block_rq_complete")
int tp_block_complete_prog(struct tp_block_rq_complete *ctx)
{
	u64 key = ((u64)ctx->dev << 40) ^ ctx->sector;
	struct io_inflight *io = bpf_map_lookup_elem(&io_map, &key);
	if (!io)
		return 0;

	u64 now = bpf_ktime_get_ns();
	if (now > io->ts_ns) {
		u32 delay_us = (u32)((now - io->ts_ns) / 1000ULL);
		struct xray_cfg *c = get_cfg();
		u32 thresh = (c && c->io_thresh_us) ? c->io_thresh_us : 10000U;
		u32 filter = c ? c->filter_tgid : 0;
		struct xray_global_stats *st = get_stats();

		if (delay_us >= thresh && (filter == 0 || filter == io->tgid)) {
			struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
			if (ev) {
				__builtin_memset(ev, 0, sizeof(*ev));
				ev->ts_ns = now;
				ev->kind = XRAY_EV_IO_STALL;
				ev->delay_us = delay_us;
				ev->pid = io->pid;
				ev->tgid = io->tgid;
				ev->cpu = bpf_get_smp_processor_id();
				ev->aux0 = io->bytes;
				ev->aux1 = io->rw_tag;
				copy_comm(ev->comm, io->comm);
				bpf_ringbuf_submit(ev, 0);
				if (st)
					__sync_fetch_and_add(&st->ev_io, 1);
			} else if (st) {
				__sync_fetch_and_add(&st->rb_drops, 1);
			}
			struct xray_proc_stat *ps = get_or_init_proc(io->tgid, io->comm);
			if (ps)
				__sync_fetch_and_add(&ps->io_stalls, 1);
		}
	}
	bpf_map_delete_elem(&io_map, &key);
	return 0;
}

struct tp_reclaim_begin {
	u64 pad0;
	s32 order;
	u32 pad1;
	u64 gfp_flags;
};

struct tp_reclaim_end {
	u64 pad0;
	u64 nr_reclaimed;
};

SEC("tp/vmscan/mm_vmscan_direct_reclaim_begin")
int tp_reclaim_begin_prog(struct tp_reclaim_begin *ctx)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	u32 pid = (u32)pid_tgid;
	struct reclaim_info ri = {
		.ts_ns = bpf_ktime_get_ns(),
		.order = ctx->order > 0 ? (u32)ctx->order : 0,
		.tgid = (u32)(pid_tgid >> 32),
	};
	bpf_map_update_elem(&reclaim_map, &pid, &ri, BPF_ANY);
	return 0;
}

SEC("tp/vmscan/mm_vmscan_direct_reclaim_end")
int tp_reclaim_end_prog(struct tp_reclaim_end *ctx)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	u32 pid = (u32)pid_tgid;
	struct reclaim_info *ri = bpf_map_lookup_elem(&reclaim_map, &pid);
	if (!ri)
		return 0;

	u64 now = bpf_ktime_get_ns();
	if (now > ri->ts_ns) {
		u32 delay_us = (u32)((now - ri->ts_ns) / 1000ULL);
		struct xray_cfg *c = get_cfg();
		u32 thresh = (c && c->reclaim_thresh_us) ? c->reclaim_thresh_us : 2000U;
		u32 filter = c ? c->filter_tgid : 0;
		struct xray_global_stats *st = get_stats();

		if (delay_us >= thresh && (filter == 0 || filter == ri->tgid)) {
			struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
			if (ev) {
				__builtin_memset(ev, 0, sizeof(*ev));
				ev->ts_ns = now;
				ev->kind = XRAY_EV_RECLAIM_STALL;
				ev->delay_us = delay_us;
				ev->pid = pid;
				ev->tgid = ri->tgid;
				ev->cpu = bpf_get_smp_processor_id();
				ev->aux0 = ri->order;
				ev->aux1 = (u32)ctx->nr_reclaimed;
				bpf_get_current_comm(ev->comm, sizeof(ev->comm));
				bpf_ringbuf_submit(ev, 0);
				if (st)
					__sync_fetch_and_add(&st->ev_reclaim, 1);
			} else if (st) {
				__sync_fetch_and_add(&st->rb_drops, 1);
			}
			char comm[XRAY_COMM_LEN] = {};
			bpf_get_current_comm(comm, sizeof(comm));
			struct xray_proc_stat *ps = get_or_init_proc(ri->tgid, comm);
			if (ps)
				__sync_fetch_and_add(&ps->reclaim_stalls, 1);
		}
	}
	bpf_map_delete_elem(&reclaim_map, &pid);
	return 0;
}

struct tp_ws_activate {
	u64 pad0;
	u32 name_loc;
	u32 pad1;
	u64 state;
};

SEC("tp/power/wakeup_source_activate")
int tp_ws_activate_prog(struct tp_ws_activate *ctx)
{
	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->ws_events, 1);

	u32 off = ctx->name_loc & 0xffffU;
	if (off < 16U || off > 256U)
		return 0;

	struct xray_ws_key key = {};
	bpf_probe_read_kernel_str(key.name, sizeof(key.name), (const char *)ctx + off);
	if (key.name[0] == '\0')
		return 0;

	u64 now = bpf_ktime_get_ns();
	struct xray_ws_stat *ws = bpf_map_lookup_elem(&ws_map, &key);
	if (ws) {
		__sync_fetch_and_add(&ws->count, 1);
		ws->last_ts = now;
	} else {
		struct xray_ws_stat init = { .count = 1, .last_ts = now };
		bpf_map_update_elem(&ws_map, &key, &init, BPF_NOEXIST);
	}
	return 0;
}

struct frame_key {
	u32 tgid;
	u32 pad;
	u64 surface;
};

struct frame_state {
	u64 last_ts;
	u32 ewma_us;
	u32 streak;
};

struct {
	__uint(type, BPF_MAP_TYPE_LRU_HASH);
	__uint(max_entries, 512);
	__type(key, struct frame_key);
	__type(value, struct frame_state);
} frame_map SEC(".maps");

SEC("uprobe")
int uprobe_queue_buffer_prog(struct pt_regs *ctx)
{
	u64 now = bpf_ktime_get_ns();
	u64 pid_tgid = bpf_get_current_pid_tgid();
	u32 pid = (u32)pid_tgid;
	u32 tgid = (u32)(pid_tgid >> 32);
	u64 surf = (u64)PT_REGS_PARM1(ctx);

	struct xray_global_stats *st = get_stats();
	if (st)
		__sync_fetch_and_add(&st->frames_total, 1);

	char comm[XRAY_COMM_LEN] = {};
	bpf_get_current_comm(comm, sizeof(comm));
	struct xray_proc_stat *ps = get_or_init_proc(tgid, comm);
	if (ps)
		__sync_fetch_and_add(&ps->frames, 1);

	struct frame_key fk = { .tgid = tgid, .pad = 0, .surface = surf };
	struct frame_state *fs = bpf_map_lookup_elem(&frame_map, &fk);
	if (!fs) {
		struct frame_state init = { .last_ts = now, .ewma_us = 0, .streak = 1 };
		bpf_map_update_elem(&frame_map, &fk, &init, BPF_ANY);
		return 0;
	}

	u64 prev = fs->last_ts;
	fs->last_ts = now;
	if (now <= prev)
		return 0;

	u64 delta_ns = now - prev;
	if (delta_ns > 250000000ULL) {
		/* Idle pause > 250ms: reset streak so first resume frame never false-triggers. */
		fs->streak = 1;
		return 0;
	}
	u32 delta_us = (u32)(delta_ns / 1000ULL);
	if (delta_us < 1500U)
		return 0;

	if (st) {
		st->last_frame_us = delta_us;
		if (delta_us > st->max_frame_us)
			st->max_frame_us = delta_us;
	}

	u32 base_us = fs->ewma_us;
	if (fs->streak < 255U)
		fs->streak++;

	/* Update baseline cadence with clamped sample so a single jank does not skew EWMA. */
	u32 sample_us = delta_us > 35000U ? 35000U : delta_us;
	if (base_us == 0)
		fs->ewma_us = sample_us;
	else
		fs->ewma_us = (base_us * 7U + sample_us) >> 3;

	if (fs->streak < 3U)
		return 0;

	struct xray_cfg *c = get_cfg();
	u32 thresh = (c && c->frame_thresh_us) ? c->frame_thresh_us : 12000U;
	u32 filter = c ? c->filter_tgid : 0;

	/* Adaptive LTPO & video cadence guard:
	 * - 120Hz (base <= 11ms): honor thresh (default 12ms)
	 * - 60Hz  (11..20ms): require >= base + 5ms (~21.6ms)
	 * - 24/30fps video (>20ms): require >= 1.5x base to ignore 3:2 pulldown (33/41ms) */
	u32 dyn_thresh = thresh;
	if (base_us > 20000U) {
		u32 vid = base_us + (base_us >> 1);
		if (vid > dyn_thresh)
			dyn_thresh = vid;
	} else if (base_us > 11000U && (base_us + 5000U) > dyn_thresh) {
		dyn_thresh = base_us + 5000U;
	}

	if (delta_us >= dyn_thresh && (filter == 0 || filter == tgid)) {
		struct xray_event *ev = bpf_ringbuf_reserve(&rb, sizeof(*ev), 0);
		if (ev) {
			__builtin_memset(ev, 0, sizeof(*ev));
			ev->ts_ns = now;
			ev->kind = XRAY_EV_FRAME_JANK;
			ev->delay_us = delta_us;
			ev->pid = pid;
			ev->tgid = tgid;
			ev->cpu = bpf_get_smp_processor_id();
			ev->aux0 = base_us;
			ev->aux1 = st ? st->gpu_freq_mhz : 0;
			ev->aux2 = st ? st->gpu_busy_pct : 0;
			copy_comm(ev->comm, comm);
			bpf_ringbuf_submit(ev, 0);
			if (st)
				__sync_fetch_and_add(&st->ev_frame_jank, 1);
		} else if (st) {
			__sync_fetch_and_add(&st->rb_drops, 1);
		}
		if (ps)
			__sync_fetch_and_add(&ps->frame_janks, 1);
	}
	return 0;
}
