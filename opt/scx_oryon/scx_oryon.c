// SPDX-License-Identifier: GPL-2.0
/*
 * scx_oryon.c - Zero-resident-daemon bpffs-pinned loader & conflict-surface
 * manager for scx_oryon on OnePlus 13 (SM8750 / Android 17).
 *
 * Subcommands:
 *   scx_oryon start   - Isolate OPPO conflicts (core_ctl=0, cpufreq_bouncing=0,
 *                       governor=schedutil), attach & pin to /sys/fs/bpf/scx_oryon
 *   scx_oryon stop    - Unpin/detach scx_oryon and restore walt/core_ctl/bouncing
 *   scx_oryon status  - Print live sched_ext state, nr_rejected, and BPF counters
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <scx/common.h>
#include "scx_oryon.h"
#include "scx_oryon.skel.h"

static const char *const stat_names[STAT_NR] = {
	[STAT_LOCAL_FAST]    = "local_fast",
	[STAT_L2_HIT]        = "l2_cluster_hit",
	[STAT_ENQ_C0_CRIT]   = "enq_c0_crit",
	[STAT_ENQ_C0_NORM]   = "enq_c0_norm",
	[STAT_ENQ_C1_CRIT]   = "enq_c1_crit",
	[STAT_ENQ_C1_NORM]   = "enq_c1_norm",
	[STAT_ENQ_GLOBAL]    = "enq_global",
	[STAT_C1_PROMOTE]    = "c1_promote",
	[STAT_C1_STEAL]      = "c1_steal_c0_crit",
	[STAT_PACK_HIT]      = "light_pack_hit",
	[STAT_WAKER_INHERIT] = "waker_crit_inherit",
};

static int write_sysfs(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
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

static void isolate_oppo_conflicts(bool enable_scx)
{
	const char *gov = enable_scx ? "schedutil" : "walt";
	const char *cc  = enable_scx ? "0" : "1";
	const char *cb  = enable_scx ? "0" : "1";

	/* 1. Disable core_ctl so WALT-driven isolation never fights Prime promotion. */
	write_sysfs("/sys/devices/system/cpu/cpu0/core_ctl/enable", cc);
	write_sysfs("/sys/devices/system/cpu/cpu6/core_ctl/enable", cc);

	/* 2. Disable cpufreq_bouncing so its 50ms 2.4GHz clamp never fights scx_bpf_cpuperf_set. */
	write_sysfs("/sys/module/cpufreq_bouncing/parameters/enable", cb);

	/* 3. Switch cpufreq policies cleanly between schedutil (scx) and walt (stock). */
	write_sysfs("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", gov);
	write_sysfs("/sys/devices/system/cpu/cpufreq/policy6/scaling_governor", gov);
}

