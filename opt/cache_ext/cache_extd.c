// SPDX-License-Identifier: GPL-2.0
/*
 * cache_extd: Userspace loader & Android top-app UID tracker for cache_ext.
 *
 * Attaches op13_smart_cache BPF struct_ops policy to MGLRU, syncs foreground
 * top-app UIDs into fg_uids every 250ms, and detaches cleanly on exit.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "cache_ext_shared.h"
#include "cache_ext.skel.h"

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int read_pid_uid(int pid, uint32_t *uid_out)
{
	char path[64], line[128];
	FILE *f;

	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned int u = 0;

		if (strncmp(line, "Uid:", 4) == 0 && sscanf(line + 4, "%u", &u) == 1) {
			fclose(f);
			*uid_out = (uint32_t)u;
			return 0;
		}
	}
	fclose(f);
	return -1;
}

static void sync_top_app_uids(int map_fd, uint32_t *prev_uids, int *prev_cnt)
{
	static const char *const paths[] = {
		"/dev/cpuset/top-app/cgroup.procs",
		"/sys/fs/cgroup/top-app/cgroup.procs",
		"/dev/stune/top-app/cgroup.procs",
	};
	uint32_t cur_uids[CE_FG_UID_MAX];
	int cur_cnt = 0;
	FILE *f = NULL;

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		f = fopen(paths[i], "r");
		if (f)
			break;
	}
	if (!f)
		return;

	char line[64];
	while (fgets(line, sizeof(line), f) && cur_cnt < CE_FG_UID_MAX) {
		int pid = atoi(line);
		uint32_t uid = 0;

		if (pid <= 0 || read_pid_uid(pid, &uid) != 0 || uid < 10000)
			continue;

		bool dup = false;
		for (int j = 0; j < cur_cnt; j++) {
			if (cur_uids[j] == uid) {
				dup = true;
				break;
			}
		}
		if (!dup)
			cur_uids[cur_cnt++] = uid;
	}
	fclose(f);

	/* Delete UIDs that left top-app. */
	for (int i = 0; i < *prev_cnt; i++) {
		bool keep = false;
		for (int j = 0; j < cur_cnt; j++) {
			if (prev_uids[i] == cur_uids[j]) {
				keep = true;
				break;
			}
		}
		if (!keep)
			bpf_map_delete_elem(map_fd, &prev_uids[i]);
	}

	/* Insert/refresh current top-app UIDs. */
	uint32_t val = 1;
	for (int j = 0; j < cur_cnt; j++)
		bpf_map_update_elem(map_fd, &cur_uids[j], &val, BPF_ANY);

	memcpy(prev_uids, cur_uids, (size_t)cur_cnt * sizeof(uint32_t));
	*prev_cnt = cur_cnt;
}

static void read_small_file(const char *path, char *out, size_t sz)
{
	FILE *f = fopen(path, "r");

	out[0] = '\0';
	if (!f)
		return;
	if (fgets(out, (int)sz, f)) {
		size_t n = strlen(out);
		while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
			out[--n] = '\0';
	}
	fclose(f);
}

