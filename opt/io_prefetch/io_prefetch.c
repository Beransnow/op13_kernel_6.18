#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

#if defined(__has_include)
#  if __has_include(<linux/io_uring.h>)
#    include <linux/io_uring.h>
#  endif
#endif

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#endif
#ifndef SYS_io_uring_enter
#define SYS_io_uring_enter 426
#endif

#define IP_OP_FADVISE 24
#define IP_ENTER_GETEVENTS 1
#define IP_OFF_SQ_RING 0ULL
#define IP_OFF_CQ_RING 0x8000000ULL
#define IP_OFF_SQES 0x10000000ULL

struct ip_sqe {
	uint8_t opcode;
	uint8_t flags;
	uint16_t ioprio;
	int32_t fd;
	uint64_t off;
	uint64_t addr;
	uint32_t len;
	uint32_t op_flags;
	uint64_t user_data;
	uint16_t buf_index;
	uint16_t personality;
	int32_t splice_fd_in;
	uint64_t addr3;
	uint64_t pad;
};

struct ip_cqe {
	uint64_t user_data;
	int32_t res;
	uint32_t flags;
};

struct ip_sq_off {
	uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, resv1;
	uint64_t user_addr;
};

struct ip_cq_off {
	uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, resv1;
	uint64_t user_addr;
};

struct ip_params {
	uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
	uint32_t features, wq_fd;
	uint32_t resv[3];
	struct ip_sq_off sq_off;
	struct ip_cq_off cq_off;
};

_Static_assert(sizeof(struct ip_sqe) == 64, "sqe layout");
_Static_assert(sizeof(struct ip_cqe) == 16, "cqe layout");
_Static_assert(sizeof(struct ip_params) == 120, "params layout");

#define MODDIR "/data/adb/modules/io_prefetch"
#define PROF_DIR MODDIR "/profiles"
#define LOGFILE MODDIR "/prefetch.log"
#define TRACE_ROOT "/sys/kernel/tracing"
#define INST_NAME "io_prefetch"
#define EVNAME "mm_filemap_add_to_page_cache"
#define PAGE_BYTES 4096UL
#define MAX_PREFETCH_BYTES (64UL << 20)
#define MERGE_GAP 16384UL
#define SQ_BATCH 64
#define FD_CACHE_MAX 128
#define RING_ENTRIES 128
#define COOLDOWN_MS 10000
#define LOG_MAX_BYTES 102400
#define LOG_KEEP_BYTES 51200
#define LEARN_UID_MIN 10000
#define LEARN_COOLDOWN_MS 1800000
#define LEARN_MAX_PROFILES 64
#define LEARN_MIN_BYTES (1UL << 20)
#define LEARN_MIN_EXTENTS 5
#define LEARN_DURATION_MS 4000
#define PM_CAP 32768
#define TS_CAP 65536
#define SCAN_INTERVAL_MS 250
#define LINE_MAX_LEN 16384

struct ring {
	int fd;
	void *sq_base, *cq_base, *sqe_base;
	size_t sq_sz, cq_sz, sqe_sz;
	uint32_t *sq_head, *sq_tail, *sq_mask, *sq_array;
	uint32_t *cq_head, *cq_tail, *cq_mask;
	struct ip_sqe *sqe;
	struct ip_cqe *cqe;
	uint32_t sq_entries;
	uint32_t cq_entries;
};

struct ev {
	int32_t tid;
	uint32_t maj, min;
	uint64_t ino;
	uint64_t ofs;
	uint32_t order;
	uint64_t t_ms;
};

struct pmap {
	uint32_t maj, min;
	uint64_t ino;
	char *path;
};

struct ext {
	uint64_t off, len;
};

struct frec {
	char *path;
	struct ext *e;
	size_t ne, cap;
	uint64_t first_t;
	uint64_t bytes;
};

struct pext {
	uint64_t off, len;
	char *path;
};

struct fdentry {
	char *path;
	int fd;
};

struct cool {
	char *pkg;
	uint64_t last_ms;
};

struct child {
	pid_t pid;
	int is_record;
};

static volatile sig_atomic_t g_stop;
static char g_inst[PATH_MAX];
static struct pmap g_pm[PM_CAP];
static int32_t g_ts[TS_CAP];

static void log_append(const char *fmt, ...);

static void on_sig(int s)
{
	(void)s;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n);
	if (!p) {
		perror("malloc");
		exit(1);
	}
	return p;
}

static void *xrealloc(void *p, size_t n)
{
	void *q = realloc(p, n);
	if (!q) {
		perror("realloc");
		exit(1);
	}
	return q;
}

static char *xstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = xmalloc(n);
	memcpy(p, s, n);
	return p;
}

static int write_str(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		return -1;
	size_t n = strlen(val);
	ssize_t w = write(fd, val, n);
	int saved = errno;
	close(fd);
	if (w != (ssize_t)n) {
		errno = saved;
		return -1;
	}
	return 0;
}

static uint64_t pm_hash(uint32_t maj, uint32_t min, uint64_t ino)
{
	uint64_t h = ino * 0x9E3779B97F4A7C15ULL;
	h ^= ((uint64_t)maj << 32) | min;
	h ^= h >> 29;
	h *= 0xBF58476D1CE4E5B9ULL;
	h ^= h >> 32;
	return h;
}

