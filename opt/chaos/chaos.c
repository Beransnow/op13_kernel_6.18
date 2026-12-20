// SPDX-License-Identifier: GPL-2.0
/*
 * chaos.c - Zero-resident-daemon bpffs-pinned loader, conflict-surface manager,
 * and live hot-tuner for the chaos sched_ext scheduler (v2.1) on OnePlus 13.
 *
 * Subcommands:
 *   chaos start [balanced|performance|powersave]
 *   chaos stop
 *   chaos status | stats
 *   chaos config
 *   chaos profile <balanced|performance|powersave>
 *   chaos tune <key=val> [key2=val2 ...]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "chaos.h"
#include "chaos.skel.h"

#define CHAOS_WALT_BUG_PATH	"/proc/sys/walt/panic_on_walt_bug"
#define CHAOS_WALT_BUG_BAK	"/data/local/tmp/.chaos_walt_bug"
#define CHAOS_GOV_AVAIL_PATH	"/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors"
#define CHAOS_GOV_P0_PATH	"/sys/devices/system/cpu/cpufreq/policy0/scaling_governor"
#define CHAOS_GOV_P6_PATH	"/sys/devices/system/cpu/cpufreq/policy6/scaling_governor"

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
};

static const struct chaos_cfg preset_balanced = {
	.profile_id        = PROFILE_BALANCED,
	.headroom_pct      = 112,
	.c0_t0_floor       = 280,	/* ~960 MHz (SM8750 C0 sweet spot, cost 1288) */
	.c1_min_perf       = 0,		/* No idle floor on Prime (hw min 1017 MHz) */
	.c1_promote_util   = 760,	/* ~91% of C0 cap 836 (above 2745 MHz knee) */
	.c1_demote_util    = 520,
	.c1_promote_uclamp = 560,
	.c1_stay_ms        = 32,
	.t0_uclamp_min     = 128,
	.t1_burst_us       = 1500,
	.t3_uclamp_max     = 512,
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
	.t3_uclamp_max     = 512,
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
};

static const char *profile_name(__u32 id)
{
	switch (id) {
	case PROFILE_BALANCED:    return "balanced";
	case PROFILE_PERFORMANCE: return "performance";
	case PROFILE_POWERSAVE:   return "powersave";
	default:                  return "custom";
	}
}

static bool get_profile_preset(const char *name, struct chaos_cfg *out)
{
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

/* Write sysfs node, clearing ColorOS/horae 0444 read-only locks if present. */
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
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
			buf[--n] = '\0';
	}
	return err;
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

static int save_walt_bug_original(void)
{
	char orig[64];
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
	err = write_text_file(CHAOS_WALT_BUG_BAK, orig);
	if (err) {
		fprintf(stderr, "chaos: write %s failed: %s\n",
			CHAOS_WALT_BUG_BAK, strerror(-err));
		return err;
	}
	return 0;
}

static void restore_walt_bug_original(void)
{
	char orig[64];
	int err = read_sysfs(CHAOS_WALT_BUG_BAK, orig, sizeof(orig));

	if (err) {
		if (err != -ENOENT)
			fprintf(stderr, "chaos: read %s failed: %s; skip panic_on_walt_bug restore\n",
				CHAOS_WALT_BUG_BAK, strerror(-err));
		unlink(CHAOS_WALT_BUG_BAK);
		return;
	}
	if (!orig[0]) {
		fprintf(stderr, "chaos: %s is empty; skip panic_on_walt_bug restore\n",
			CHAOS_WALT_BUG_BAK);
		unlink(CHAOS_WALT_BUG_BAK);
		return;
	}
	err = write_sysfs(CHAOS_WALT_BUG_PATH, orig);
	if (err)
		fprintf(stderr, "chaos: restore %s to '%s' failed: %s\n",
			CHAOS_WALT_BUG_PATH, orig, strerror(-err));
	unlink(CHAOS_WALT_BUG_BAK);
}