static void print_status(void)
{
	FILE *f = fopen("/proc/cache_ext", "r");
	char buf[512];

	if (f) {
		printf("=== /proc/cache_ext ===\n");
		while (fgets(buf, sizeof(buf), f))
			fputs(buf, stdout);
		fclose(f);
	} else {
		printf("/proc/cache_ext unavailable (%s)\n", strerror(errno));
	}

	char corder[32], en64[64], alloc64[32], fb64[32];
	read_small_file("/proc/sys/vm/compact_target_order", corder, sizeof(corder));
	read_small_file("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled",
			en64, sizeof(en64));
	read_small_file("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/stats/anon_fault_alloc",
			alloc64, sizeof(alloc64));
	read_small_file("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/stats/anon_fault_fallback",
			fb64, sizeof(fb64));
	if (corder[0] || en64[0]) {
		printf("=== CONTPTE 64KB mTHP ===\n"
		       "compact_target_order=%s hugepages-64kB=%s alloc=%s fallback=%s\n",
		       corder[0] ? corder : "?", en64[0] ? en64 : "?",
		       alloc64[0] ? alloc64 : "0", fb64[0] ? fb64 : "0");
	}

	int sfd = bpf_obj_get(CE_PIN_STATS);
	if (sfd < 0)
		return;

	int ncpus = libbpf_num_possible_cpus();
	if (ncpus <= 0) {
		close(sfd);
		return;
	}
	struct ce_stats *percpu = calloc((size_t)ncpus, sizeof(*percpu));
	struct ce_stats sum = { 0 };
	uint32_t zero = 0;

	if (percpu && bpf_map_lookup_elem(sfd, &zero, percpu) == 0) {
		for (int i = 0; i < ncpus; i++) {
			sum.evict_total += percpu[i].evict_total;
			sum.evict_protect_t0 += percpu[i].evict_protect_t0;
			sum.evict_protect_coldstart += percpu[i].evict_protect_coldstart;
			sum.evict_protect_refault += percpu[i].evict_protect_refault;
			sum.evict_protect_fg += percpu[i].evict_protect_fg;
			sum.evict_protect_exec += percpu[i].evict_protect_exec;
			sum.evict_protect_hot += percpu[i].evict_protect_hot;
			sum.evict_force_stream += percpu[i].evict_force_stream;
			sum.evict_force_cold_large += percpu[i].evict_force_cold_large;
			sum.evict_default += percpu[i].evict_default;
			sum.added_total += percpu[i].added_total;
			sum.added_refault += percpu[i].added_refault;
			sum.reclaim_total += percpu[i].reclaim_total;
			sum.reclaim_file += percpu[i].reclaim_file;
			sum.reclaim_anon += percpu[i].reclaim_anon;
			sum.reclaim_default += percpu[i].reclaim_default;
		}
		printf("=== BPF policy breakdown ===\n"
		       "evict_total=%llu default=%llu\n"
		       "protect: t0=%llu coldstart=%llu refault=%llu fg=%llu exec=%llu hot=%llu\n"
		       "evict:   stream=%llu cold_large=%llu\n"
		       "added:   total=%llu refault=%llu\n"
		       "reclaim: total=%llu file=%llu anon=%llu default=%llu\n",
		       (unsigned long long)sum.evict_total,
		       (unsigned long long)sum.evict_default,
		       (unsigned long long)sum.evict_protect_t0,
		       (unsigned long long)sum.evict_protect_coldstart,
		       (unsigned long long)sum.evict_protect_refault,
		       (unsigned long long)sum.evict_protect_fg,
		       (unsigned long long)sum.evict_protect_exec,
		       (unsigned long long)sum.evict_protect_hot,
		       (unsigned long long)sum.evict_force_stream,
		       (unsigned long long)sum.evict_force_cold_large,
		       (unsigned long long)sum.added_total,
		       (unsigned long long)sum.added_refault,
		       (unsigned long long)sum.reclaim_total,
		       (unsigned long long)sum.reclaim_file,
		       (unsigned long long)sum.reclaim_anon,
		       (unsigned long long)sum.reclaim_default);
	}
	free(percpu);
	close(sfd);
}

static void cleanup_pins(void)
{
	unlink(CE_PIN_LINK);
	unlink(CE_PIN_CFG);
	unlink(CE_PIN_FG_UIDS);
	unlink(CE_PIN_STATS);
}

int main(int argc, char **argv)
{
	bool once = false;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--status") == 0) {
			print_status();
			return 0;
		}
		if (strcmp(argv[i], "--once") == 0)
			once = true;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	libbpf_set_strict_mode(LIBBPF_STRICT_ALL);
	struct cache_ext_bpf *skel = cache_ext_bpf__open_and_load();
	if (!skel) {
		fprintf(stderr, "cache_extd: open_and_load failed: %s\n", strerror(errno));
		return 1;
	}

	struct ce_cfg cfg = {
		.stream_thresh = 64,
		.bg_stream_thresh = 32,
		.refault_shield = 2,
		.hit_shield = 4,
		.large_file_pages = 4096,
		.enable_protect = 1,
		.enable_evict = 1,
		.enable_reclaim = 1,
	};
	uint32_t zero = 0;
	if (bpf_map__update_elem(skel->maps.cfg_map, &zero, sizeof(zero),
				 &cfg, sizeof(cfg), BPF_ANY) != 0) {
		fprintf(stderr, "cache_extd: seed cfg failed: %s\n", strerror(errno));
		cache_ext_bpf__destroy(skel);
		return 1;
	}

	struct bpf_link *link = bpf_map__attach_struct_ops(skel->maps.op13_smart_cache);
	if (!link) {
		fprintf(stderr, "cache_extd: attach_struct_ops failed: %s\n", strerror(errno));
		cache_ext_bpf__destroy(skel);
		return 1;
	}

	mkdir(CE_PIN_DIR, 0755);
	cleanup_pins();
	bpf_link__pin(link, CE_PIN_LINK);
	bpf_map__pin(skel->maps.cfg_map, CE_PIN_CFG);
	bpf_map__pin(skel->maps.fg_uids, CE_PIN_FG_UIDS);
	bpf_map__pin(skel->maps.stats_map, CE_PIN_STATS);

	fprintf(stderr, "cache_extd: attached op13_smart_cache (pid=%d)\n", getpid());

	uint32_t prev_uids[CE_FG_UID_MAX] = { 0 };
	int prev_cnt = 0;
	int fg_fd = bpf_map__fd(skel->maps.fg_uids);

	while (!g_stop) {
		sync_top_app_uids(fg_fd, prev_uids, &prev_cnt);
		if (once) {
			print_status();
			break;
		}
		usleep(250000);
	}

	cleanup_pins();
	bpf_link__destroy(link);
	cache_ext_bpf__destroy(skel);
	fprintf(stderr, "cache_extd: detached cleanly\n");
	return 0;
}
