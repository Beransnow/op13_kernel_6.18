// SPDX-License-Identifier: GPL-2.0
/*
 * chaos.c - Zero-overhead bpffs-pinned loader, conflict-surface isolator,
 * native C drift-guard daemon, and live hot-tuner for chaos (v3.0) on
 * OnePlus 13 (SM8750 / ColorOS 17 / Linux 6.18).
 *
 * Subcommands:
 *   chaos start [balanced|performance|powersave]
 *       Isolate conflicting ColorOS/WALT knobs (saving originals), switch
 *       policy0/6 to built-in chaos governor (fallback schedutil), attach &
 *       pin /sys/fs/bpf/chaos/{link,stats,cfg}. Leaves lb_enable untouched at 1.
 *   chaos guard [--daemon] [balanced|performance|powersave]
 *       Attach chaos and run a tiny, adaptive C drift-guard that silently
 *       re-enforces any conflict knob overwritten by oiface/horae/urcc/perf2
 *       or CPU hotplug. Restores all saved originals cleanly on SIGTERM/SIGINT
 *       or if sched_ext unexpectedly transitions to disabled.
 *   chaos stop
 *       Stop guard daemon (if running), unpin/detach chaos, poll state=disabled
 *       (20ms x 250) + 50ms settle, and restore all saved original knobs.
 *   chaos status | stats
 *   chaos config
 *   chaos profile <balanced|performance|powersave>
 *   chaos tune <key=val> [key2=val2 ...]
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/perf_event.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "chaos.h"
#include "chaos.skel.h"

#define CHAOS_STATE_DIR		"/data/adb/chaos"
#define CHAOS_ORIG_DIR		"/data/adb/chaos/orig"
#define CHAOS_GUARD_PID		"/data/adb/chaos/guard.pid"
#define CHAOS_GUARD_STATUS	"/data/adb/chaos/guard.status"
#define CHAOS_WALT_BUG_PATH	"/proc/sys/walt/panic_on_walt_bug"
#define CHAOS_GOV_AVAIL_PATH	"/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors"
#define CHAOS_GOV_P0_PATH	"/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"
#define CHAOS_GOV_P6_PATH	"/sys/devices/system/cpu/cpufreq/policy6/scaling_governor"

static volatile sig_atomic_t g_stop_req;

static void handle_sig(int sig)
{
	(void)sig;
	g_stop_req = 1;
}

struct conflict_knob {
	const char *tag;
	const char *path;
	const char *target;		/* NULL = dynamic target governor */
	const char *fallback_orig;	/* Used only if no saved original exists */
	bool        drain_after;	/* Brief settle after disabling Oplus UX hooks */
	bool        is_gov;
};

/*
 * Declarative conflict surface (lb_enable, audio/enable, scmi thermal limits,
 * and ufs_qcom cpufreq work are intentionally excluded).
 */
static const struct conflict_knob conflict_knobs[] = {
	{
		"sched_assist",
		"/proc/oplus_scheduler/sched_assist/sched_assist_enabled",
		"0", "3", false, false,
	},
	{
		"sched_ddl",
		"/proc/oplus_scheduler/sched_assist/sched_ddl_enabled",
		"0", "1", false, false,
	},
	{
		"sched_group",
		"/proc/oplus_scheduler/sched_assist/sched_group_enabled",
		"0", "3", true, false,
	},
	{
		"frame_boost",
		"/proc/sys/fbg/frame_boost_enabled",
		"0", "1", false, false,
	},
	{
		"frame_boost_stage",
		"/proc/sys/fbg/frame_boost_stage_enabled",
		"0", "1", false, false,
	},
	{
		"input_boost_ms",
		"/proc/sys/walt/input_boost/input_boost_ms",
		"0", "100", false, false,
	},
	{
		"input_boost_freq",
		"/proc/sys/walt/input_boost/input_boost_freq",
		"0 0 0 0 0 0 0 0", "748800 0 0 0 0 0 0 0", false, false,
	},
	{
		"core_ctl0",
		"/sys/devices/system/cpu/cpu0/core_ctl/enable",
		"0", "1", false, false,
	},
	{
		"core_ctl6",
		"/sys/devices/system/cpu/cpu6/core_ctl/enable",
		"0", "1", false, false,
	},
	{
		"bouncing",
		"/sys/module/cpufreq_bouncing/parameters/enable",
		"0", "1", false, false,
	},
	{
		"gov0",
		CHAOS_GOV_P0_PATH,
		NULL, "walt", false, true,
	},
	{
		"gov6",
		CHAOS_GOV_P6_PATH,
		NULL, "walt", false, true,
	},
	/*
	 * Asymmetric SCMI rate-limiting on cpufreq_chaos:
	 *  - policy0 (C0): up=1000us, down=3000us eliminates 2,040 Hz micro-idle
	 *    SCMI sawtooth during 120Hz scrolling while ~350/s idle wakeups prevent
	 *    any high-freq latch;
	 *  - policy6 (C1): up=1500us, down=0us guarantees instant idle drops to
	 *    1017 MHz across 100-250 ms Prime idle gaps (zero NOHZ Fmax latch).
	 */
	{
		"chaos_up0",
		"/sys/devices/system/cpu/cpufreq/policy0/chaos/up_rate_limit_us",
		"1000", "500", false, true,
	},
	{
		"chaos_dn0",
		"/sys/devices/system/cpu/cpufreq/policy0/chaos/down_rate_limit_us",
		"3000", "4000", false, true,
	},
	{
		"chaos_up6",
		"/sys/devices/system/cpu/cpufreq/policy6/chaos/up_rate_limit_us",
		"1500", "500", false, true,
	},
	{
		"chaos_dn6",
		"/sys/devices/system/cpu/cpufreq/policy6/chaos/down_rate_limit_us",
		"0", "4000", false, true,
	},
};

#define NR_CONFLICT_KNOBS (sizeof(conflict_knobs) / sizeof(conflict_knobs[0]))

static const char *const stat_names[STAT_NR] = {
	[STAT_LOCAL_FAST]      = "local_fast",
	[STAT_L2_HIT]          = "l2_cluster_hit",
	[STAT_TIER0]           = "tier0_interactive",
	[STAT_TIER1]           = "tier1_burst",
	[STAT_TIER2]           = "tier2_normal",
	[STAT_TIER3]           = "tier3_background",
	[STAT_T0_UCLAMP]       = "t0_why_uclamp",
	[STAT_T0_LATSENS]      = "t0_why_latsens",
	[STAT_T0_NICE]         = "t0_why_nice",
	[STAT_T0_INHERIT]      = "t0_why_inherit",
	[STAT_T0_VENDOR]       = "t0_why_vendor",
	[STAT_FRAME_BOOST_HIT] = "frame_boost_hit",
	[STAT_ENQ_C0_CRIT]     = "enq_c0_crit",
	[STAT_ENQ_C0_NORM]     = "enq_c0_norm",
	[STAT_ENQ_C0_BG]       = "enq_c0_bg",
	[STAT_ENQ_C1_CRIT]     = "enq_c1_crit",
	[STAT_ENQ_C1_NORM]     = "enq_c1_norm",
	[STAT_ENQ_FALLBACK]    = "enq_fallback",
	[STAT_ENQ_FALLBACK_BG] = "enq_fallback_bg",
	[STAT_C1_PROMOTE]      = "c1_promote",
	[STAT_C1_STEAL]        = "c1_steal_c0_crit",
	[STAT_PACK_HIT]        = "pack_hit",
	[STAT_WAKER_INHERIT]   = "waker_1hop_inherit",
	[STAT_DVFS_SET]        = "dvfs_set",
	[STAT_DVFS_SKIP]       = "dvfs_skip_deadband",
	[STAT_DVFS_RATELIMIT]  = "dvfs_skip_ratelimit",
	[STAT_RT_PREEMPT]      = "rt_preempt",
	[STAT_RT_REENQ]        = "rt_reenq_local",
	[STAT_YIELD]           = "task_yield",
	[STAT_LAT_LT50]        = "t0_lat_lt50us",
	[STAT_LAT_LT200]       = "t0_lat_50_200us",
	[STAT_LAT_LT500]       = "t0_lat_200_500us",
	[STAT_LAT_LT2M]        = "t0_lat_500_2000us",
	[STAT_LAT_LT8M]        = "t0_lat_2_8ms",
	[STAT_LAT_GE8M]        = "t0_lat_ge8ms",
	[STAT_T0_PREEMPT]      = "t0_preempt",
	[STAT_PINNED_LOCAL]    = "pinned_local_fast",
	[STAT_WAKE_SYNC_HIT]   = "wake_sync_hit",
	[STAT_C1_ANTI_PILEUP]  = "c1_anti_pileup",
	[STAT_GAME_BOOST_HIT]  = "game_boost_hit",
	[STAT_THERM_C1_AVOID]  = "therm_c1_avoid",
	[STAT_GPU_SUBMIT_T0]   = "gpu_submit_t0",
	[STAT_GPU_FENCE_BOOST]   = "gpu_fence_boost",
	[STAT_GPU_BOUND_SAVE]    = "gpu_bound_save",
	[STAT_PMU_MEMWALL_SAVE]  = "pmu_memwall_save",
	[STAT_PMU_COMPUTE_BOOST]   = "pmu_compute_boost",
	[STAT_BINDER_SYNC_BOOST]   = "binder_sync_boost",
	[STAT_BINDER_CHAIN_HOP]    = "binder_chain_hop",
	[STAT_BINDER_ASYNC_DEPRIO] = "binder_async_deprio",
};