static void pm_put(uint32_t maj, uint32_t min, uint64_t ino, const char *path)
{
	uint64_t h = pm_hash(maj, min, ino);
	for (uint32_t i = 0; i < PM_CAP; i++) {
		uint32_t k = (uint32_t)((h + i) & (PM_CAP - 1));
		struct pmap *e = &g_pm[k];
		if (!e->path) {
			e->maj = maj;
			e->min = min;
			e->ino = ino;
			e->path = xstrdup(path);
			return;
		}
		if (e->maj == maj && e->min == min && e->ino == ino)
			return;
	}
}

static const char *pm_get(uint32_t maj, uint32_t min, uint64_t ino)
{
	uint64_t h = pm_hash(maj, min, ino);
	for (uint32_t i = 0; i < PM_CAP; i++) {
		uint32_t k = (uint32_t)((h + i) & (PM_CAP - 1));
		struct pmap *e = &g_pm[k];
		if (!e->path)
			return NULL;
		if (e->maj == maj && e->min == min && e->ino == ino)
			return e->path;
	}
	return NULL;
}

static void ts_add(int32_t tid)
{
	if (tid <= 0)
		return;
	uint32_t h = (uint32_t)tid * 2654435761u;
	for (uint32_t i = 0; i < TS_CAP; i++) {
		uint32_t k = (h + i) & (TS_CAP - 1);
		if (g_ts[k] == 0 || g_ts[k] == tid) {
			g_ts[k] = tid;
			return;
		}
	}
}

static int ts_has(int32_t tid)
{
	if (tid <= 0)
		return 0;
	uint32_t h = (uint32_t)tid * 2654435761u;
	for (uint32_t i = 0; i < TS_CAP; i++) {
		uint32_t k = (h + i) & (TS_CAP - 1);
		if (g_ts[k] == 0)
			return 0;
		if (g_ts[k] == tid)
			return 1;
	}
	return 0;
}

static int path_ok(const char *p)
{
	if (!p || p[0] != '/')
		return 0;
	if (strstr(p, " (deleted)"))
		return 0;
	if (!strncmp(p, "/dev/", 5) || !strncmp(p, "/proc/", 6) || !strncmp(p, "/sys/", 5))
		return 0;
	if (strstr(p, "anon_inode") || strstr(p, "memfd:"))
		return 0;
	if (strstr(p, "/dev/") || strstr(p, "/proc/") || strstr(p, "/sys/"))
		return 0;
	return 1;
}

static void parse_maps_line(char *line)
{
	unsigned long start, end, off;
	char perms[8];
	unsigned maj, min;
	unsigned long long ino;
	int n = 0;

	if (sscanf(line, "%lx-%lx %7s %lx %x:%x %llu %n",
		   &start, &end, perms, &off, &maj, &min, &ino, &n) < 7)
		return;
	char *path = line + n;
	char *nl = strchr(path, '\n');
	if (nl)
		*nl = 0;
	if (!path_ok(path))
		return;
	pm_put(maj, min, ino, path);
}

static void scan_pkg(const char *pkg, int *nproc)
{
	DIR *d = opendir("/proc");
	struct dirent *de;
	size_t plen = strlen(pkg);
	char buf[PATH_MAX];

	if (!d)
		return;
	while ((de = readdir(d))) {
		if (de->d_name[0] < '1' || de->d_name[0] > '9')
			continue;
		int pid = atoi(de->d_name);

		snprintf(buf, sizeof buf, "/proc/%d/cmdline", pid);
		int fd = open(buf, O_RDONLY);
		if (fd < 0)
			continue;
		char cb[512];
		ssize_t n = read(fd, cb, sizeof cb - 1);
		close(fd);
		if (n <= 0)
			continue;
		cb[n] = 0;
		if (strncmp(cb, pkg, plen) != 0)
			continue;
		if (cb[plen] != 0 && cb[plen] != ':')
			continue;

		(*nproc)++;
		ts_add(pid);

		snprintf(buf, sizeof buf, "/proc/%d/task", pid);
		DIR *td = opendir(buf);
		if (td) {
			struct dirent *tde;
			while ((tde = readdir(td)))
				if (tde->d_name[0] >= '1' && tde->d_name[0] <= '9')
					ts_add(atoi(tde->d_name));
			closedir(td);
		}

		snprintf(buf, sizeof buf, "/proc/%d/maps", pid);
		FILE *mf = fopen(buf, "r");
		if (mf) {
			char line[PATH_MAX + 256];
			while (fgets(line, sizeof line, mf))
				parse_maps_line(line);
			fclose(mf);
		}

		snprintf(buf, sizeof buf, "/proc/%d/fd", pid);
		DIR *fdd = opendir(buf);
		if (fdd) {
			struct dirent *fde;
			while ((fde = readdir(fdd))) {
				if (fde->d_name[0] < '0' || fde->d_name[0] > '9')
					continue;
				char lp[PATH_MAX], rp[PATH_MAX];
				snprintf(lp, sizeof lp, "/proc/%d/fd/%s", pid, fde->d_name);
				ssize_t l = readlink(lp, rp, sizeof rp - 1);
				if (l <= 0)
					continue;
				rp[l] = 0;
				if (!path_ok(rp))
					continue;
				struct stat st;
				if (stat(lp, &st))
					continue;
				if (!S_ISREG(st.st_mode))
					continue;
				pm_put(major(st.st_dev), minor(st.st_dev), st.st_ino, rp);
			}
			closedir(fdd);
		}
	}
	closedir(d);
}

