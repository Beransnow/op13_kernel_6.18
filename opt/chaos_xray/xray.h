#ifndef __CHAOS_XRAY_H
#define __CHAOS_XRAY_H

#ifndef __BPF__
#include <linux/types.h>
#endif

#define XRAY_COMM_LEN 16
#define XRAY_WS_LEN   32

enum xray_event_kind {
	XRAY_EV_SCHED_STALL   = 1,
	XRAY_EV_BINDER_STALL  = 2,
	XRAY_EV_GPU_WAIT      = 3,
	XRAY_EV_GPU_BATCH     = 4,
	XRAY_EV_IO_STALL      = 5,
	XRAY_EV_RECLAIM_STALL = 6,
	XRAY_EV_FRAME_JANK    = 7,
};

struct xray_cfg {
	__u32 sched_thresh_us;
	__u32 binder_thresh_us;
	__u32 gpu_thresh_us;
	__u32 io_thresh_us;
	__u32 reclaim_thresh_us;
	__u32 frame_thresh_us;
	__u32 filter_tgid;
	__u32 pad;
};

struct xray_event {
	__u64 ts_ns;
	__u32 kind;
	__u32 delay_us;
	__u32 pid;
	__u32 tgid;
	__u32 peer_pid;
	__u32 hog_pid;
	__u32 cpu;
	__u32 aux0;
	__u32 aux1;
	__u32 aux2;
	char comm[XRAY_COMM_LEN];
	char peer_comm[XRAY_COMM_LEN];
	char hog_comm[XRAY_COMM_LEN];
	__u8 pad[32];
};

struct xray_proc_stat {
	__u64 cpu_ns;
	__u64 wakeups;
	__u32 sched_stalls;
	__u32 binder_stalls;
	__u32 gpu_stalls;
	__u32 io_stalls;
	__u32 reclaim_stalls;
	__u32 frames;
	__u32 frame_janks;
	__u32 pad;
	char comm[XRAY_COMM_LEN];
};

struct xray_ws_key {
	char name[XRAY_WS_LEN];
};

struct xray_ws_stat {
	__u64 count;
	__u64 last_ts;
};

struct xray_global_stats {
	__u64 ev_sched;
	__u64 ev_binder;
	__u64 ev_gpu_wait;
	__u64 ev_gpu_batch;
	__u64 ev_io;
	__u64 ev_reclaim;
	__u64 ev_frame_jank;
	__u64 rb_drops;
	__u64 switches;
	__u64 binder_tx;
	__u64 gpu_batches;
	__u64 block_reqs;
	__u64 ws_events;
	__u64 frames_total;
	__u32 gpu_freq_mhz;
	__u32 gpu_busy_pct;
	__u32 gpu_therm_mhz;
	__u32 last_frame_us;
	__u32 max_frame_us;
	__u32 pad;
};

#endif