static int wait_sched_ext_disabled(void)
{
	char state[32] = "unknown";
	int last_err = 0;

	/* Poll every 20 ms, up to 5000 ms, for an explicit disabled state. */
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

static const char *isolate_oppo_conflicts(void)
{
	const char *gov = select_target_governor();

	/*
	 * Leave lb_enable untouched at its default 1 so sa_balance.c gates
	 * both Oplus LB and WALT walt_lb_tick via is_hmbird_enabled().
	 */
	write_sysfs("/proc/oplus_scheduler/sched_assist/sched_assist_enabled", "0");
	write_sysfs("/proc/oplus_scheduler/sched_assist/sched_ddl_enabled", "0");

	usleep(80000);

	write_sysfs("/sys/devices/system/cpu/cpu0/core_ctl/enable", "0");
	write_sysfs("/sys/devices/system/cpu/cpu6/core_ctl/enable", "0");
	write_sysfs("/sys/module/cpufreq_bouncing/parameters/enable", "0");
	write_sysfs(CHAOS_GOV_P0_PATH, gov);
	write_sysfs(CHAOS_GOV_P6_PATH, gov);
	return gov;
}

static void restore_oppo_conflicts(void)
{
	write_sysfs(CHAOS_GOV_P0_PATH, "walt");
	write_sysfs(CHAOS_GOV_P6_PATH, "walt");
	write_sysfs("/sys/module/cpufreq_bouncing/parameters/enable", "1");
	write_sysfs("/sys/devices/system/cpu/cpu0/core_ctl/enable", "1");
	write_sysfs("/sys/devices/system/cpu/cpu6/core_ctl/enable", "1");
	write_sysfs("/proc/oplus_scheduler/sched_assist/sched_ddl_enabled", "1");
	write_sysfs("/proc/oplus_scheduler/sched_assist/sched_assist_enabled", "3");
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

static int cmd_start(const char *prof_arg)
{
	struct chaos_bpf *skel = NULL;
	struct bpf_link *link = NULL;
	struct chaos_cfg init_cfg = preset_balanced;
	const char *gov;
	__u32 zero = 0;
	int err;

	if (prof_arg && !get_profile_preset(prof_arg, &init_cfg)) {
		fprintf(stderr, "chaos: unknown profile '%s' (expected balanced|performance|powersave)\n",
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

	gov = isolate_oppo_conflicts();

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

	bpf_link__destroy(link);
	chaos_bpf__destroy(skel);

	char state[32] = "unknown";
	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	printf("chaos: started (state=%s, profile=%s, pinned=%s, gov=%s, core_ctl=0, bouncing=0, sched_ddl=0, sched_assist=0, lb_enable=untouched, panic_on_walt_bug=0)\n",
	       state, profile_name(init_cfg.profile_id), CHAOS_PIN_LINK, gov);
	return strcmp(state, "enabled") == 0 ? 0 : 1;
}

static int cmd_stop(void)
{
	char state[32] = "unknown";

	unlink(CHAOS_PIN_LINK);
	unlink(CHAOS_PIN_STATS);
	unlink(CHAOS_PIN_CFG);
	rmdir(CHAOS_PIN_DIR);

	if (wait_sched_ext_disabled() != 0) {
		fprintf(stderr, "chaos: stop aborted: sched_ext was not disabled; conflict nodes left untouched\n");
		return 1;
	}

	usleep(50000);
	restore_oppo_conflicts();
	restore_walt_bug_original();

	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	printf("chaos: stopped (state=%s, restored gov=walt, core_ctl=1, bouncing=1, sched_ddl=1, sched_assist=3, lb_enable=untouched, panic_on_walt_bug=restored)\n",
	       state);
	return 0;
}

static int cmd_profile(const char *prof_arg)
{
	struct chaos_cfg next_cfg;
	__u32 zero = 0;

	if (!get_profile_preset(prof_arg, &next_cfg)) {
		fprintf(stderr, "chaos: unknown profile '%s' (expected balanced|performance|powersave)\n",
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
	char cc0[16] = "?", cc6[16] = "?", cb[16] = "?", sa[32] = "?", lb[32] = "?";
	char ops[64] = "?";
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
	read_sysfs("/proc/oplus_scheduler/sched_assist/lb_enable", lb, sizeof(lb));

	int cfd = bpf_obj_get(CHAOS_PIN_CFG);
	if (cfd >= 0) {
		struct chaos_cfg cur;
		__u32 zero = 0;

		if (bpf_map_lookup_elem(cfd, &zero, &cur) == 0)
			prof = profile_name(cur.profile_id);
		close(cfd);
	}

	printf("state=%s ops=%s profile=%s nr_rejected=%s pinned=%d gov=%s/%s core_ctl=%s/%s bouncing=%s sa=%s lb=%s\n",
	       state, ops, prof, rej, access(CHAOS_PIN_LINK, F_OK) == 0 ? 1 : 0,
	       gov0, gov6, cc0, cc6, cb, sa, lb);

	int fd = bpf_obj_get(CHAOS_PIN_STATS);
	if (fd < 0)
		return 0;

	int ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0 || ncpus > 64)
		ncpus = CHAOS_NR_CPUS;
	__u64 vals[64];
	unsigned long long sums[STAT_NR] = { 0 };

	for (__u32 i = 0; i < STAT_NR; i++) {
		memset(vals, 0, sizeof(vals));
		if (bpf_map_lookup_elem(fd, &i, vals) == 0) {
			unsigned long long sum = 0;
			for (int c = 0; c < ncpus; c++)
				sum += vals[c];
			sums[i] = sum;
			printf("  %-22s %llu\n", stat_names[i], sum);
		}
	}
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
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  chaos start [balanced|performance|powersave]\n"
		"  chaos stop\n"
		"  chaos status | stats\n"
		"  chaos config\n"
		"  chaos profile <balanced|performance|powersave>\n"
		"  chaos tune <key=val> [key2=val2 ...]\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}
	if (!strcmp(argv[1], "start"))
		return cmd_start(argc >= 3 ? argv[2] : NULL);
	if (!strcmp(argv[1], "stop"))
		return cmd_stop();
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