static void inst_cleanup(void)
{
	char p[PATH_MAX + 64];

	if (!g_inst[0])
		return;
	snprintf(p, sizeof p, "%s/tracing_on", g_inst);
	write_str(p, "0");
	snprintf(p, sizeof p, "%s/events/filemap/%s/enable", g_inst, EVNAME);
	write_str(p, "0");
	rmdir(g_inst);
	g_inst[0] = 0;
}

static int inst_setup(void)
{
	char p[PATH_MAX + 64];

	snprintf(g_inst, sizeof g_inst, "%s/instances/%s", TRACE_ROOT, INST_NAME);
	rmdir(g_inst);
	if (mkdir(g_inst, 0755) && errno != EEXIST) {
		fprintf(stderr, "mkdir %s: %s\n", g_inst, strerror(errno));
		g_inst[0] = 0;
		return -1;
	}
	atexit(inst_cleanup);

	snprintf(p, sizeof p, "%s/buffer_size_kb", g_inst);
	if (write_str(p, "4096"))
		fprintf(stderr, "warn: buffer_size_kb: %s\n", strerror(errno));
	snprintf(p, sizeof p, "%s/events/filemap/%s/enable", g_inst, EVNAME);
	if (write_str(p, "1")) {
		fprintf(stderr, "enable event: %s\n", strerror(errno));
		return -1;
	}
	snprintf(p, sizeof p, "%s/tracing_on", g_inst);
	if (write_str(p, "1")) {
		fprintf(stderr, "tracing_on: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

static int parse_event(const char *line, struct ev *e)
{
	const char *p = strstr(line, EVNAME ":");
	if (!p)
		return 0;
	p += strlen(EVNAME) + 1;

	unsigned maj, min, order;
	unsigned long long ino, pfn, ofs;
	if (sscanf(p, " dev %u:%u ino %llx pfn=0x%llx ofs=%llu order=%u",
		   &maj, &min, &ino, &pfn, &ofs, &order) != 6)
		return 0;

	const char *br = strstr(line, " [");
	int32_t tid = 0;
	if (br) {
		for (const char *q = br; q > line; q--) {
			if (*(q - 1) == '-') {
				if (q[0] >= '0' && q[0] <= '9')
					tid = atoi(q);
				break;
			}
		}
	}
	if (tid <= 0)
		return 0;

	e->tid = tid;
	e->maj = maj;
	e->min = min;
	e->ino = ino;
	e->ofs = ofs;
	e->order = order;
	e->t_ms = now_ms();
	return 1;
}

static int cmp_ev(const void *a, const void *b)
{
	const struct ev *x = a, *y = b;
	if (x->maj != y->maj)
		return x->maj < y->maj ? -1 : 1;
	if (x->min != y->min)
		return x->min < y->min ? -1 : 1;
	if (x->ino != y->ino)
		return x->ino < y->ino ? -1 : 1;
	if (x->ofs != y->ofs)
		return x->ofs < y->ofs ? -1 : 1;
	return 0;
}

static int cmp_ext(const void *a, const void *b)
{
	const struct ext *x = a, *y = b;
	if (x->off != y->off)
		return x->off < y->off ? -1 : 1;
	return 0;
}

static int cmp_frec(const void *a, const void *b)
{
	const struct frec *x = a, *y = b;
	if (x->first_t != y->first_t)
		return x->first_t < y->first_t ? -1 : 1;
	return 0;
}

static void frec_add(struct frec *f, uint64_t off, uint64_t len)
{
	if (f->ne == f->cap) {
		f->cap = f->cap ? f->cap * 2 : 16;
		f->e = xrealloc(f->e, f->cap * sizeof(*f->e));
	}
	f->e[f->ne].off = off;
	f->e[f->ne].len = len;
	f->ne++;
}

static struct frec *frec_find(struct frec *fs, size_t n, const char *path)
{
	for (size_t i = 0; i < n; i++)
		if (!strcmp(fs[i].path, path))
			return &fs[i];
	return NULL;
}

static int cmd_record(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak]\n");
		return 1;
	}
	const char *pkg = argv[1];
	const char *pdir = PROF_DIR;
	uint64_t dur = LEARN_DURATION_MS;
	int discard_weak = 0;

	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--profile-dir") && i + 1 < argc)
			pdir = argv[++i];
		else if (!strcmp(argv[i], "--discard-weak"))
			discard_weak = 1;
		else if (argv[i][0] != '-')
			dur = (uint64_t)strtoull(argv[i], NULL, 10);
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGHUP, on_sig);

	memset(g_pm, 0, sizeof g_pm);
	memset(g_ts, 0, sizeof g_ts);

	if (inst_setup())
		return 1;

	char pipe_path[PATH_MAX + 64];
	snprintf(pipe_path, sizeof pipe_path, "%s/trace_pipe", g_inst);
	int pfd = open(pipe_path, O_RDONLY | O_NONBLOCK);
	if (pfd < 0) {
		fprintf(stderr, "open %s: %s\n", pipe_path, strerror(errno));
		return 1;
	}

	struct ev *evs = NULL;
	size_t nev = 0, cap = 0;
	int nproc = 0;
	uint64_t t0 = now_ms(), last_scan = 0;
	char buf[65536];
	char line[LINE_MAX_LEN];
	size_t llen = 0;

	scan_pkg(pkg, &nproc);
	last_scan = now_ms();

	while (!g_stop) {
		uint64_t el = now_ms() - t0;
		if (el >= dur)
			break;
		if (now_ms() - last_scan >= SCAN_INTERVAL_MS) {
			scan_pkg(pkg, &nproc);
			last_scan = now_ms();
		}

		struct pollfd p = { .fd = pfd, .events = POLLIN };
		int pr = poll(&p, 1, 50);
		if (pr <= 0)
			continue;
		ssize_t n = read(pfd, buf, sizeof buf);
		if (n <= 0) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			break;
		}
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] == '\n') {
				line[llen] = 0;
				struct ev e;
				if (llen && parse_event(line, &e)) {
					if (nev == cap) {
						cap = cap ? cap * 2 : 4096;
						evs = xrealloc(evs, cap * sizeof(*evs));
					}
					evs[nev++] = e;
				}
				llen = 0;
			} else if (llen < sizeof line - 1) {
				line[llen++] = buf[i];
			}
		}
	}

	scan_pkg(pkg, &nproc);
	close(pfd);
	inst_cleanup();

	struct ev *keep = xmalloc((nev ? nev : 1) * sizeof(*keep));
	size_t nkeep = 0;
	for (size_t i = 0; i < nev; i++) {
		if (!ts_has(evs[i].tid))
			continue;
		const char *path = pm_get(evs[i].maj, evs[i].min, evs[i].ino);
		if (!path || !path_ok(path))
			continue;
		keep[nkeep++] = evs[i];
	}

	qsort(keep, nkeep, sizeof(*keep), cmp_ev);

	struct frec *fs = NULL;
	size_t nfs = 0, fcap = 0;
	for (size_t i = 0; i < nkeep;) {
		size_t j = i;
		const char *path = pm_get(keep[i].maj, keep[i].min, keep[i].ino);
		while (j < nkeep && keep[j].maj == keep[i].maj && keep[j].min == keep[i].min &&
		       keep[j].ino == keep[i].ino)
			j++;
		if (path) {
			struct frec *f = frec_find(fs, nfs, path);
			if (!f) {
				if (nfs == fcap) {
					fcap = fcap ? fcap * 2 : 64;
					fs = xrealloc(fs, fcap * sizeof(*fs));
				}
				f = &fs[nfs++];
				memset(f, 0, sizeof *f);
				f->path = xstrdup(path);
				f->first_t = keep[i].t_ms;
			}
			for (size_t k = i; k < j; k++)
				frec_add(f, keep[k].ofs, PAGE_BYTES << keep[k].order);
		}
		i = j;
	}

	size_t next = 0;
	uint64_t total = 0, total_bytes = 0;
	for (size_t i = 0; i < nfs; i++) {
		qsort(fs[i].e, fs[i].ne, sizeof(*fs[i].e), cmp_ext);
		struct ext *m = xmalloc((fs[i].ne ? fs[i].ne : 1) * sizeof(*m));
		size_t nm = 0;
		for (size_t k = 0; k < fs[i].ne; k++) {
			uint64_t o = fs[i].e[k].off, l = fs[i].e[k].len;
			if (nm && o <= m[nm - 1].off + m[nm - 1].len + MERGE_GAP) {
				uint64_t end = m[nm - 1].off + m[nm - 1].len;
				uint64_t nend = o + l;
				if (nend > end)
					m[nm - 1].len = nend - m[nm - 1].off;
			} else {
				m[nm].off = o;
				m[nm].len = l;
				nm++;
			}
		}
		free(fs[i].e);
		fs[i].e = m;
		fs[i].ne = nm;
		fs[i].bytes = 0;
		for (size_t k = 0; k < nm; k++)
			fs[i].bytes += m[k].len;
	}

	qsort(fs, nfs, sizeof(*fs), cmp_frec);

	mkdir(MODDIR, 0755);
	mkdir(pdir, 0755);
	char prof[PATH_MAX];
	snprintf(prof, sizeof prof, "%s/%s.prof", pdir, pkg);

	for (size_t i = 0; i < nfs; i++) {
		for (size_t k = 0; k < fs[i].ne; k++) {
			if (total + fs[i].e[k].len > MAX_PREFETCH_BYTES)
				continue;
			total += fs[i].e[k].len;
			next++;
		}
		total_bytes += fs[i].bytes;
	}

	if (discard_weak && (total < LEARN_MIN_BYTES || next < LEARN_MIN_EXTENTS)) {
		printf("record pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu (%.2f MB) procs=%d discarded=weak\n",
		       pkg, nev, nkeep, nfs, next, (unsigned long long)total,
		       (double)total / 1048576.0, nproc);
		return 0;
	}

	FILE *out = fopen(prof, "w");
	if (!out) {
		fprintf(stderr, "write %s: %s\n", prof, strerror(errno));
		return 1;
	}

	uint64_t written = 0;
	for (size_t i = 0; i < nfs; i++) {
		for (size_t k = 0; k < fs[i].ne; k++) {
			if (written + fs[i].e[k].len > MAX_PREFETCH_BYTES)
				continue;
			fprintf(out, "%llu %llu %s\n",
				(unsigned long long)fs[i].e[k].off,
				(unsigned long long)fs[i].e[k].len,
				fs[i].path);
			written += fs[i].e[k].len;
		}
	}
	fclose(out);

	printf("record pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu (%.2f MB) procs=%d cap64m=%s\n",
	       pkg, nev, nkeep, nfs, next, (unsigned long long)total,
	       (double)total / 1048576.0, nproc, total_bytes > MAX_PREFETCH_BYTES ? "hit" : "no");
	return 0;
}