static const struct chaos_cfg preset_auto = {
	.profile_id        = PROFILE_AUTO,
	.headroom_pct      = 106,	/* Whisper-cool idle; surges to 110% on active frame */
	.c0_t0_floor       = 0,		/* No idle floor; surges to 235 (~960 MHz) on frame */
	.c1_min_perf       = 0,		/* hw min 1017 MHz at idle */
	.c1_promote_util   = 760,
	.c1_demote_util    = 540,
	.c1_promote_uclamp = 640,
	.c1_stay_ms        = 20,
	.t0_uclamp_min     = 128,
	.t1_burst_us       = 1500,
	.t3_uclamp_max     = 384,
	.t3_perf_cap       = 520,
	.slice_t0_us       = 3000,
	.slice_t2_us       = 5000,
	.slice_c1_us       = 6000,
	.crit_inherit_ms   = 8,
	.pack_util_thresh  = 240,
	.pack_enable       = 1,
	.c1_overflow_t0    = 1,
	.dvfs_deadband     = 52,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
	.gpu_synergy       = 1,
	.pmu_synergy       = 1,
	.binder_synergy    = 1,
};

static const struct chaos_cfg preset_balanced = {
	.profile_id        = PROFILE_BALANCED,
	.headroom_pct      = 110,
	.c0_t0_floor       = 235,	/* ~810 MHz -> EM skips 748 to 960 MHz only on T0 */
	.c1_min_perf       = 0,		/* No idle floor on Prime (hw min 1017 MHz) */
	.c1_promote_util   = 760,	/* ~91% of C0 cap 836 (above 2745 MHz knee) */
	.c1_demote_util    = 520,
	.c1_promote_uclamp = 560,
	.c1_stay_ms        = 32,
	.t0_uclamp_min     = 128,
	.t1_burst_us       = 1500,
	.t3_uclamp_max     = 384,
	.t3_perf_cap       = 580,	/* ~1996 MHz C0 cap for background */
	.slice_t0_us       = 3000,
	.slice_t2_us       = 5000,
	.slice_c1_us       = 6000,
	.crit_inherit_ms   = 8,
	.pack_util_thresh  = 220,
	.pack_enable       = 1,
	.c1_overflow_t0    = 1,
	.dvfs_deadband     = 24,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
	.gpu_synergy       = 1,
	.pmu_synergy       = 1,
	.binder_synergy    = 1,
};

static const struct chaos_cfg preset_performance = {
	.profile_id        = PROFILE_PERFORMANCE,
	.headroom_pct      = 125,
	.c0_t0_floor       = 390,	/* ~1363 MHz */
	.c1_min_perf       = 280,	/* ~1117 MHz (only when demand >= c1_demote_util) */
	.c1_promote_util   = 640,
	.c1_demote_util    = 420,
	.c1_promote_uclamp = 440,
	.c1_stay_ms        = 48,
	.t0_uclamp_min     = 96,
	.t1_burst_us       = 2000,
	.t3_uclamp_max     = 384,
	.t3_perf_cap       = 760,	/* ~2600 MHz */
	.slice_t0_us       = 2500,
	.slice_t2_us       = 5000,
	.slice_c1_us       = 8000,
	.crit_inherit_ms   = 12,
	.pack_util_thresh  = 140,
	.pack_enable       = 0,
	.c1_overflow_t0    = 1,
	.dvfs_deadband     = 18,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
	.gpu_synergy       = 1,
	.pmu_synergy       = 1,
	.binder_synergy    = 1,
};

static const struct chaos_cfg preset_powersave = {
	.profile_id        = PROFILE_POWERSAVE,
	.headroom_pct      = 104,
	.c0_t0_floor       = 165,	/* ~556 MHz (pure util-driven on idle) */
	.c1_min_perf       = 0,		/* hw min 1017 MHz */
	.c1_promote_util   = 810,
	.c1_demote_util    = 600,
	.c1_promote_uclamp = 700,
	.c1_stay_ms        = 24,
	.t0_uclamp_min     = 192,
	.t1_burst_us       = 1200,
	.t3_uclamp_max     = 384,
	.t3_perf_cap       = 450,	/* ~1555 MHz */
	.slice_t0_us       = 3500,
	.slice_t2_us       = 5000,
	.slice_c1_us       = 5000,
	.crit_inherit_ms   = 6,
	.pack_util_thresh  = 280,
	.pack_enable       = 1,
	.c1_overflow_t0    = 0,
	.dvfs_deadband     = 28,
	.t3_cpuset_bg      = 1,
	.use_vendor_hints  = 1,
	.gpu_synergy       = 1,
	.pmu_synergy       = 1,
	.binder_synergy    = 1,
};

struct tune_desc {
	const char *name;
	size_t      offset;
	__u32       min_val;
	__u32       max_val;
};

#define TUNE_FIELD(field, lo, hi) \
	{ #field, offsetof(struct chaos_cfg, field), (lo), (hi) }

static const struct tune_desc tune_table[] = {
	TUNE_FIELD(headroom_pct,      100, 150),
	TUNE_FIELD(c0_t0_floor,         0, 1024),
	TUNE_FIELD(c1_min_perf,         0, 1024),
	TUNE_FIELD(c1_promote_util,   128, 1024),
	TUNE_FIELD(c1_demote_util,      0, 1024),
	TUNE_FIELD(c1_promote_uclamp,   0, 1024),
	TUNE_FIELD(c1_stay_ms,          0, 500),
	TUNE_FIELD(t0_uclamp_min,       1, 1024),
	TUNE_FIELD(t1_burst_us,       200, 10000),
	TUNE_FIELD(t3_uclamp_max,       0, 1024),
	TUNE_FIELD(t3_perf_cap,         0, 1024),
	TUNE_FIELD(slice_t0_us,       500, 20000),
	TUNE_FIELD(slice_t2_us,      1000, 20000),
	TUNE_FIELD(slice_c1_us,      1000, 30000),
	TUNE_FIELD(crit_inherit_ms,     0, 100),
	TUNE_FIELD(pack_util_thresh,    0, 1024),
	TUNE_FIELD(pack_enable,         0, 1),
	TUNE_FIELD(c1_overflow_t0,      0, 1),
	TUNE_FIELD(dvfs_deadband,       0, 128),
	TUNE_FIELD(t3_cpuset_bg,        0, 1),
	TUNE_FIELD(use_vendor_hints,    0, 1),
	TUNE_FIELD(gpu_synergy,         0, 1),
	TUNE_FIELD(pmu_synergy,         0, 1),
	TUNE_FIELD(binder_synergy,      0, 1),
};

static const char *profile_name(__u32 id)
{
	switch (id) {
	case PROFILE_AUTO:        return "auto";
	case PROFILE_BALANCED:    return "balanced";
	case PROFILE_PERFORMANCE: return "performance";
	case PROFILE_POWERSAVE:   return "powersave";
	default:                  return "custom";
	}
}

static bool get_profile_preset(const char *name, struct chaos_cfg *out)
{
	if (!strcmp(name, "auto")) {
		*out = preset_auto;
		return true;
	}
	if (!strcmp(name, "balanced")) {
		*out = preset_balanced;
		return true;
	}
	if (!strcmp(name, "performance") || !strcmp(name, "perf")) {
		*out = preset_performance;
		return true;
	}
	if (!strcmp(name, "powersave") || !strcmp(name, "eco")) {
		*out = preset_powersave;
		return true;
	}
	return false;
}

static void ensure_state_dirs(void)
{
	mkdir(CHAOS_STATE_DIR, 0700);
	mkdir(CHAOS_ORIG_DIR, 0700);
}

static int write_sysfs(const char *path, const char *val)
{
	struct stat st;

	if (stat(path, &st) == 0 && (st.st_mode & S_IWUSR) == 0)
		chmod(path, (st.st_mode & 0777) | 0200);

	int fd = open(path, O_WRONLY);
	if (fd < 0 && (errno == EACCES || errno == EPERM)) {
		chmod(path, 0644);
		fd = open(path, O_WRONLY);
	}
	if (fd < 0)
		return -errno;
	ssize_t n = write(fd, val, strlen(val));
	int err = (n < 0) ? -errno : 0;
	close(fd);
	return err;
}

static int read_sysfs(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	ssize_t n = read(fd, buf, sz - 1);
	int err = (n < 0) ? -errno : 0;
	close(fd);
	if (n >= 0) {
		buf[n] = '\0';
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
				 buf[n - 1] == ' ' || buf[n - 1] == '\t'))
			buf[--n] = '\0';
	}
	return err;
}