static int cmd_start(void)
{
	struct scx_oryon_bpf *skel = NULL;
	struct bpf_link *link = NULL;
	int err;

	if (access(ORYON_PIN_LINK, F_OK) == 0) {
		fprintf(stderr, "scx_oryon: already pinned at %s (run 'stop' first)\n",
			ORYON_PIN_LINK);
		return 1;
	}

	if (mkdir(ORYON_PIN_DIR, 0700) && errno != EEXIST) {
		fprintf(stderr, "scx_oryon: mkdir %s: %s\n", ORYON_PIN_DIR, strerror(errno));
		return 1;
	}

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	skel = SCX_OPS_OPEN(oryon_ops, scx_oryon_bpf);
	if (!skel) {
		fprintf(stderr, "scx_oryon: failed to open BPF skeleton: %s\n",
			strerror(errno));
		return 1;
	}

	SCX_OPS_LOAD(skel, oryon_ops, scx_oryon_bpf, uei);

	isolate_oppo_conflicts(true);

	link = SCX_OPS_ATTACH(skel, oryon_ops, scx_oryon_bpf);
	if (!link) {
		err = -errno;
		fprintf(stderr, "scx_oryon: attach_struct_ops failed: %s\n", strerror(-err));
		isolate_oppo_conflicts(false);
		scx_oryon_bpf__destroy(skel);
		return 1;
	}

	err = bpf_link__pin(link, ORYON_PIN_LINK);
	if (err) {
		fprintf(stderr, "scx_oryon: pin link %s failed: %s\n",
			ORYON_PIN_LINK, strerror(-err));
		bpf_link__destroy(link);
		isolate_oppo_conflicts(false);
		scx_oryon_bpf__destroy(skel);
		return 1;
	}

	/* Pin stats map for zero-daemon telemetry via 'scx_oryon status'. */
	unlink(ORYON_PIN_STATS);
	bpf_map__pin(skel->maps.stats, ORYON_PIN_STATS);

	/* Closing userspace handles leaves the pinned struct_ops active in kernel (0% daemon CPU). */
	bpf_link__destroy(link);
	scx_oryon_bpf__destroy(skel);

	char state[32] = "unknown";
	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	printf("scx_oryon: started (state=%s, pinned=%s, gov=schedutil, core_ctl=0, bouncing=0)\n",
	       state, ORYON_PIN_LINK);
	return strcmp(state, "enabled") == 0 ? 0 : 1;
}

static int cmd_stop(void)
{
	unlink(ORYON_PIN_LINK);
	unlink(ORYON_PIN_STATS);
	rmdir(ORYON_PIN_DIR);

	usleep(100000);
	isolate_oppo_conflicts(false);

	char state[32] = "unknown";
	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	printf("scx_oryon: stopped (state=%s, restored gov=walt, core_ctl=1, bouncing=1)\n",
	       state);
	return 0;
}

static int cmd_status(void)
{
	char state[32] = "unknown", rej[32] = "?", gov0[32] = "?", gov6[32] = "?";
	char cc0[16] = "?", cc6[16] = "?", cb[16] = "?";

	read_sysfs("/sys/kernel/sched_ext/state", state, sizeof(state));
	read_sysfs("/sys/kernel/sched_ext/nr_rejected", rej, sizeof(rej));
	read_sysfs("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor", gov0, sizeof(gov0));
	read_sysfs("/sys/devices/system/cpu/cpufreq/policy6/scaling_governor", gov6, sizeof(gov6));
	read_sysfs("/sys/devices/system/cpu/cpu0/core_ctl/enable", cc0, sizeof(cc0));
	read_sysfs("/sys/devices/system/cpu/cpu6/core_ctl/enable", cc6, sizeof(cc6));
	read_sysfs("/sys/module/cpufreq_bouncing/parameters/enable", cb, sizeof(cb));

	printf("state=%s nr_rejected=%s pinned=%d gov=%s/%s core_ctl=%s/%s bouncing=%s\n",
	       state, rej, access(ORYON_PIN_LINK, F_OK) == 0 ? 1 : 0,
	       gov0, gov6, cc0, cc6, cb);

	int fd = bpf_obj_get(ORYON_PIN_STATS);
	if (fd < 0)
		return 0;

	int ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0 || ncpus > 64)
		ncpus = ORYON_NR_CPUS;
	__u64 vals[64];

	for (__u32 i = 0; i < STAT_NR; i++) {
		memset(vals, 0, sizeof(vals));
		if (bpf_map_lookup_elem(fd, &i, vals) == 0) {
			unsigned long long sum = 0;
			for (int c = 0; c < ncpus; c++)
				sum += vals[c];
			printf("  %-20s %llu\n", stat_names[i], sum);
		}
	}
	close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: scx_oryon <start|stop|status>\n");
		return 1;
	}
	if (!strcmp(argv[1], "start"))
		return cmd_start();
	if (!strcmp(argv[1], "stop"))
		return cmd_stop();
	if (!strcmp(argv[1], "status"))
		return cmd_status();
	fprintf(stderr, "unknown command: %s (expected start|stop|status)\n", argv[1]);
	return 1;
}