static int ring_setup(struct ring *r, uint32_t entries)
{
	struct ip_params p;

	memset(&p, 0, sizeof p);
	memset(r, 0, sizeof *r);
	r->fd = (int)syscall(SYS_io_uring_setup, entries, &p);
	if (r->fd < 0)
		return -1;

	r->sq_entries = p.sq_entries;
	r->cq_entries = p.cq_entries;
	r->sq_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
	r->cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct ip_cqe);
	r->sqe_sz = p.sq_entries * sizeof(struct ip_sqe);

	r->sq_base = mmap(NULL, r->sq_sz, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_POPULATE, r->fd, IP_OFF_SQ_RING);
	if (r->sq_base == MAP_FAILED)
		goto fail;
	r->cq_base = mmap(NULL, r->cq_sz, PROT_READ | PROT_WRITE,
			  MAP_SHARED | MAP_POPULATE, r->fd, IP_OFF_CQ_RING);
	if (r->cq_base == MAP_FAILED)
		goto fail;
	r->sqe_base = mmap(NULL, r->sqe_sz, PROT_READ | PROT_WRITE,
			   MAP_SHARED | MAP_POPULATE, r->fd, IP_OFF_SQES);
	if (r->sqe_base == MAP_FAILED)
		goto fail;

	r->sq_head = (uint32_t *)((char *)r->sq_base + p.sq_off.head);
	r->sq_tail = (uint32_t *)((char *)r->sq_base + p.sq_off.tail);
	r->sq_mask = (uint32_t *)((char *)r->sq_base + p.sq_off.ring_mask);
	r->sq_array = (uint32_t *)((char *)r->sq_base + p.sq_off.array);
	r->cq_head = (uint32_t *)((char *)r->cq_base + p.cq_off.head);
	r->cq_tail = (uint32_t *)((char *)r->cq_base + p.cq_off.tail);
	r->cq_mask = (uint32_t *)((char *)r->cq_base + p.cq_off.ring_mask);
	r->sqe = (struct ip_sqe *)r->sqe_base;
	r->cqe = (struct ip_cqe *)((char *)r->cq_base + p.cq_off.cqes);
	return 0;