/* Normalize ColorOS proc formats ("enabled=3" -> "3", tabs -> single spaces). */
static void normalize_knob_val(const char *in, char *out, size_t sz)
{
	const char *p = in;

	if (!strncmp(p, "enabled=", 8))
		p += 8;

	size_t o = 0;
	bool in_ws = false;

	while (*p && o + 1 < sz) {
		if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			if (o > 0 && !in_ws) {
				out[o++] = ' ';
				in_ws = true;
			}
		} else {
			out[o++] = *p;
			in_ws = false;
		}
		p++;
	}
	if (o > 0 && out[o - 1] == ' ')
		o--;
	out[o] = '\0';
}

static int write_text_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -errno;
	ssize_t n = write(fd, val, strlen(val));
	int err = (n < 0) ? -errno : 0;
	close(fd);
	return err;
}

static bool has_word(const char *haystack, const char *word)
{
	size_t wlen = strlen(word);
	const char *p = haystack;

	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\n')
			p++;
		if (!*p)
			break;
		const char *start = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		if ((size_t)(p - start) == wlen && !memcmp(start, word, wlen))
			return true;
	}
	return false;
}

static const char *select_target_governor(void)
{
	char avail[256] = "";

	if (read_sysfs(CHAOS_GOV_AVAIL_PATH, avail, sizeof(avail)) == 0 &&
	    has_word(avail, "chaos"))
		return "chaos";
	return "schedutil";
}

static void orig_file_path(const char *tag, char *buf, size_t sz)
{
	snprintf(buf, sz, "%s/%s", CHAOS_ORIG_DIR, tag);
}

static int save_walt_bug_original(void)
{
	char orig[64];
	char bpath[128];
	int err = read_sysfs(CHAOS_WALT_BUG_PATH, orig, sizeof(orig));

	if (err) {
		fprintf(stderr, "chaos: read %s failed: %s\n",
			CHAOS_WALT_BUG_PATH, strerror(-err));
		return err;
	}
	if (!orig[0]) {
		fprintf(stderr, "chaos: %s is empty; refusing to disarm\n",
			CHAOS_WALT_BUG_PATH);
		return -EINVAL;
	}
	ensure_state_dirs();
	orig_file_path("panic_on_walt_bug", bpath, sizeof(bpath));
	err = write_text_file(bpath, orig);
	if (err) {
		fprintf(stderr, "chaos: write %s failed: %s\n", bpath, strerror(-err));
		return err;
	}
	return 0;
}

static void restore_walt_bug_original(void)
{
	char orig[64];
	char bpath[128];

	orig_file_path("panic_on_walt_bug", bpath, sizeof(bpath));
	int err = read_sysfs(bpath, orig, sizeof(orig));

	if (err) {
		unlink(bpath);
		return;
	}
	if (orig[0]) {
		err = write_sysfs(CHAOS_WALT_BUG_PATH, orig);
		if (err)
			fprintf(stderr, "chaos: restore %s to '%s' failed: %s\n",
				CHAOS_WALT_BUG_PATH, orig, strerror(-err));
	}
	unlink(bpath);
}

static bool kernel_has_native_chaos_gate(void)
{
	static int cached = -1;

	if (cached >= 0)
		return cached == 1;

	FILE *f = fopen("/proc/kallsyms", "r");
	if (!f) {
		cached = 0;
		return false;
	}
	char line[256];
	bool found = false;

	while (fgets(line, sizeof(line), f)) {
		if (strstr(line, " chaos_vendor_task_hint_fn\n") ||
		    strstr(line, " chaos_vendor_task_hint_fn\t")) {
			found = true;
			break;
		}
	}
	fclose(f);
	cached = found ? 1 : 0;
	return found;
}

static void save_conflict_originals(bool gov_only)
{
	char raw[128], norm[128], bpath[128];

	ensure_state_dirs();
	for (size_t i = 0; i < NR_CONFLICT_KNOBS; i++) {
		const struct conflict_knob *k = &conflict_knobs[i];

		if (gov_only && !k->is_gov)
			continue;
		orig_file_path(k->tag, bpath, sizeof(bpath));
		if (access(bpath, F_OK) == 0)
			continue;	/* Keep earliest pre-chaos original */
		if (read_sysfs(k->path, raw, sizeof(raw)) == 0 && raw[0]) {
			normalize_knob_val(raw, norm, sizeof(norm));
			if (norm[0])
				write_text_file(bpath, norm);
		}
	}
}

static const char *isolate_oppo_conflicts(bool gov_only, size_t *touched_out)
{
	const char *gov = select_target_governor();
	size_t touched = 0;

	save_conflict_originals(gov_only);
	for (size_t i = 0; i < NR_CONFLICT_KNOBS; i++) {
		const struct conflict_knob *k = &conflict_knobs[i];
		const char *want = k->target ? k->target : gov;

		if (gov_only && !k->is_gov)
			continue;
		if (strncmp(k->tag, "chaos_", 6) == 0) {
			if (strcmp(gov, "chaos") != 0)
				continue;
			/* Save policy{0,6}/chaos tunables only after gov=chaos creates them. */
			char raw[128], norm[128], bpath[128];

			orig_file_path(k->tag, bpath, sizeof(bpath));
			if (access(bpath, F_OK) != 0 &&
			    read_sysfs(k->path, raw, sizeof(raw)) == 0 && raw[0]) {
				normalize_knob_val(raw, norm, sizeof(norm));
				if (norm[0])
					write_text_file(bpath, norm);
			}
			write_sysfs(k->path, want);
		} else {
			write_sysfs(k->path, want);
		}
		touched++;
		if (k->drain_after)
			usleep(80000);
	}
	if (touched_out)
		*touched_out = touched;
	return gov;
}

static size_t restore_oppo_conflicts(void)
{
	char orig[128], bpath[128];
	bool gov_only = kernel_has_native_chaos_gate();
	size_t restored = 0;

	for (int i = (int)NR_CONFLICT_KNOBS - 1; i >= 0; i--) {
		const struct conflict_knob *k = &conflict_knobs[i];
		const char *val = k->fallback_orig;
		bool has_saved;

		orig_file_path(k->tag, bpath, sizeof(bpath));
		has_saved = (read_sysfs(bpath, orig, sizeof(orig)) == 0 && orig[0]);
		if (gov_only && !k->is_gov && !has_saved)
			continue;
		if (has_saved)
			val = orig;
		write_sysfs(k->path, val);
		unlink(bpath);
		restored++;
	}
	return restored;
}

static int enforce_conflicts_once(const char *gov, bool gov_only, unsigned long *per_knob)
{
	char raw[128], norm[128];
	int fixed = 0;

	for (size_t i = 0; i < NR_CONFLICT_KNOBS; i++) {
		const struct conflict_knob *k = &conflict_knobs[i];
		const char *want = k->target ? k->target : gov;

		if (gov_only && !k->is_gov)
			continue;
		if (!strncmp(k->tag, "chaos_", 6) && strcmp(gov, "chaos") != 0)
			continue;
		if (read_sysfs(k->path, raw, sizeof(raw)) != 0)
			continue;
		normalize_knob_val(raw, norm, sizeof(norm));
		if (strcmp(norm, want) != 0) {
			if (write_sysfs(k->path, want) == 0) {
				per_knob[i]++;
				fixed++;
			}
		}
	}
	return fixed;
}

static void write_guard_status(unsigned long total, const unsigned long *per_knob)
{
	char buf[512];
	int off = snprintf(buf, sizeof(buf), "pid=%d fixes_total=%lu",
			   (int)getpid(), total);

	for (size_t i = 0; i < NR_CONFLICT_KNOBS && off < (int)sizeof(buf) - 32; i++) {
		if (per_knob[i] > 0)
			off += snprintf(buf + off, sizeof(buf) - (size_t)off,
					" %s=%lu", conflict_knobs[i].tag, per_knob[i]);
	}
	snprintf(buf + off, sizeof(buf) - (size_t)off, "\n");
	write_text_file(CHAOS_GUARD_STATUS, buf);
}

static pid_t read_guard_pid(void)
{
	char buf[32];

	if (read_sysfs(CHAOS_GUARD_PID, buf, sizeof(buf)) != 0 || !buf[0])
		return -1;
	long pid = strtol(buf, NULL, 10);
	if (pid <= 1)
		return -1;
	if (kill((pid_t)pid, 0) != 0) {
		unlink(CHAOS_GUARD_PID);
		return -1;
	}
	return (pid_t)pid;
}

static int wait_sched_ext_disabled(void)
{
	char state[32] = "unknown";
	int last_err = 0;

	for (int i = 0; i < 250; i++) {
		int err = read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));

		if (!err && !strcmp(state, "disabled"))
			return 0;
		if (err)
			last_err = err;
		usleep(20000);
	}
	if (last_err)
		fprintf(stderr, "chaos: timeout waiting for sched_ext disabled (state read: %s)\n",
			strerror(-last_err));
	else
		fprintf(stderr, "chaos: timeout waiting for sched_ext disabled (state=%s after 5000 ms)\n",
			state);
	return -1;
}