fail:
	if (r->sqe_base != MAP_FAILED && r->sqe_base)
		munmap(r->sqe_base, r->sqe_sz);
	if (r->cq_base != MAP_FAILED && r->cq_base)
		munmap(r->cq_base, r->cq_sz);
	if (r->sq_base != MAP_FAILED && r->sq_base)
		munmap(r->sq_base, r->sq_sz);
	close(r->fd);
	r->fd = -1;
	return -1;
}

static void ring_free(struct ring *r)
{
	if (r->fd < 0)
		return;
	if (r->sqe_base)
		munmap(r->sqe_base, r->sqe_sz);
	if (r->cq_base)
		munmap(r->cq_base, r->cq_sz);
	if (r->sq_base)
		munmap(r->sq_base, r->sq_sz);
	close(r->fd);
	r->fd = -1;
}

static int ring_submit(struct ring *r, struct ip_sqe *batch, uint32_t n, uint64_t *failed)
{
	if (!n)
		return 0;
	uint32_t tail = *r->sq_tail;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t idx = tail & *r->sq_mask;
		r->sqe[idx] = batch[i];
		r->sq_array[idx] = idx;
		tail++;
	}
	__atomic_store_n(r->sq_tail, tail, __ATOMIC_RELEASE);

	int rc = (int)syscall(SYS_io_uring_enter, r->fd, n, n, IP_ENTER_GETEVENTS, NULL, 0);
	if (rc < 0)
		return -1;

	uint32_t head = __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE);
	uint32_t ctail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	while (head != ctail) {
		struct ip_cqe *c = &r->cqe[head & *r->cq_mask];
		if (c->res < 0)
			(*failed)++;
		head++;
	}
	__atomic_store_n(r->cq_head, head, __ATOMIC_RELEASE);
	return 0;
}

static int fd_get(struct fdentry *cache, int *ncache, const char *path, int *nopens)
{
	for (int i = 0; i < *ncache; i++)
		if (!strcmp(cache[i].path, path))
			return cache[i].fd;

	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	(*nopens)++;
	if (*ncache == FD_CACHE_MAX) {
		close(cache[0].fd);
		free(cache[0].path);
		memmove(&cache[0], &cache[1], sizeof(*cache) * (FD_CACHE_MAX - 1));
		(*ncache)--;
	}
	cache[*ncache].path = xstrdup(path);
	cache[*ncache].fd = fd;
	(*ncache)++;
	return fd;
}

static void fd_free_all(struct fdentry *cache, int *ncache)
{
	for (int i = 0; i < *ncache; i++) {
		close(cache[i].fd);
		free(cache[i].path);
	}
	*ncache = 0;
}

static int cmd_replay(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: io_prefetch replay <pkg>\n");
		return 1;
	}
	const char *pkg = argv[1];
	char prof[PATH_MAX];
	snprintf(prof, sizeof prof, "%s/%s.prof", PROF_DIR, pkg);

	FILE *f = fopen(prof, "r");
	if (!f) {
		fprintf(stderr, "no profile %s: %s\n", prof, strerror(errno));
		return 1;
	}

	struct pext *pe = NULL;
	size_t npe = 0, cap = 0;
	char line[PATH_MAX + 128];
	while (fgets(line, sizeof line, f)) {
		unsigned long long off;
		unsigned long len;
		char path[PATH_MAX];
		if (sscanf(line, "%llu %lu %4095[^\n]", &off, &len, path) != 3)
			continue;
		if (npe == cap) {
			cap = cap ? cap * 2 : 256;
			pe = xrealloc(pe, cap * sizeof(*pe));
		}
		pe[npe].off = off;
		pe[npe].len = len;
		pe[npe].path = xstrdup(path);
		npe++;
	}
	fclose(f);

	if (!npe) {
		fprintf(stderr, "empty profile %s\n", prof);
		return 1;
	}

	uint64_t total = 0;
	for (size_t i = 0; i < npe; i++)
		total += pe[i].len;

	char **up = NULL;
	size_t nup = 0, ucap = 0;
	for (size_t i = 0; i < npe; i++) {
		int seen = 0;
		for (size_t k = 0; k < nup; k++)
			if (!strcmp(up[k], pe[i].path)) {
				seen = 1;
				break;
			}
		if (seen)
			continue;
		if (nup == ucap) {
			ucap = ucap ? ucap * 2 : 128;
			up = xrealloc(up, ucap * sizeof(*up));
		}
		up[nup++] = pe[i].path;
	}

	struct ring r;
	int use_uring = (ring_setup(&r, RING_ENTRIES) == 0);
	const char *mode = use_uring ? "io_uring" : "fallback";

	struct fdentry cache[FD_CACHE_MAX];
	int ncache = 0, nopens = 0;
	uint64_t failed = 0, open_fail = 0;
	struct ip_sqe batch[SQ_BATCH];
	uint32_t nb = 0;
	uint64_t t0 = now_ms();

	for (size_t i = 0; i < nup; i++)
		if (fd_get(cache, &ncache, up[i], &nopens) < 0)
			open_fail++;

	for (size_t i = 0; i < npe; i++) {
		int fd = fd_get(cache, &ncache, pe[i].path, &nopens);
		if (fd < 0)
			continue;
		uint64_t off = pe[i].off, len = pe[i].len;
		struct stat st;
		if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
			uint64_t size = (uint64_t)st.st_size;
			if (off >= size)
				continue;
			if (off + len > size)
				len = size - off;
		}
		if (use_uring) {
			struct ip_sqe *s = &batch[nb++];
			memset(s, 0, sizeof *s);
			s->opcode = IP_OP_FADVISE;
			s->fd = fd;
			s->off = off;
			s->len = (uint32_t)len;
			s->op_flags = POSIX_FADV_WILLNEED;
			s->user_data = i;
			if (nb == SQ_BATCH) {
				ring_submit(&r, batch, nb, &failed);
				nb = 0;
			}
		} else {
			if (posix_fadvise(fd, (off_t)off, (off_t)len,
					  POSIX_FADV_WILLNEED)) {
				if (readahead(fd, (off_t)off, (size_t)len) < 0)
					failed++;
			}
		}
	}
	if (use_uring && nb)
		ring_submit(&r, batch, nb, &failed);

	uint64_t el = now_ms() - t0;
	fd_free_all(cache, &ncache);
	if (use_uring)
		ring_free(&r);

	printf("replay pkg=%s mode=%s files=%d unique_files=%zu extents=%zu bytes=%llu (%.2f MB) elapsed_ms=%llu failed_sqe=%llu open_fail=%llu\n",
	       pkg, mode, nopens, nup, npe, (unsigned long long)total,
	       (double)total / 1048576.0, (unsigned long long)el,
	       (unsigned long long)failed, (unsigned long long)open_fail);

	if (nup >= 4 && open_fail * 2 > (uint64_t)nup) {
		if (!unlink(prof))
			log_append("stale profile removed pkg=%s (open_fail=%llu/%zu)",
				   pkg, (unsigned long long)open_fail, nup);
		else
			log_append("stale profile unlink failed pkg=%s: %s", pkg, strerror(errno));
	}
	free(up);
	return 0;
}

static int cmd_confirm(void)
{
	struct ring r;
	int ok = (ring_setup(&r, RING_ENTRIES) == 0);
	if (!ok) {
		printf("confirm mode=fallback io_uring_setup_failed=%s\n", strerror(errno));
		return 1;
	}

	int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		printf("confirm mode=fallback open_failed=%s\n", strerror(errno));
		ring_free(&r);
		return 1;
	}

	struct ip_sqe s;
	memset(&s, 0, sizeof s);
	s.opcode = IP_OP_FADVISE;
	s.fd = fd;
	s.off = 0;
	s.len = 4096;
	s.op_flags = POSIX_FADV_WILLNEED;
	s.user_data = 1;

	uint64_t failed = 0;
	uint64_t t0 = now_ms();
	int rc = ring_submit(&r, &s, 1, &failed);
	uint64_t el = now_ms() - t0;
	close(fd);
	ring_free(&r);

	printf("confirm mode=io_uring ring_entries=%u sqe_rc=%d failed=%llu elapsed_ms=%llu\n",
	       RING_ENTRIES, rc, (unsigned long long)failed, (unsigned long long)el);
	return (rc == 0 && failed == 0) ? 0 : 1;
}