static void print_cfg(const struct chaos_cfg *c)
{
	printf("profile=%s (%u)\n", profile_name(c->profile_id), c->profile_id);
	for (size_t i = 0; i < sizeof(tune_table) / sizeof(tune_table[0]); i++) {
		const __u32 *valp = (const __u32 *)((const char *)c + tune_table[i].offset);
		printf("  %-20s = %u  [%u..%u]\n",
		       tune_table[i].name, *valp,
		       tune_table[i].min_val, tune_table[i].max_val);
	}
}

struct chaos_topo {
	__u32 c0_mask;
	__u32 c1_mask;
	__u32 pack_mask;
	__u32 c0_cap;
	__u32 c1_cap;
	__u32 c0_scale;
	__u32 c0_fmin_perf;
	__u32 c1_fmin_perf;
	__u32 c0_rep_cpu;
	__u32 c1_rep_cpu;
};

static bool read_u64_sysfs(const char *path, uint64_t *out)
{
	char buf[64];

	if (read_sysfs(path, buf, sizeof(buf)) != 0 || !buf[0])
		return false;
	char *endp = NULL;
	errno = 0;
	unsigned long long v = strtoull(buf, &endp, 10);
	if (errno || endp == buf)
		return false;
	*out = (uint64_t)v;
	return true;
}

static bool cpulist_contains(const char *list, int cpu)
{
	const char *p = list;

	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == ',')
			p++;
		if (!isdigit((unsigned char)*p))
			break;
		char *end = NULL;
		long lo = strtol(p, &end, 10);
		long hi = lo;

		p = end;
		if (*p == '-') {
			p++;
			hi = strtol(p, &end, 10);
			p = end;
		}
		if (cpu >= lo && cpu <= hi)
			return true;
	}
	return false;
}

static bool find_policy_dir_for_cpu(int cpu, char *out_dir, size_t out_sz)
{
	char path[128], buf[128];

	for (int p = 0; p < CHAOS_NR_CPUS; p++) {
		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpufreq/policy%d/related_cpus", p);
		if (read_sysfs(path, buf, sizeof(buf)) == 0 &&
		    cpulist_contains(buf, cpu)) {
			snprintf(out_dir, out_sz,
				 "/sys/devices/system/cpu/cpufreq/policy%d", p);
			return true;
		}
	}
	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
	if (access(path, R_OK) == 0) {
		snprintf(out_dir, out_sz, "/sys/devices/system/cpu/cpu%d/cpufreq", cpu);
		return true;
	}
	return false;
}

static __u32 detect_cluster_fmin_perf(int rep_cpu, __u32 fallback_perf)
{
	char pdir[128], path[192], freqs_buf[512];
	uint64_t fmin_khz = 0, fmax_khz = 0, eff_fmin_khz = 0;

	if (!find_policy_dir_for_cpu(rep_cpu, pdir, sizeof(pdir)))
		return fallback_perf;

	snprintf(path, sizeof(path), "%s/cpuinfo_min_freq", pdir);
	if (!read_u64_sysfs(path, &fmin_khz) || !fmin_khz)
		return fallback_perf;
	snprintf(path, sizeof(path), "%s/cpuinfo_max_freq", pdir);
	if (!read_u64_sysfs(path, &fmax_khz) || !fmax_khz)
		return fallback_perf;

	eff_fmin_khz = fmin_khz;

	/* Prefer debugfs Energy Model to skip inefficient low-freq OPPs automatically. */
	snprintf(path, sizeof(path), "/sys/kernel/debug/energy_model/cpu%d", rep_cpu);
	DIR *d = opendir(path);
	if (d) {
		struct em_opp {
			uint64_t freq;
			uint64_t cost;
		} opps[64];
		int n = 0;
		struct dirent *de;

		while ((de = readdir(d)) != NULL && n < 64) {
			if (strncmp(de->d_name, "ps:", 3) != 0)
				continue;
			char fp[256], cp[256];
			uint64_t fq = 0, co = 0;

			snprintf(fp, sizeof(fp), "%s/%s/frequency", path, de->d_name);
			snprintf(cp, sizeof(cp), "%s/%s/cost", path, de->d_name);
			if (read_u64_sysfs(fp, &fq) && read_u64_sysfs(cp, &co) && fq) {
				opps[n].freq = fq;
				opps[n].cost = co;
				n++;
			}
		}
		closedir(d);

		for (int i = 0; i < n; i++) {
			for (int j = i + 1; j < n; j++) {
				if (opps[j].freq < opps[i].freq) {
					struct em_opp tmp = opps[i];

					opps[i] = opps[j];
					opps[j] = tmp;
				}
			}
		}
		for (int i = 0; i < n; i++) {
			bool ineff = false;

			for (int j = i + 1; j < n; j++) {
				if (opps[j].cost <= opps[i].cost) {
					ineff = true;
					break;
				}
			}
			if (!ineff) {
				eff_fmin_khz = opps[i].freq;
				break;
			}
		}
	} else if (fmin_khz == 384000ULL && fmax_khz == 3532800ULL) {
		/* SM8750 C0 fallback when debugfs EM is unmounted: 384 MHz is inefficient vs 556.8 MHz. */
		snprintf(path, sizeof(path), "%s/scaling_available_frequencies", pdir);
		if (read_sysfs(path, freqs_buf, sizeof(freqs_buf)) == 0 &&
		    strstr(freqs_buf, "556800") != NULL)
			eff_fmin_khz = 556800ULL;
	}

	uint64_t perf = (eff_fmin_khz * 1024ULL) / fmax_khz;
	if (perf < 1ULL)
		perf = 1ULL;
	else if (perf > 512ULL)
		perf = 512ULL;
	return (__u32)perf;
}