static void log_roll(void)
{
	struct stat st;
	if (stat(LOGFILE, &st) || st.st_size <= LOG_MAX_BYTES)
		return;
	int fd = open(LOGFILE, O_RDONLY);
	if (fd < 0)
		return;
	off_t skip = st.st_size - LOG_KEEP_BYTES;
	if (skip < 0)
		skip = 0;
	if (lseek(fd, skip, SEEK_SET) < 0) {
		close(fd);
		return;
	}
	char *buf = xmalloc(LOG_KEEP_BYTES + 1);
	ssize_t n = read(fd, buf, LOG_KEEP_BYTES);
	close(fd);
	if (n <= 0) {
		free(buf);
		return;
	}
	buf[n] = 0;
	char *nl = strchr(buf, '\n');
	if (nl)
		memmove(buf, nl + 1, strlen(nl + 1) + 1);
	int ofd = open(LOGFILE, O_WRONLY | O_TRUNC | O_CREAT, 0644);
	if (ofd >= 0) {
		ssize_t w = write(ofd, buf, strlen(buf));
		(void)w;
		close(ofd);
	}
	free(buf);
}

static void log_append(const char *fmt, ...)
{
	log_roll();
	FILE *f = fopen(LOGFILE, "a");
	if (!f)
		return;
	time_t t = time(NULL);
	struct tm tm;
	localtime_r(&t, &tm);
	fprintf(f, "[%02d-%02d %02d:%02d:%02d] ", tm.tm_mon + 1, tm.tm_mday,
		tm.tm_hour, tm.tm_min, tm.tm_sec);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

static int prof_exists(const char *dir, const char *proc, char *out, size_t outsz)
{
	char p[PATH_MAX];

	snprintf(p, sizeof p, "%s/%s.prof", dir, proc);
	if (!access(p, R_OK)) {
		snprintf(out, outsz, "%s", proc);
		return 1;
	}
	const char *colon = strchr(proc, ':');
	if (colon) {
		size_t base = (size_t)(colon - proc);
		if (base < sizeof p - 64) {
			char b[PATH_MAX];
			memcpy(b, proc, base);
			b[base] = 0;
			snprintf(p, sizeof p, "%s/%s.prof", dir, b);
			if (!access(p, R_OK)) {
				snprintf(out, outsz, "%s", b);
				return 1;
			}
		}
	}
	return 0;
}

static int count_profiles(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t l = strlen(de->d_name);
		if (l > 5 && !strcmp(de->d_name + l - 5, ".prof"))
			n++;
	}
	closedir(d);
	return n;
}

static uint64_t *cool_slot(struct cool **cs, size_t *ncs, size_t *ccap, const char *pkg)
{
	for (size_t i = 0; i < *ncs; i++)
		if (!strcmp((*cs)[i].pkg, pkg))
			return &(*cs)[i].last_ms;
	if (*ncs == *ccap) {
		*ccap = *ccap ? *ccap * 2 : 32;
		*cs = xrealloc(*cs, *ccap * sizeof(**cs));
	}
	(*cs)[*ncs].pkg = xstrdup(pkg);
	(*cs)[*ncs].last_ms = 0;
	(*ncs)++;
	return &(*cs)[*ncs - 1].last_ms;
}

static void kid_add(struct child **kids, size_t *nk, size_t *kcap, pid_t pid, int is_record)
{
	if (*nk == *kcap) {
		*kcap = *kcap ? *kcap * 2 : 16;
		*kids = xrealloc(*kids, *kcap * sizeof(**kids));
	}
	(*kids)[*nk].pid = pid;
	(*kids)[*nk].is_record = is_record;
	(*nk)++;
}

static pid_t reap_kids(struct child *kids, size_t *nk, pid_t record_child)
{
	pid_t alive_record = record_child;

	for (size_t i = 0; i < *nk;) {
		int st;
		pid_t r = waitpid(kids[i].pid, &st, WNOHANG);
		if (r == kids[i].pid || (r < 0 && errno == ECHILD)) {
			if (kids[i].pid == alive_record)
				alive_record = 0;
			kids[i] = kids[--(*nk)];
			continue;
		}
		i++;
	}
	return alive_record;
}

static int cmd_daemon(int argc, char **argv)
{
	const char *pdir = PROF_DIR;
	int auto_learn = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--profile-dir") && i + 1 < argc)
			pdir = argv[++i];
		else if (!strcmp(argv[i], "--auto-learn"))
			auto_learn = 1;
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGHUP, on_sig);
	signal(SIGCHLD, SIG_DFL);

	char self[PATH_MAX];
	ssize_t l = readlink("/proc/self/exe", self, sizeof self - 1);
	if (l <= 0) {
		fprintf(stderr, "readlink /proc/self/exe: %s\n", strerror(errno));
		return 1;
	}
	self[l] = 0;

	FILE *fp = popen("logcat -b events -T 1 -v brief", "r");
	if (!fp) {
		fprintf(stderr, "popen logcat: %s\n", strerror(errno));
		return 1;
	}

	struct cool *cs = NULL, *ls = NULL;
	size_t ncs = 0, ccap = 0, nls = 0, lcap = 0;
	struct child *kids = NULL;
	size_t nk = 0, kcap = 0;
	pid_t record_child = 0;
	char line[8192];

	log_append("daemon start profile_dir=%s auto_learn=%d", pdir, auto_learn);

	while (!g_stop && fgets(line, sizeof line, fp)) {
		record_child = reap_kids(kids, &nk, record_child);

		char *p = strstr(line, "am_proc_start");
		if (!p)
			continue;
		char *lb = strchr(p, '[');
		char *rb = strrchr(p, ']');
		if (!lb || !rb || rb < lb)
			continue;
		*rb = 0;

		char *tok[8];
		int nt = 0;
		char *save = NULL;
		for (char *t = strtok_r(lb + 1, ",", &save); t && nt < 8;
		     t = strtok_r(NULL, ",", &save))
			tok[nt++] = t;
		if (nt < 4)
			continue;
		char *proc = tok[3];
		if (!*proc)
			continue;

		char base[PATH_MAX];
		if (prof_exists(pdir, proc, base, sizeof base)) {
			uint64_t now = now_ms();
			uint64_t *slot = cool_slot(&cs, &ncs, &ccap, base);
			if (*slot && now - *slot < COOLDOWN_MS) {
				*slot = now;
				continue;
			}
			*slot = now;

			pid_t pid = fork();
			if (pid == 0) {
				int fd = open(LOGFILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
				if (fd >= 0) {
					dup2(fd, 1);
					dup2(fd, 2);
					close(fd);
				}
				execl(self, self, "replay", base, (char *)NULL);
				_exit(127);
			}
			if (pid > 0)
				kid_add(&kids, &nk, &kcap, pid, 0);
			log_append("am_proc_start proc=%s base=%s replay_pid=%d", proc, base, (int)pid);
			continue;
		}

		if (!auto_learn)
			continue;
		if (nt < 5)
			continue;
		long uid = strtol(tok[2], NULL, 10);
		const char *htype = tok[4];
		if (uid < LEARN_UID_MIN)
			continue;
		if (!strstr(htype, "activity"))
			continue;
		if (strchr(proc, ':'))
			continue;

		if (record_child) {
			int st;
			pid_t r = waitpid(record_child, &st, WNOHANG);
			if (r == record_child || (r < 0 && errno == ECHILD))
				record_child = 0;
			else
				continue;
		}
		if (count_profiles(pdir) >= LEARN_MAX_PROFILES)
			continue;

		uint64_t now = now_ms();
		uint64_t *lslot = cool_slot(&ls, &nls, &lcap, proc);
		if (*lslot && now - *lslot < LEARN_COOLDOWN_MS)
			continue;
		*lslot = now;

		pid_t pid = fork();
		if (pid == 0) {
			int fd = open(LOGFILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				close(fd);
			}
			char dur[32];
			snprintf(dur, sizeof dur, "%d", LEARN_DURATION_MS);
			execl(self, self, "record", proc, dur, "--profile-dir", pdir,
			      "--discard-weak", (char *)NULL);
			_exit(127);
		}
		if (pid > 0) {
			record_child = pid;
			kid_add(&kids, &nk, &kcap, pid, 1);
		}
		log_append("auto-learn proc=%s uid=%ld hosting=%s record_pid=%d", proc, uid, htype, (int)pid);
	}

	pclose(fp);
	while (nk) {
		int st;
		pid_t r = waitpid(kids[0].pid, &st, WNOHANG);
		if (r == kids[0].pid || (r < 0 && errno == ECHILD))
			kids[0] = kids[--nk];
		else
			break;
	}
	log_append("daemon stop");
	return 0;
}

static void usage(void)
{
	printf("io_prefetch - cold-start I/O record + io_uring prefetch engine\n"
	       "usage:\n"
	       "  io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak]\n"
	       "  io_prefetch replay <pkg>                 replay <pkg>.prof via io_uring fadvise\n"
	       "  io_prefetch daemon [--profile-dir <d>] [--auto-learn]\n"
	       "                                             watch am_proc_start, auto-replay known\n"
	       "                                             profiles, auto-record new user apps\n"
	       "  io_prefetch confirm                      io_uring self check\n"
	       "  io_prefetch --help                       this text\n"
	       "auto-learn: uid>=%d, hostingType contains activity, no ':' in process name,\n"
	       "            single record child, <%d profiles, %d s per-package cooldown,\n"
	       "            discard profiles under %lu MiB or %d extents\n"
	       "paths: profiles=%s log=%s\n",
	       LEARN_UID_MIN, LEARN_MAX_PROFILES, LEARN_COOLDOWN_MS / 1000,
	       LEARN_MIN_BYTES >> 20, LEARN_MIN_EXTENTS, PROF_DIR, LOGFILE);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}
	if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "help")) {
		usage();
		return 0;
	}
	if (!strcmp(argv[1], "record"))
		return cmd_record(argc - 1, argv + 1);
	if (!strcmp(argv[1], "replay"))
		return cmd_replay(argc - 1, argv + 1);
	if (!strcmp(argv[1], "daemon"))
		return cmd_daemon(argc - 1, argv + 1);
	if (!strcmp(argv[1], "confirm"))
		return cmd_confirm();
	usage();
	return 1;
}