static void detect_soc_topology(struct chaos_topo *t)
{
	__u32 caps[CHAOS_NR_CPUS];
	__u32 present = 0;
	__u32 min_cap = UINT_MAX, max_cap = 0;

	memset(t, 0, sizeof(*t));
	memset(caps, 0, sizeof(caps));

	for (int cpu = 0; cpu < CHAOS_NR_CPUS; cpu++) {
		char path[128];
		uint64_t cap = 0;

		snprintf(path, sizeof(path),
			 "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
		if (!read_u64_sysfs(path, &cap) || cap == 0 || cap > 1024ULL)
			continue;
		caps[cpu] = (__u32)cap;
		present |= (1U << cpu);
		if (caps[cpu] < min_cap)
			min_cap = caps[cpu];
		if (caps[cpu] > max_cap)
			max_cap = caps[cpu];
	}

	if (!present) {
		t->c0_mask = CHAOS_C0_MASK;
		t->c1_mask = CHAOS_C1_MASK;
		t->pack_mask = CHAOS_PACK_MASK;
		t->c0_cap = CHAOS_C0_CAP;
		t->c1_cap = CHAOS_C1_CAP;
		t->c0_scale = 1255U;
		t->c0_fmin_perf = 160U;
		t->c1_fmin_perf = 241U;
		t->c0_rep_cpu = CHAOS_C0_START;
		t->c1_rep_cpu = CHAOS_C1_START;
		return;
	}

	if (min_cap < max_cap) {
		for (int cpu = 0; cpu < CHAOS_NR_CPUS; cpu++) {
			if (!(present & (1U << cpu)))
				continue;
			if (caps[cpu] == max_cap)
				t->c1_mask |= (1U << cpu);
			else
				t->c0_mask |= (1U << cpu);
		}
		t->c0_cap = min_cap;
		t->c1_cap = max_cap;
	} else {
		t->c0_mask = present;
		t->c1_mask = 0;
		t->c0_cap = max_cap;
		t->c1_cap = max_cap;
	}

	int pack_cnt = 0;
	for (int cpu = 0; cpu < CHAOS_NR_CPUS; cpu++) {
		if (!(t->c0_mask & (1U << cpu)))
			continue;
		if (pack_cnt == 0)
			t->c0_rep_cpu = (__u32)cpu;
		if (pack_cnt < 2) {
			t->pack_mask |= (1U << cpu);
			pack_cnt++;
		}
	}
	if (!t->pack_mask)
		t->pack_mask = CHAOS_PACK_MASK;

	t->c1_rep_cpu = t->c0_rep_cpu;
	if (t->c1_mask) {
		for (int cpu = 0; cpu < CHAOS_NR_CPUS; cpu++) {
			if (t->c1_mask & (1U << cpu)) {
				t->c1_rep_cpu = (__u32)cpu;
				break;
			}
		}
	}

	t->c0_scale = t->c0_cap ? ((1024U * 1024U + t->c0_cap - 1U) / t->c0_cap) : 1024U;
	t->c0_fmin_perf = detect_cluster_fmin_perf((int)t->c0_rep_cpu, 160U);
	t->c1_fmin_perf = t->c1_mask
			  ? detect_cluster_fmin_perf((int)t->c1_rep_cpu, 241U)
			  : t->c0_fmin_perf;
}

static void disable_gpu_tp_autoattach(struct chaos_bpf *skel)
{
	struct bpf_program *progs[6] = {
		skel->progs.tp_kgsl_gpubusy_prog,
		skel->progs.tp_kgsl_pwrlevel_prog,
		skel->progs.tp_kgsl_issueibcmds_prog,
		skel->progs.tp_kgsl_waittimestamp_entry_prog,
		skel->progs.tp_kgsl_waittimestamp_exit_prog,
		skel->progs.tp_kgsl_thermal_constraint_prog,
	};

	for (int i = 0; i < 6; i++)
		if (progs[i])
			bpf_program__set_autoattach(progs[i], false);
	if (skel->progs.tp_pmu_sched_switch)
		bpf_program__set_autoattach(skel->progs.tp_pmu_sched_switch, false);
	{
		struct bpf_program *bprogs[4] = {
			skel->progs.tp_binder_transaction_prog,
			skel->progs.tp_binder_thread_selected_prog,
			skel->progs.tp_binder_transaction_received_prog,
			skel->progs.tp_binder_wait_for_work_prog,
		};

		for (int i = 0; i < 4; i++)
			if (bprogs[i])
				bpf_program__set_autoattach(bprogs[i], false);
	}
}

static int open_pmu_event(int cpu, __u32 type, __u64 config)
{
	struct perf_event_attr attr = {
		.type = type,
		.size = sizeof(attr),
		.config = config,
		.exclude_hv = 1,
	};

	return (int)syscall(__NR_perf_event_open, &attr, -1, cpu, -1, 0);
}

static int setup_pmu_events(struct chaos_bpf *skel)
{
	uint64_t pmu_type_u64 = PERF_TYPE_RAW;
	__u32 pmu_type;
	int ready = 0;

	if (!read_u64_sysfs("/sys/bus/event_source/devices/armv8_pmuv3/type", &pmu_type_u64))
		pmu_type_u64 = PERF_TYPE_RAW;
	pmu_type = (__u32)pmu_type_u64;

	for (__u32 cpu = 0; cpu < CHAOS_NR_CPUS; cpu++) {
		int fd_c = open_pmu_event((int)cpu, pmu_type, 0x0011ULL);
		int fd_i = open_pmu_event((int)cpu, pmu_type, 0x0008ULL);
		int fd_s = open_pmu_event((int)cpu, pmu_type, 0x4005ULL);

		if (fd_c < 0 || fd_i < 0 || fd_s < 0) {
			if (cpu == 0)
				fprintf(stderr, "chaos: pmu open cpu0 (type=%u) failed: cyc=%d inst=%d stall=%d errno=%d\n",
					pmu_type, fd_c, fd_i, fd_s, errno);
		} else if (bpf_map__update_elem(skel->maps.pmu_cyc, &cpu, sizeof(cpu), &fd_c, sizeof(fd_c), BPF_ANY) == 0 &&
			   bpf_map__update_elem(skel->maps.pmu_inst, &cpu, sizeof(cpu), &fd_i, sizeof(fd_i), BPF_ANY) == 0 &&
			   bpf_map__update_elem(skel->maps.pmu_stall, &cpu, sizeof(cpu), &fd_s, sizeof(fd_s), BPF_ANY) == 0) {
			ready++;
		} else if (cpu == 0) {
			fprintf(stderr, "chaos: pmu map update cpu0 failed: errno=%d\n", errno);
		}
		if (fd_c >= 0) close(fd_c);
		if (fd_i >= 0) close(fd_i);
		if (fd_s >= 0) close(fd_s);
	}
	return ready;
}

static int attach_gpu_tracepoints(struct chaos_bpf *skel,
				  struct bpf_link *links[6], bool pin)
{
	struct bpf_program *progs[6] = {
		skel->progs.tp_kgsl_gpubusy_prog,
		skel->progs.tp_kgsl_pwrlevel_prog,
		skel->progs.tp_kgsl_issueibcmds_prog,
		skel->progs.tp_kgsl_waittimestamp_entry_prog,
		skel->progs.tp_kgsl_waittimestamp_exit_prog,
		skel->progs.tp_kgsl_thermal_constraint_prog,
	};
	static const char *const pins[6] = {
		CHAOS_PIN_TP_BUSY,
		CHAOS_PIN_TP_PWR,
		CHAOS_PIN_TP_ISSUE,
		CHAOS_PIN_TP_WENT,
		CHAOS_PIN_TP_WEXIT,
		CHAOS_PIN_TP_THERM,
	};
	int attached = 0;

	for (int i = 0; i < 6; i++) {
		links[i] = NULL;
		if (!progs[i])
			continue;
		links[i] = bpf_program__attach(progs[i]);
		if (!links[i])
			continue;
		if (pin) {
			unlink(pins[i]);
			if (bpf_link__pin(links[i], pins[i]) != 0)
				fprintf(stderr, "chaos: warn: pin %s failed: %s\n",
					pins[i], strerror(errno));
		}
		attached++;
	}
	return attached;
}

static int attach_binder_tracepoints(struct chaos_bpf *skel,
				     struct bpf_link *links[4], bool pin)
{
	struct bpf_program *progs[4] = {
		skel->progs.tp_binder_transaction_prog,
		skel->progs.tp_binder_thread_selected_prog,
		skel->progs.tp_binder_transaction_received_prog,
		skel->progs.tp_binder_wait_for_work_prog,
	};
	static const char *const pins[4] = {
		CHAOS_PIN_TP_BTRANS,
		CHAOS_PIN_TP_BSEL,
		CHAOS_PIN_TP_BRECV,
		CHAOS_PIN_TP_BWAIT,
	};
	int attached = 0;

	for (int i = 0; i < 4; i++) {
		links[i] = NULL;
		if (!progs[i])
			continue;
		links[i] = bpf_program__attach(progs[i]);
		if (!links[i])
			continue;
		if (pin) {
			unlink(pins[i]);
			if (bpf_link__pin(links[i], pins[i]) != 0)
				fprintf(stderr, "chaos: warn: pin %s failed: %s\n",
					pins[i], strerror(errno));
		}
		attached++;
	}
	return attached;
}

static int cmd_start(const char *prof_arg, bool force_legacy)
{
	struct chaos_bpf *skel = NULL;
	struct bpf_link *link = NULL;
	struct chaos_cfg init_cfg = preset_auto;
	bool native_gate = !force_legacy && kernel_has_native_chaos_gate();
	const char *gov;
	size_t touched_knobs = 0;
	__u32 zero = 0;
	int err;

	if (prof_arg && !get_profile_preset(prof_arg, &init_cfg)) {
		fprintf(stderr, "chaos: unknown profile '%s' (expected auto|balanced|performance|powersave)\n",
			prof_arg);
		return 1;
	}

	if (access(CHAOS_PIN_LINK, F_OK) == 0) {
		fprintf(stderr, "chaos: already pinned at %s (run 'stop' first)\n",
			CHAOS_PIN_LINK);
		return 1;
	}

	if (mkdir(CHAOS_PIN_DIR, 0700) && errno != EEXIST) {
		fprintf(stderr, "chaos: mkdir %s: %s\n", CHAOS_PIN_DIR, strerror(errno));
		return 1;
	}

	if (save_walt_bug_original()) {
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}
	err = write_sysfs(CHAOS_WALT_BUG_PATH, "0");
	if (err) {
		fprintf(stderr, "chaos: write %s=0 failed: %s\n",
			CHAOS_WALT_BUG_PATH, strerror(-err));
		restore_walt_bug_original();
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	skel = SCX_OPS_OPEN(chaos_ops, chaos_bpf);
	if (!skel) {
		fprintf(stderr, "chaos: failed to open BPF skeleton: %s\n",
			strerror(errno));
		restore_walt_bug_original();
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	struct chaos_topo topo;

	disable_gpu_tp_autoattach(skel);
	detect_soc_topology(&topo);
	skel->rodata->topo_c0_mask      = topo.c0_mask;
	skel->rodata->topo_c1_mask      = topo.c1_mask;
	skel->rodata->topo_pack_mask    = topo.pack_mask;
	skel->rodata->topo_c0_cap       = topo.c0_cap;
	skel->rodata->topo_c1_cap       = topo.c1_cap;
	skel->rodata->topo_c0_scale     = topo.c0_scale;
	skel->rodata->topo_c0_fmin_perf = topo.c0_fmin_perf;
	skel->rodata->topo_c1_fmin_perf = topo.c1_fmin_perf;
	skel->rodata->topo_c0_rep_cpu   = topo.c0_rep_cpu;
	skel->rodata->topo_c1_rep_cpu   = topo.c1_rep_cpu;

	UEI_SET_SIZE(skel, chaos_ops, uei);
	if (chaos_bpf__load(skel)) {
		fprintf(stderr, "chaos: failed to load BPF skeleton: %s\n",
			strerror(errno));
		chaos_bpf__destroy(skel);
		restore_walt_bug_original();
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	err = bpf_map__update_elem(skel->maps.cfg, &zero, sizeof(zero),
				   &init_cfg, sizeof(init_cfg), BPF_ANY);
	if (err) {
		fprintf(stderr, "chaos: seed cfg map failed: %s\n", strerror(-err));
		chaos_bpf__destroy(skel);
		restore_walt_bug_original();
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	gov = isolate_oppo_conflicts(native_gate, &touched_knobs);

	link = SCX_OPS_ATTACH(skel, chaos_ops, chaos_bpf);
	if (!link) {
		err = -errno;
		fprintf(stderr, "chaos: attach_struct_ops failed: %s\n", strerror(-err));
		restore_oppo_conflicts();
		restore_walt_bug_original();
		chaos_bpf__destroy(skel);
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	err = bpf_link__pin(link, CHAOS_PIN_LINK);
	if (err) {
		fprintf(stderr, "chaos: pin link %s failed: %s\n",
			CHAOS_PIN_LINK, strerror(-err));
		bpf_link__destroy(link);
		wait_sched_ext_disabled();
		restore_oppo_conflicts();
		restore_walt_bug_original();
		chaos_bpf__destroy(skel);
		rmdir(CHAOS_PIN_DIR);
		return 1;
	}

	unlink(CHAOS_PIN_STATS);
	bpf_map__pin(skel->maps.stats, CHAOS_PIN_STATS);
	unlink(CHAOS_PIN_CFG);
	bpf_map__pin(skel->maps.cfg, CHAOS_PIN_CFG);
	unlink(CHAOS_PIN_GPU);
	bpf_map__pin(skel->maps.gpu_state, CHAOS_PIN_GPU);
	struct bpf_link *gpu_links[6] = { NULL };
	int kgsl_tp = attach_gpu_tracepoints(skel, gpu_links, true);
	for (int i = 0; i < 6; i++)
		bpf_link__destroy(gpu_links[i]);
	unlink(CHAOS_PIN_BINDER);
	bpf_map__pin(skel->maps.binder_state, CHAOS_PIN_BINDER);
	struct bpf_link *binder_links[4] = { NULL };
	int binder_tp = attach_binder_tracepoints(skel, binder_links, true);
	for (int i = 0; i < 4; i++)
		bpf_link__destroy(binder_links[i]);
	int pmu_cpus = setup_pmu_events(skel);
	if (pmu_cpus > 0) {
		struct bpf_link *plink = bpf_program__attach(skel->progs.tp_pmu_sched_switch);

		if (plink) {
			unlink(CHAOS_PIN_TP_PMU);
			bpf_link__pin(plink, CHAOS_PIN_TP_PMU);
			bpf_link__destroy(plink);
		}
		unlink(CHAOS_PIN_PMU);
		bpf_map__pin(skel->maps.pmu_state, CHAOS_PIN_PMU);
		unlink(CHAOS_PIN_PMU_CYC);
		bpf_map__pin(skel->maps.pmu_cyc, CHAOS_PIN_PMU_CYC);
		unlink(CHAOS_PIN_PMU_INST);
		bpf_map__pin(skel->maps.pmu_inst, CHAOS_PIN_PMU_INST);
		unlink(CHAOS_PIN_PMU_STALL);
		bpf_map__pin(skel->maps.pmu_stall, CHAOS_PIN_PMU_STALL);
	}
	/* Clean up any legacy timer pin left by v5.0-v5.3. */
	unlink("/sys/fs/bpf/chaos/timer");

	bpf_link__destroy(link);
	chaos_bpf__destroy(skel);

	char state[32] = "unknown";
	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	printf("chaos: started (state=%s, mode=%s, profile=%s, pinned=%s, gov=%s, knobs=%zu, kgsl_tp=%d/6, binder_tp=%d/4, pmu_cpus=%d/8, topo=c0:0x%x(%u,fmin=%u) c1:0x%x(%u,fmin=%u), lb_enable=untouched, panic_on_walt_bug=0)\n",
	       state, native_gate ? "native-gated" : "legacy-isolated",
	       profile_name(init_cfg.profile_id), CHAOS_PIN_LINK, gov, touched_knobs, kgsl_tp, binder_tp, pmu_cpus,
	       topo.c0_mask, topo.c0_cap, topo.c0_fmin_perf,
	       topo.c1_mask, topo.c1_cap, topo.c1_fmin_perf);
	return strcmp(state, "enabled") == 0 ? 0 : 1;
}

static int cmd_verify(void)
{
	struct chaos_bpf *skel;
	struct chaos_topo topo;
	struct bpf_link *gpu_links[6] = { NULL };
	struct bpf_link *binder_links[4] = { NULL };
	struct bpf_link *plink = NULL;
	struct chaos_gpu_state gs = { 0 };
	struct chaos_pmu_state ps = { 0 };
	struct chaos_binder_state bs = { 0 };
	__u32 zero = 0;
	int kgsl_tp, binder_tp, pmu_cpus;

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	skel = SCX_OPS_OPEN(chaos_ops, chaos_bpf);
	if (!skel) {
		fprintf(stderr, "chaos verify: open failed: %s\n", strerror(errno));
		return 1;
	}
	disable_gpu_tp_autoattach(skel);
	detect_soc_topology(&topo);
	skel->rodata->topo_c0_mask      = topo.c0_mask;
	skel->rodata->topo_c1_mask      = topo.c1_mask;
	skel->rodata->topo_pack_mask    = topo.pack_mask;
	skel->rodata->topo_c0_cap       = topo.c0_cap;
	skel->rodata->topo_c1_cap       = topo.c1_cap;
	skel->rodata->topo_c0_scale     = topo.c0_scale;
	skel->rodata->topo_c0_fmin_perf = topo.c0_fmin_perf;
	skel->rodata->topo_c1_fmin_perf = topo.c1_fmin_perf;
	skel->rodata->topo_c0_rep_cpu   = topo.c0_rep_cpu;
	skel->rodata->topo_c1_rep_cpu   = topo.c1_rep_cpu;

	UEI_SET_SIZE(skel, chaos_ops, uei);
	if (chaos_bpf__load(skel)) {
		fprintf(stderr, "chaos verify: bpf load failed: %s\n", strerror(errno));
		chaos_bpf__destroy(skel);
		return 1;
	}

	kgsl_tp = attach_gpu_tracepoints(skel, gpu_links, false);
	binder_tp = attach_binder_tracepoints(skel, binder_links, false);
	pmu_cpus = setup_pmu_events(skel);
	if (pmu_cpus > 0)
		plink = bpf_program__attach(skel->progs.tp_pmu_sched_switch);
	usleep(1500000);
	bpf_map__lookup_elem(skel->maps.gpu_state, &zero, sizeof(zero), &gs, sizeof(gs), 0);
	bpf_map__lookup_elem(skel->maps.pmu_state, &zero, sizeof(zero), &ps, sizeof(ps), 0);
	bpf_map__lookup_elem(skel->maps.binder_state, &zero, sizeof(zero), &bs, sizeof(bs), 0);

	bpf_link__destroy(plink);
	for (int i = 0; i < 4; i++)
		bpf_link__destroy(binder_links[i]);
	for (int i = 0; i < 6; i++)
		bpf_link__destroy(gpu_links[i]);
	chaos_bpf__destroy(skel);

	printf("chaos verify: OK (bpf_load=0 kgsl_tp=%d/6 binder_tp=%d/4 binder_sync=%llu binder_hops=%llu binder_bg=%llu binder_sel=%llu binder_recv=%llu pmu_cpus=%d/8 pmu_samples=%llu avg_ipc=%.2f avg_mem=%u%% gpu_busy=%u%% gpu_submits=%llu gpu_samples=%llu)\n",
	       kgsl_tp, binder_tp,
	       (unsigned long long)bs.sync_txns,
	       (unsigned long long)bs.chain_hops,
	       (unsigned long long)bs.async_bg_txns,
	       (unsigned long long)bs.sel_hits,
	       (unsigned long long)bs.recv_hits,
	       pmu_cpus,
	       (unsigned long long)ps.samples,
	       (double)ps.avg_ipc_x100 / 100.0,
	       ps.avg_mem_pct,
	       gs.busy_pct,
	       (unsigned long long)gs.submit_cnt,
	       (unsigned long long)gs.busy_samples);
	return (kgsl_tp == 6 && binder_tp == 4 && pmu_cpus == 8 && ps.samples > 0) ? 0 : 1;
}

static int stop_internal(bool quiet)
{
	char state[32] = "unknown";

	unlink(CHAOS_PIN_LINK);
	unlink(CHAOS_PIN_STATS);
	unlink(CHAOS_PIN_CFG);
	unlink(CHAOS_PIN_GPU);
	unlink(CHAOS_PIN_TP_BUSY);
	unlink(CHAOS_PIN_TP_PWR);
	unlink(CHAOS_PIN_TP_ISSUE);
	unlink(CHAOS_PIN_TP_WENT);
	unlink(CHAOS_PIN_TP_WEXIT);
	unlink(CHAOS_PIN_TP_THERM);
	unlink(CHAOS_PIN_TP_PMU);
	unlink(CHAOS_PIN_PMU);
	unlink(CHAOS_PIN_PMU_CYC);
	unlink(CHAOS_PIN_PMU_INST);
	unlink(CHAOS_PIN_PMU_STALL);
	unlink(CHAOS_PIN_BINDER);
	unlink(CHAOS_PIN_TP_BTRANS);
	unlink(CHAOS_PIN_TP_BSEL);
	unlink(CHAOS_PIN_TP_BRECV);
	unlink(CHAOS_PIN_TP_BWAIT);
	unlink("/sys/fs/bpf/chaos/timer");
	rmdir(CHAOS_PIN_DIR);

	if (wait_sched_ext_disabled() != 0) {
		fprintf(stderr, "chaos: stop aborted: sched_ext was not disabled; conflict nodes left untouched\n");
		return 1;
	}

	usleep(50000);
	size_t restored = restore_oppo_conflicts();
	restore_walt_bug_original();
	unlink(CHAOS_GUARD_PID);
	unlink(CHAOS_GUARD_STATUS);

	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	if (!quiet) {
		printf("chaos: stopped (state=%s, restored %zu knobs + panic_on_walt_bug, lb_enable=untouched)\n",
		       state, restored);
	}
	return 0;
}

static int cmd_stop(void)
{
	pid_t gpid = read_guard_pid();

	if (gpid > 1) {
		kill(gpid, SIGTERM);
		for (int i = 0; i < 60; i++) {
			if (kill(gpid, 0) != 0)
				break;
			usleep(100000);
		}
		if (access(CHAOS_PIN_LINK, F_OK) != 0 &&
		    read_guard_pid() <= 1) {
			char state[32] = "unknown";

			read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
			if (!strcmp(state, "disabled")) {
				printf("chaos: stopped (guard pid=%d exited cleanly, state=disabled)\n",
				       (int)gpid);
				return 0;
			}
		}
	}
	return stop_internal(false);
}

static int cmd_guard(int argc, char **argv)
{
	bool daemonize = false;
	const char *prof_arg = NULL;

	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--daemon") || !strcmp(argv[i], "-d"))
			daemonize = true;
		else if (!prof_arg)
			prof_arg = argv[i];
	}

	if (read_guard_pid() > 1) {
		fprintf(stderr, "chaos: guard already running (run 'chaos stop' first)\n");
		return 1;
	}

	if (access(CHAOS_PIN_LINK, F_OK) != 0) {
		if (cmd_start(prof_arg, false) != 0)
			return 1;
	}

	if (daemonize) {
		pid_t pid = fork();
		if (pid < 0) {
			perror("chaos: fork");
			return 1;
		}
		if (pid > 0) {
			printf("chaos: guard daemon launched (pid=%d)\n", (int)pid);
			return 0;
		}
		setsid();
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				close(devnull);
		}
	}

	ensure_state_dirs();
	char pbuf[32];
	snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
	write_text_file(CHAOS_GUARD_PID, pbuf);

	/* Keep guard at minimal priority so it never perturbs interactive threads. */
	nice(19);

	g_stop_req = 0;
	signal(SIGTERM, handle_sig);
	signal(SIGINT, handle_sig);

	const char *gov = select_target_governor();
	bool gov_only = kernel_has_native_chaos_gate();
	unsigned long per_knob[NR_CONFLICT_KNOBS] = { 0 };
	unsigned long total_fixes = 0;
	int fast_cycles = 5;

	write_guard_status(0, per_knob);

	while (!g_stop_req) {
		char state[32] = "unknown";

		if (read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state)) == 0 &&
		    strcmp(state, "enabled") != 0) {
			/* Failsafe: sched_ext exited unexpectedly; restore walt & exit. */
			stop_internal(true);
			return 0;
		}

		int fixed = enforce_conflicts_once(gov, gov_only, per_knob);
		if (fixed > 0) {
			total_fixes += (unsigned long)fixed;
			fast_cycles = 5;
			write_guard_status(total_fixes, per_knob);
		}

		if (fast_cycles > 0) {
			fast_cycles--;
			usleep(300000);		/* 300 ms burst right after attach/drift */
		} else {
			usleep(1500000);	/* 1.5 s calm steady state (~0.00% CPU) */
		}
	}

	stop_internal(daemonize);
	return 0;
}

static int cmd_profile(const char *prof_arg)
{
	struct chaos_cfg next_cfg;
	__u32 zero = 0;

	if (!get_profile_preset(prof_arg, &next_cfg)) {
		fprintf(stderr, "chaos: unknown profile '%s' (expected auto|balanced|performance|powersave)\n",
			prof_arg);
		return 1;
	}

	int fd = bpf_obj_get(CHAOS_PIN_CFG);
	if (fd < 0) {
		fprintf(stderr, "chaos: cannot open %s (%s) — is chaos started?\n",
			CHAOS_PIN_CFG, strerror(errno));
		return 1;
	}

	if (bpf_map_update_elem(fd, &zero, &next_cfg, BPF_ANY) != 0) {
		fprintf(stderr, "chaos: update cfg failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);
	printf("chaos: profile switched live -> %s\n", profile_name(next_cfg.profile_id));
	return 0;
}

static int cmd_tune(int argc, char **argv)
{
	struct chaos_cfg cur;
	__u32 zero = 0;

	if (argc < 1) {
		fprintf(stderr, "usage: chaos tune <key=val> [key2=val2 ...]\n");
		return 1;
	}

	int fd = bpf_obj_get(CHAOS_PIN_CFG);
	if (fd < 0) {
		fprintf(stderr, "chaos: cannot open %s (%s) — is chaos started?\n",
			CHAOS_PIN_CFG, strerror(errno));
		return 1;
	}

	if (bpf_map_lookup_elem(fd, &zero, &cur) != 0) {
		fprintf(stderr, "chaos: read cfg failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}

	for (int i = 0; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		if (!eq || eq == argv[i] || eq[1] == '\0') {
			fprintf(stderr, "chaos: invalid pair '%s' (expected key=val)\n", argv[i]);
			close(fd);
			return 1;
		}
		size_t klen = (size_t)(eq - argv[i]);
		char *endp = NULL;
		errno = 0;
		unsigned long v = strtoul(eq + 1, &endp, 10);
		if (errno || !endp || *endp != '\0' || v > UINT_MAX) {
			fprintf(stderr, "chaos: invalid numeric value in '%s'\n", argv[i]);
			close(fd);
			return 1;
		}

		bool found = false;
		for (size_t j = 0; j < sizeof(tune_table) / sizeof(tune_table[0]); j++) {
			if (strlen(tune_table[j].name) == klen &&
			    !memcmp(tune_table[j].name, argv[i], klen)) {
				if (v < tune_table[j].min_val || v > tune_table[j].max_val) {
					fprintf(stderr, "chaos: %s=%lu out of range [%u..%u]\n",
						tune_table[j].name, v,
						tune_table[j].min_val, tune_table[j].max_val);
					close(fd);
					return 1;
				}
				__u32 *dst = (__u32 *)((char *)&cur + tune_table[j].offset);
				*dst = (__u32)v;
				found = true;
				break;
			}
		}
		if (!found) {
			fprintf(stderr, "chaos: unknown tunable '%.*s' (run 'chaos config' to list)\n",
				(int)klen, argv[i]);
			close(fd);
			return 1;
		}
	}

	cur.profile_id = PROFILE_CUSTOM;
	if (bpf_map_update_elem(fd, &zero, &cur, BPF_ANY) != 0) {
		fprintf(stderr, "chaos: update cfg failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);
	printf("chaos: live tune applied (profile=custom)\n");
	for (int i = 0; i < argc; i++)
		printf("  %s\n", argv[i]);
	return 0;
}

static int cmd_config(void)
{
	struct chaos_cfg cur;
	__u32 zero = 0;

	int fd = bpf_obj_get(CHAOS_PIN_CFG);
	if (fd < 0) {
		fprintf(stderr, "chaos: cannot open %s (%s) — is chaos started?\n",
			CHAOS_PIN_CFG, strerror(errno));
		return 1;
	}
	if (bpf_map_lookup_elem(fd, &zero, &cur) != 0) {
		fprintf(stderr, "chaos: read cfg failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);
	print_cfg(&cur);
	return 0;
}

static int cmd_status(void)
{
	char state[32] = "unknown", rej[32] = "?", gov0[32] = "?", gov6[32] = "?";
	char cc0[16] = "?", cc6[16] = "?", cb[16] = "?", sa[32] = "?", sg[16] = "?";
	char fb[16] = "?", ib[16] = "?", lb[32] = "?", ops[64] = "?";
	char gstat[256] = "";
	const char *prof = "-";

	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	read_sysfs("/sys/kernel/sched_ext/root/ops", ops, sizeof(ops));
	read_sysfs("/sys/kernel/sched_ext/nr_rejected", rej, sizeof(rej));
	read_sysfs(CHAOS_GOV_P0_PATH, gov0, sizeof(gov0));
	read_sysfs(CHAOS_GOV_P6_PATH, gov6, sizeof(gov6));
	read_sysfs("/sys/devices/system/cpu/cpu0/core_ctl/enable", cc0, sizeof(cc0));
	read_sysfs("/sys/devices/system/cpu/cpu6/core_ctl/enable", cc6, sizeof(cc6));
	read_sysfs("/sys/module/cpufreq_bouncing/parameters/enable", cb, sizeof(cb));
	read_sysfs("/proc/oplus_scheduler/sched_assist/sched_assist_enabled", sa, sizeof(sa));
	read_sysfs("/proc/oplus_scheduler/sched_assist/sched_group_enabled", sg, sizeof(sg));
	read_sysfs("/proc/sys/fbg/frame_boost_enabled", fb, sizeof(fb));
	read_sysfs("/proc/sys/walt/input_boost/input_boost_ms", ib, sizeof(ib));
	read_sysfs("/proc/oplus_scheduler/sched_assist/lb_enable", lb, sizeof(lb));

	int cfd = bpf_obj_get(CHAOS_PIN_CFG);
	if (cfd >= 0) {
		struct chaos_cfg cur;
		__u32 zero = 0;

		if (bpf_map_lookup_elem(cfd, &zero, &cur) == 0)
			prof = profile_name(cur.profile_id);
		close(cfd);
	}

	pid_t gpid = read_guard_pid();
	bool native_gate = kernel_has_native_chaos_gate();
	printf("state=%s ops=%s mode=%s sensor_bridge=%s profile=%s nr_rejected=%s pinned=%d gov=%s/%s core_ctl=%s/%s bouncing=%s sa=%s sg=%s fb=%s ib=%sms lb=%s\n",
	       state, ops, native_gate ? "native-gated" : "legacy-isolated",
	       native_gate ? "yes" : "no", prof, rej,
	       access(CHAOS_PIN_LINK, F_OK) == 0 ? 1 : 0,
	       gov0, gov6, cc0, cc6, cb, sa, sg, fb, ib, lb);
	if (gpid > 1) {
		read_sysfs(CHAOS_GUARD_STATUS, gstat, sizeof(gstat));
		printf("guard=running %s\n", gstat[0] ? gstat : "(initializing)");
	} else {
		printf("guard=stopped\n");
	}

	int gfd = bpf_obj_get(CHAOS_PIN_GPU);
	if (gfd >= 0) {
		struct chaos_gpu_state gs = { 0 };
		__u32 zero = 0;

		if (bpf_map_lookup_elem(gfd, &zero, &gs) == 0) {
			printf("gpu=on freq=%uMHz busy=%u%% ewma=%u therm_cap=%uMHz waiters=%u submits=%llu waits=%llu samples=%llu\n",
			       gs.freq_mhz, gs.busy_pct, gs.util_ewma, gs.therm_max_mhz,
			       gs.active_waiters,
			       (unsigned long long)gs.submit_cnt,
			       (unsigned long long)gs.wait_cnt,
			       (unsigned long long)gs.busy_samples);
		}
		close(gfd);
	}

	int pfd = bpf_obj_get(CHAOS_PIN_PMU);
	if (pfd >= 0) {
		struct chaos_pmu_state ps = { 0 };
		__u32 zero = 0;

		if (bpf_map_lookup_elem(pfd, &zero, &ps) == 0) {
			printf("pmu=on samples=%llu avg_ipc=%.2f avg_mem_stall=%u%% memwall=%llu compute=%llu\n",
			       (unsigned long long)ps.samples,
			       (double)ps.avg_ipc_x100 / 100.0,
			       ps.avg_mem_pct,
			       (unsigned long long)ps.memwall_hits,
			       (unsigned long long)ps.compute_hits);
		}
		close(pfd);
	}

	int bfd = bpf_obj_get(CHAOS_PIN_BINDER);
	if (bfd >= 0) {
		struct chaos_binder_state bs = { 0 };
		__u32 zero = 0;

		if (bpf_map_lookup_elem(bfd, &zero, &bs) == 0) {
			printf("binder=on sync=%llu hops=%llu async_bg=%llu sel=%llu recv=%llu\n",
			       (unsigned long long)bs.sync_txns,
			       (unsigned long long)bs.chain_hops,
			       (unsigned long long)bs.async_bg_txns,
			       (unsigned long long)bs.sel_hits,
			       (unsigned long long)bs.recv_hits);
		}
		close(bfd);
	}

	int fd = bpf_obj_get(CHAOS_PIN_STATS);
	if (fd < 0)
		return 0;

	int ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0 || ncpus > 64)
		ncpus = CHAOS_NR_CPUS;
	struct chaos_stats *percpu = calloc((size_t)ncpus, sizeof(*percpu));
	unsigned long long sums[STAT_NR] = { 0 };
	__u32 zero = 0;

	if (percpu && bpf_map_lookup_elem(fd, &zero, percpu) == 0) {
		for (__u32 i = 0; i < STAT_NR; i++) {
			unsigned long long sum = 0;
			for (int c = 0; c < ncpus; c++)
				sum += percpu[c].cnt[i];
			sums[i] = sum;
			printf("  %-22s %llu\n", stat_names[i], sum);
		}
	}
	free(percpu);
	close(fd);

	unsigned long long t_tot = sums[STAT_TIER0] + sums[STAT_TIER1] +
				   sums[STAT_TIER2] + sums[STAT_TIER3];
	if (t_tot > 0) {
		printf("  tier_share             T0=%.1f%% T1=%.1f%% T2=%.1f%% T3=%.1f%%\n",
		       100.0 * (double)sums[STAT_TIER0] / (double)t_tot,
		       100.0 * (double)sums[STAT_TIER1] / (double)t_tot,
		       100.0 * (double)sums[STAT_TIER2] / (double)t_tot,
		       100.0 * (double)sums[STAT_TIER3] / (double)t_tot);
	}
	unsigned long long d_tot = sums[STAT_DVFS_SET] + sums[STAT_DVFS_SKIP] +
				   sums[STAT_DVFS_RATELIMIT];
	if (d_tot > 0) {
		printf("  dvfs_saved             %.1f%% (deadband=%.1f%% ratelimit=%.1f%%)\n",
		       100.0 * (double)(sums[STAT_DVFS_SKIP] + sums[STAT_DVFS_RATELIMIT]) / (double)d_tot,
		       100.0 * (double)sums[STAT_DVFS_SKIP] / (double)d_tot,
		       100.0 * (double)sums[STAT_DVFS_RATELIMIT] / (double)d_tot);
	}
	unsigned long long l_tot = sums[STAT_LAT_LT50] + sums[STAT_LAT_LT200] +
				   sums[STAT_LAT_LT500] + sums[STAT_LAT_LT2M] +
				   sums[STAT_LAT_LT8M] + sums[STAT_LAT_GE8M];
	if (l_tot > 0) {
		static const char *const blabels[6] = {
			"<50us", "<200us", "<500us", "<2ms", "<8ms", ">=8ms"
		};
		unsigned long long bvals[6] = {
			sums[STAT_LAT_LT50], sums[STAT_LAT_LT200], sums[STAT_LAT_LT500],
			sums[STAT_LAT_LT2M], sums[STAT_LAT_LT8M], sums[STAT_LAT_GE8M]
		};
		unsigned long long acc = 0;
		const char *p50 = "-", *p95 = "-", *p99 = "-";

		for (int b = 0; b < 6; b++) {
			acc += bvals[b];
			double pct = 100.0 * (double)acc / (double)l_tot;

			if (p50[0] == '-' && pct >= 50.0)
				p50 = blabels[b];
			if (p95[0] == '-' && pct >= 95.0)
				p95 = blabels[b];
			if (p99[0] == '-' && pct >= 99.0)
				p99 = blabels[b];
		}
		printf("  t0_wakeup_lat          n=%llu P50=%s P95=%s P99=%s\n",
		       l_tot, p50, p95, p99);
	}
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  chaos start [auto|balanced|performance|powersave] [--legacy]\n"
		"  chaos guard [--daemon] [auto|balanced|performance|powersave]\n"
		"  chaos stop\n"
		"  chaos verify\n"
		"  chaos status | stats\n"
		"  chaos config\n"
		"  chaos profile <auto|balanced|performance|powersave>\n"
		"  chaos tune <key=val> [key2=val2 ...]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}
	if (!strcmp(argv[1], "start")) {
		const char *prof = NULL;
		bool legacy = false;

		for (int i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--legacy"))
				legacy = true;
			else if (!prof)
				prof = argv[i];
		}
		return cmd_start(prof, legacy);
	}
	if (!strcmp(argv[1], "guard"))
		return cmd_guard(argc - 2, argv + 2);
	if (!strcmp(argv[1], "stop"))
		return cmd_stop();
	if (!strcmp(argv[1], "verify"))
		return cmd_verify();
	if (!strcmp(argv[1], "status") || !strcmp(argv[1], "stats"))
		return cmd_status();
	if (!strcmp(argv[1], "config"))
		return cmd_config();
	if (!strcmp(argv[1], "profile")) {
		if (argc < 3) {
			fprintf(stderr, "usage: chaos profile <balanced|performance|powersave>\n");
			return 1;
		}
		return cmd_profile(argv[2]);
	}
	if (!strcmp(argv[1], "tune"))
		return cmd_tune(argc - 2, argv + 2);

	fprintf(stderr, "chaos: unknown command '%s'\n", argv[1]);
	usage();
	return 1;
}
