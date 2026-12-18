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
#include <ctype.h>
#include <malloc.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <linux/bpf.h>
#include <linux/perf_event.h>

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
#ifndef SYS_bpf
#define SYS_bpf 280
#endif
#ifndef SYS_perf_event_open
#define SYS_perf_event_open 241
#endif

/* Minimal BPF instruction builders (pure UAPI, zero libbpf dependency) */
#define BPF_RAW_INSN(CODE, DST, SRC, OFF, IMM) \
	((struct bpf_insn){ .code = (CODE), .dst_reg = (DST), .src_reg = (SRC), .off = (OFF), .imm = (IMM) })
#define BPF_MOV64_REG(DST, SRC) \
	BPF_RAW_INSN(BPF_ALU64 | BPF_MOV | BPF_X, DST, SRC, 0, 0)
#define BPF_MOV32_REG(DST, SRC) \
	BPF_RAW_INSN(BPF_ALU | BPF_MOV | BPF_X, DST, SRC, 0, 0)
#define BPF_MOV64_IMM(DST, IMM) \
	BPF_RAW_INSN(BPF_ALU64 | BPF_MOV | BPF_K, DST, 0, 0, IMM)
#define BPF_ALU64_IMM(OP, DST, IMM) \
	BPF_RAW_INSN(BPF_ALU64 | BPF_OP(OP) | BPF_K, DST, 0, 0, IMM)
#define BPF_LDX_MEM(SIZE, DST, SRC, OFF) \
	BPF_RAW_INSN(BPF_LDX | BPF_SIZE(SIZE) | BPF_MEM, DST, SRC, OFF, 0)
#define BPF_STX_MEM(SIZE, DST, SRC, OFF) \
	BPF_RAW_INSN(BPF_STX | BPF_SIZE(SIZE) | BPF_MEM, DST, SRC, OFF, 0)
#define BPF_ST_MEM(SIZE, DST, OFF, IMM) \
	BPF_RAW_INSN(BPF_ST | BPF_SIZE(SIZE) | BPF_MEM, DST, 0, OFF, IMM)
#define BPF_JMP_IMM(OP, DST, IMM, OFF) \
	BPF_RAW_INSN(BPF_JMP | BPF_OP(OP) | BPF_K, DST, 0, OFF, IMM)
#define BPF_JMP32_IMM(OP, DST, IMM, OFF) \
	BPF_RAW_INSN(BPF_JMP32 | BPF_OP(OP) | BPF_K, DST, 0, OFF, IMM)
#define BPF_JMP_REG(OP, DST, SRC, OFF) \
	BPF_RAW_INSN(BPF_JMP | BPF_OP(OP) | BPF_X, DST, SRC, OFF, 0)
#define BPF_EMIT_CALL(FUNC) \
	BPF_RAW_INSN(BPF_JMP | BPF_CALL, 0, 0, 0, (FUNC))
#define BPF_EXIT_INSN() \
	BPF_RAW_INSN(BPF_JMP | BPF_EXIT, 0, 0, 0, 0)
#define BPF_LD_MAP_FD(DST, FD) \
	BPF_RAW_INSN(BPF_LD | BPF_DW | BPF_IMM, DST, BPF_PSEUDO_MAP_FD, 0, (int32_t)(FD)), \
	BPF_RAW_INSN(0, 0, 0, 0, 0)

#define EBPF_RB_SIZE (64UL << 10)
#define EBPF_REC_RB_SIZE (256UL << 10)
#define EBPF_RB_HDR_SZ 8UL
#define EBPF_RB_BUSY_BIT (1U << 31)
#define EBPF_RB_DISCARD_BIT (1U << 30)
#define EBPF_MAX_CPUS 64
#define WATCH_TGID_MAX 32

struct ebpf_ev {
	uint32_t pid;
	uint32_t uid;
	char comm[16];
};

_Static_assert(sizeof(struct ebpf_ev) == 24, "ebpf_ev layout");

/* filemap:mm_filemap_add_to_page_cache record event (32 bytes, 6.18 arm64) */
struct ebpf_rec_ev {
	uint32_t tgid;
	uint32_t s_dev;
	uint64_t ino;
	uint64_t index;
	uint8_t order;
	uint8_t pad[7];
};

_Static_assert(sizeof(struct ebpf_rec_ev) == 32, "ebpf_rec_ev layout");

struct ebpf_trigger {
	int rb_fd;
	int prog_fd;
	int pe_fd;
	int tp_id;
	size_t page_sz;
	size_t rb_mask;
	void *cons_map;
	void *prod_map;
	unsigned long *cons_pos;
	unsigned long *prod_pos;
	const uint8_t *data;
};

struct ebpf_rec {
	int watch_fd;
	int rb_fd;
	int prog_fd;
	int pe_fd;
	int tp_id;
	size_t page_sz;
	size_t rb_size;
	size_t rb_mask;
	void *cons_map;
	void *prod_map;
	unsigned long *cons_pos;
	unsigned long *prod_pos;
	const uint8_t *data;
};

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
#define FD_CACHE_MAX 256
#define RING_ENTRIES 128
#define COOLDOWN_MS 10000
#define LOG_MAX_BYTES 102400
#define LOG_KEEP_BYTES 51200
#define LEARN_UID_MIN 10000
#define LEARN_COOLDOWN_MS 1800000
#define LEARN_MAX_PROFILES 128
#define LEARN_MIN_BYTES (1UL << 20)
#define LEARN_MIN_EXTENTS 5
#define LEARN_DURATION_MS 4000
#define PM_CAP 32768
#define TS_CAP 65536
#define SCAN_INTERVAL_MS 250
#define LINE_MAX_LEN 16384
#define PRE_CONFIRM_MS 2500
#define REC_SLOTS 8
#define SLOT_MAX_EVENTS 65536
#define REFINE_INTERVAL_S 3600

_Static_assert(WATCH_TGID_MAX >= REC_SLOTS, "watch_tgid must cover all rec slots");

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
	uint64_t first_t;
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
	uint32_t hits;
	uint64_t first_t;
	char *path;
};

struct prof {
	struct pext *e;
	size_t n, cap;
	int runs;
	uint64_t updated;
};

struct fdentry {
	char *path;
	int fd;
	uint64_t size;
};

struct psi_state {
	double mem10, io10;
	long avail_mb;
	int mem_ok, io_ok, avail_ok;
};

struct recslot {
	int used;
	int confirmed;
	int refine;
	uint32_t tgid;
	char proc[PATH_MAX];
	char base[PATH_MAX];
	char comm[17];
	uint64_t start_ms;
	uint64_t confirm_deadline_ms;
	uint64_t end_ms;
	uint64_t last_scan_ms;
	struct ev *evs;
	size_t nev, cap;
	uint64_t dropped;
	int overflow_logged;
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
static struct pmap g_pm[PM_CAP] __attribute__((aligned(4096)));
static int32_t g_ts[TS_CAP] __attribute__((aligned(4096)));

static void log_append(const char *fmt, ...);
static int prof_exists(const char *dir, const char *proc, char *out, size_t outsz);
static int count_profiles(const char *dir);
static void scan_pid_paths(int pid);
static int ebpf_rec_open(struct ebpf_rec *er, char *errbuf, size_t errsz);
static void ebpf_rec_close(struct ebpf_rec *er);
static int ebpf_rec_watch(struct ebpf_rec *er, uint32_t tgid, uint32_t flags);
static void ebpf_rec_unwatch(struct ebpf_rec *er, uint32_t tgid);
static void ebpf_rec_drain(struct ebpf_rec *er,
			   void (*cb)(const struct ebpf_rec_ev *, void *), void *ctx);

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

static void pm_clear(void)
{
	for (uint32_t i = 0; i < PM_CAP; i++) {
		if (g_pm[i].path)
			free(g_pm[i].path);
	}
	memset(g_pm, 0, sizeof g_pm);
	madvise(g_pm, sizeof g_pm, MADV_DONTNEED);
}

static void ts_clear(void)
{
	memset(g_ts, 0, sizeof g_ts);
	madvise(g_ts, sizeof g_ts, MADV_DONTNEED);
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

static void scan_pid_paths(int pid)
{
	char buf[PATH_MAX];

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

static void scan_pkg(const char *pkg, int *nproc, struct ebpf_rec *er)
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
		int fd = open(buf, O_RDONLY | O_CLOEXEC);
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

		scan_pid_paths(pid);
		if (er)
			ebpf_rec_watch(er, (uint32_t)pid, 0);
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

static void frec_add(struct frec *f, uint64_t off, uint64_t len, uint64_t first_t)
{
	if (f->ne == f->cap) {
		f->cap = f->cap ? f->cap * 2 : 16;
		f->e = xrealloc(f->e, f->cap * sizeof(*f->e));
	}
	f->e[f->ne].off = off;
	f->e[f->ne].len = len;
	f->e[f->ne].first_t = first_t;
	f->ne++;
}

static struct frec *frec_find(struct frec *fs, size_t n, const char *path)
{
	for (size_t i = 0; i < n; i++)
		if (!strcmp(fs[i].path, path))
			return &fs[i];
	return NULL;
}

/* ---------- v2: PSI sampling ---------- */
static int psi_parse_avg10(const char *path, double *out)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	char line[256];
	int ok = -1;
	while (fgets(line, sizeof line, f)) {
		char *some = strstr(line, "some ");
		char *p = some ? strstr(some, "avg10=") : NULL;
		if (p && sscanf(p + 6, "%lf", out) == 1) {
			ok = 0;
			break;
		}
	}
	fclose(f);
	return ok;
}

static int psi_memavail_mb(long *out)
{
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f)
		return -1;
	char line[256];
	int ok = -1;
	while (fgets(line, sizeof line, f)) {
		long kb;
		if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1) {
			*out = kb / 1024;
			ok = 0;
			break;
		}
	}
	fclose(f);
	return ok;
}

static int psi_read_state(struct psi_state *ps)
{
	memset(ps, 0, sizeof *ps);
	ps->mem_ok = psi_parse_avg10("/proc/pressure/memory", &ps->mem10) == 0;
	ps->io_ok = psi_parse_avg10("/proc/pressure/io", &ps->io10) == 0;
	ps->avail_ok = psi_memavail_mb(&ps->avail_mb) == 0;
	return (ps->mem_ok && ps->io_ok && ps->avail_ok) ? 0 : -1;
}

/* ---------- v2: profile containers, atomic write, fusion, LRU ---------- */
static void prof_free(struct prof *p)
{
	for (size_t i = 0; i < p->n; i++)
		free(p->e[i].path);
	free(p->e);
	memset(p, 0, sizeof *p);
}

static void prof_add(struct prof *p, uint64_t off, uint64_t len, uint32_t hits,
		     uint64_t first_t, const char *path)
{
	if (p->n == p->cap) {
		p->cap = p->cap ? p->cap * 2 : 256;
		p->e = xrealloc(p->e, p->cap * sizeof(*p->e));
	}
	struct pext *e = &p->e[p->n++];
	memset(e, 0, sizeof *e);
	e->off = off;
	e->len = len;
	e->hits = hits ? hits : 1;
	e->first_t = first_t;
	e->path = xstrdup(path);
}

static int cmp_pext_priority(const void *a, const void *b)
{
	const struct pext *x = a, *y = b;
	if (x->hits != y->hits)
		return x->hits > y->hits ? -1 : 1;
	if (x->first_t != y->first_t)
		return x->first_t < y->first_t ? -1 : 1;
	int c = strcmp(x->path, y->path);
	if (c)
		return c;
	if (x->off != y->off)
		return x->off < y->off ? -1 : 1;
	return 0;
}

/* v1: <off> <len> <path> (hits=1, runs=1); v2: header + <off> <len> <hits> <path> */
static int prof_load_file(const char *path, struct prof *p)
{
	memset(p, 0, sizeof *p);
	p->runs = 1;
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	char line[PATH_MAX + 256];
	int seq = 0;
	while (fgets(line, sizeof line, f)) {
		if (line[0] == '#') {
			char *r = strstr(line, "runs=");
			char *u = strstr(line, "updated=");
			if (r)
				p->runs = atoi(r + 5);
			if (u)
				p->updated = strtoull(u + 8, NULL, 10);
			if (p->runs < 1)
				p->runs = 1;
			continue;
		}
		char *s = line;
		while (*s == ' ' || *s == '\t')
			s++;
		if (!*s || *s == '\n')
			continue;
		char *end;
		unsigned long long off = strtoull(s, &end, 10);
		if (end == s)
			continue;
		s = end;
		while (*s == ' ' || *s == '\t')
			s++;
		unsigned long long len = strtoull(s, &end, 10);
		if (end == s)
			continue;
		s = end;
		while (*s == ' ' || *s == '\t')
			s++;
		unsigned long long hits = 1;
		if (*s >= '0' && *s <= '9') {
			char *e2;
			unsigned long long hv = strtoull(s, &e2, 10);
			if (e2 != s && (*e2 == ' ' || *e2 == '\t')) {
				hits = hv;
				s = e2;
				while (*s == ' ' || *s == '\t')
					s++;
			}
		}
		if (*s != '/')
			continue;
		size_t pl = strlen(s);
		while (pl && (s[pl - 1] == '\n' || s[pl - 1] == '\r' || s[pl - 1] == ' ' || s[pl - 1] == '\t'))
			s[--pl] = 0;
		if (!pl)
			continue;
		prof_add(p, off, len, hits > UINT32_MAX ? UINT32_MAX : (uint32_t)hits,
			 (uint64_t)seq++, s);
	}
	fclose(f);
	return 0;
}

static int prof_write_atomic(const char *pdir, const char *pkg, struct prof *p,
			     uint64_t *out_bytes, size_t *out_n)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s.prof", pdir, pkg);
	snprintf(tmp, sizeof tmp, "%s/.%s.prof.tmp.%d", pdir, pkg, (int)getpid());
	qsort(p->e, p->n, sizeof(*p->e), cmp_pext_priority);
	FILE *out = fopen(tmp, "w");
	if (!out)
		return -1;
	fprintf(out, "# iopref_v2 runs=%d updated=%llu\n", p->runs,
		(unsigned long long)p->updated);
	uint64_t total = 0;
	size_t count = 0;
	for (size_t i = 0; i < p->n; i++) {
		if (total + p->e[i].len > MAX_PREFETCH_BYTES)
			continue;
		fprintf(out, "%llu %llu %u %s\n",
			(unsigned long long)p->e[i].off,
			(unsigned long long)p->e[i].len, p->e[i].hits, p->e[i].path);
		total += p->e[i].len;
		count++;
	}
	if (fflush(out) || fsync(fileno(out))) {
		int saved = errno;
		fclose(out);
		unlink(tmp);
		errno = saved;
		return -1;
	}
	if (fclose(out)) {
		int saved = errno;
		unlink(tmp);
		errno = saved;
		return -1;
	}
	if (rename(tmp, path)) {
		int saved = errno;
		unlink(tmp);
		errno = saved;
		return -1;
	}
	if (out_bytes)
		*out_bytes = total;
	if (out_n)
		*out_n = count;
	return 0;
}

static int prof_evict_lru(const char *dir, const char *exclude_pkg)
{
	DIR *d = opendir(dir);
	if (!d)
		return 0;
	struct dirent *de;
	char best[PATH_MAX] = "", best_pkg[PATH_MAX] = "";
	int have = 0;
	struct stat best_st;
	memset(&best_st, 0, sizeof best_st);
	while ((de = readdir(d))) {
		size_t nl = strlen(de->d_name);
		if (nl <= 5 || strcmp(de->d_name + nl - 5, ".prof"))
			continue;
		size_t pl = nl - 5;
		if (pl >= sizeof best_pkg)
			continue;
		char pkg[PATH_MAX];
		memcpy(pkg, de->d_name, pl);
		pkg[pl] = 0;
		if (exclude_pkg && !strcmp(pkg, exclude_pkg))
			continue;
		char path[PATH_MAX];
		snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
		struct stat st;
		if (stat(path, &st))
			continue;
		if (!have || st.st_mtime < best_st.st_mtime ||
		    (st.st_mtime == best_st.st_mtime && strcmp(pkg, best_pkg) < 0)) {
			have = 1;
			best_st = st;
			snprintf(best, sizeof best, "%s", path);
			snprintf(best_pkg, sizeof best_pkg, "%s", pkg);
		}
	}
	closedir(d);
	if (!have)
		return 0;
	if (!unlink(best)) {
		log_append("lru evicted pkg=%s", best_pkg);
		return 1;
	}
	log_append("lru evict failed pkg=%s: %s", best_pkg, strerror(errno));
	return 0;
}

static int cmp_pext_path_off(const void *a, const void *b)
{
	const struct pext *x = a, *y = b;
	int c = strcmp(x->path, y->path);
	if (c)
		return c;
	if (x->off != y->off)
		return x->off < y->off ? -1 : 1;
	if (x->len != y->len)
		return x->len < y->len ? -1 : 1;
	return 0;
}

static void prof_merge_overlaps(struct prof *p)
{
	if (p->n > 1)
		qsort(p->e, p->n, sizeof(*p->e), cmp_pext_path_off);
	size_t w = 0;
	for (size_t i = 0; i < p->n; i++) {
		struct pext *cur = &p->e[i];
		if (w > 0) {
			struct pext *prev = &p->e[w - 1];
			if (!strcmp(prev->path, cur->path) &&
			    cur->off <= prev->off + prev->len + MERGE_GAP) {
				uint64_t pend = prev->off + prev->len;
				uint64_t cend = cur->off + cur->len;
				if (cend > pend)
					prev->len = cend - prev->off;
				if (cur->hits > prev->hits)
					prev->hits = cur->hits;
				if (cur->first_t < prev->first_t)
					prev->first_t = cur->first_t;
				free(cur->path);
				continue;
			}
		}
		if (w != i)
			p->e[w] = *cur;
		w++;
	}
	p->n = w;
	for (size_t i = 0; i < p->n; i++) {
		if (p->e[i].hits < 1)
			p->e[i].hits = 1;
		if (p->e[i].hits > (uint32_t)p->runs)
			p->e[i].hits = (uint32_t)p->runs;
	}
}

static void prof_fuse(struct prof *old, const struct prof *np)
{
	for (size_t i = 0; i < np->n; i++) {
		const struct pext *n = &np->e[i];
		int matched = 0;
		for (size_t j = 0; j < old->n; j++) {
			struct pext *o = &old->e[j];
			if (strcmp(o->path, n->path))
				continue;
			uint64_t os = o->off, oe = os + o->len;
			uint64_t ns = n->off, ne = ns + n->len;
			if (os < ne && ns < oe) {
				matched = 1;
				o->hits += n->hits ? n->hits : 1;
				uint64_t s = os < ns ? os : ns;
				uint64_t e = oe > ne ? oe : ne;
				o->off = s;
				o->len = e - s;
				if (n->first_t < o->first_t)
					o->first_t = n->first_t;
			}
		}
		if (!matched)
			prof_add(old, n->off, n->len, n->hits ? n->hits : 1,
				 n->first_t, n->path);
	}
	old->runs += 1;
	old->updated = (uint64_t)time(NULL);
	prof_merge_overlaps(old);
	if (old->runs >= 3) {
		uint64_t keep_bytes = 0;
		for (size_t i = 0; i < old->n; i++)
			if (old->e[i].hits > 1)
				keep_bytes += old->e[i].len;
		if (keep_bytes >= LEARN_MIN_BYTES) {
			size_t w = 0;
			for (size_t i = 0; i < old->n; i++) {
				if (old->e[i].hits <= 1) {
					free(old->e[i].path);
					continue;
				}
				if (w != i)
					old->e[w] = old->e[i];
				w++;
			}
			old->n = w;
		}
	}
}

static int profile_finalize(const char *pdir, const char *pkg, struct prof *np,
			    int *out_runs)
{
	mkdir(MODDIR, 0755);
	mkdir(pdir, 0755);
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s.prof", pdir, pkg);
	struct stat st;
	int existed = (stat(path, &st) == 0);
	struct prof old;
	int have_old = 0;
	if (existed && prof_load_file(path, &old) == 0 && old.n > 0)
		have_old = 1;
	else if (have_old)
		prof_free(&old);
	struct prof final;
	memset(&final, 0, sizeof final);
	if (have_old && old.runs < 4) {
		prof_fuse(&old, np);
		final = old;
		memset(&old, 0, sizeof old);
	} else {
		if (have_old)
			prof_free(&old);
		final = *np;
		memset(np, 0, sizeof *np);
		final.runs = 1;
		final.updated = (uint64_t)time(NULL);
	}
	if (!existed) {
		for (int n = 0; n < LEARN_MAX_PROFILES; n++) {
			if (count_profiles(pdir) < LEARN_MAX_PROFILES)
				break;
			if (!prof_evict_lru(pdir, pkg))
				break;
		}
	}
	if (out_runs)
		*out_runs = final.runs;
	int rc = prof_write_atomic(pdir, pkg, &final, NULL, NULL);
	prof_free(&final);
	prof_free(np);
	return rc;
}

/* ---------- v2: shared record-event -> merged extents builder ---------- */
static void build_rec_fs(struct ev *evs, size_t nev, struct frec **out_fs,
			 size_t *out_nfs, size_t *out_nkeep, size_t *out_next,
			 uint64_t *out_total, uint64_t *out_total_bytes)
{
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
				f->first_t = UINT64_MAX;
			}
			for (size_t k = i; k < j; k++) {
				if (keep[k].t_ms < f->first_t)
					f->first_t = keep[k].t_ms;
				frec_add(f, keep[k].ofs, PAGE_BYTES << keep[k].order, keep[k].t_ms);
			}
		}
		i = j;
	}
	free(keep);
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
				if (fs[i].e[k].first_t < m[nm - 1].first_t)
					m[nm - 1].first_t = fs[i].e[k].first_t;
			} else {
				m[nm] = fs[i].e[k];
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
	size_t next = 0;
	uint64_t total = 0, total_bytes = 0;
	for (size_t i = 0; i < nfs; i++) {
		for (size_t k = 0; k < fs[i].ne; k++) {
			if (total + fs[i].e[k].len > MAX_PREFETCH_BYTES)
				continue;
			total += fs[i].e[k].len;
			next++;
		}
		total_bytes += fs[i].bytes;
	}
	*out_fs = fs;
	*out_nfs = nfs;
	*out_nkeep = nkeep;
	*out_next = next;
	*out_total = total;
	*out_total_bytes = total_bytes;
}

static void rec_fs_to_prof(struct frec *fs, size_t nfs, struct prof *p)
{
	uint64_t written = 0;
	for (size_t i = 0; i < nfs; i++) {
		for (size_t k = 0; k < fs[i].ne; k++) {
			if (written + fs[i].e[k].len > MAX_PREFETCH_BYTES)
				continue;
			prof_add(p, fs[i].e[k].off, fs[i].e[k].len, 1,
				 fs[i].e[k].first_t, fs[i].path);
			written += fs[i].e[k].len;
		}
	}
	p->runs = 1;
	p->updated = (uint64_t)time(NULL);
}

static void free_rec_fs(struct frec *fs, size_t nfs)
{
	for (size_t i = 0; i < nfs; i++) {
		free(fs[i].path);
		free(fs[i].e);
	}
	free(fs);
}

struct evvec {
	struct ev *e;
	size_t n, cap;
};

static void record_ev_cb(const struct ebpf_rec_ev *re, void *ctx)
{
	struct evvec *v = ctx;
	if (v->n == v->cap) {
		v->cap = v->cap ? v->cap * 2 : 4096;
		v->e = xrealloc(v->e, v->cap * sizeof(*v->e));
	}
	struct ev *e = &v->e[v->n++];
	memset(e, 0, sizeof *e);
	e->tid = (int32_t)re->tgid;
	e->maj = re->s_dev >> 20;
	e->min = re->s_dev & 0xFFFFFu;
	e->ino = re->ino;
	e->ofs = re->index << 12;
	e->order = re->order;
	e->t_ms = now_ms();
}

static int cmd_record(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak] [--no-ebpf]\n");
		return 1;
	}
	const char *pkg = argv[1];
	const char *pdir = PROF_DIR;
	uint64_t dur = LEARN_DURATION_MS;
	int discard_weak = 0, no_ebpf = 0;

	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--profile-dir") && i + 1 < argc)
			pdir = argv[++i];
		else if (!strcmp(argv[i], "--discard-weak"))
			discard_weak = 1;
		else if (!strcmp(argv[i], "--no-ebpf"))
			no_ebpf = 1;
		else if (argv[i][0] != '-')
			dur = (uint64_t)strtoull(argv[i], NULL, 10);
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGHUP, on_sig);

	memset(g_pm, 0, sizeof g_pm);
	memset(g_ts, 0, sizeof g_ts);

	struct ebpf_rec er;
	memset(&er, 0, sizeof er);
	int eb_active = 0;
	if (!no_ebpf) {
		char eberr[256];
		eberr[0] = 0;
		if (ebpf_rec_open(&er, eberr, sizeof eberr) == 0) {
			eb_active = 1;
		} else {
			fprintf(stderr, "ebpf record unavailable (%s); falling back to tracefs\n", eberr);
		}
	}

	int pfd = -1;
	if (!eb_active) {
		if (inst_setup())
			return 1;
		char pipe_path[PATH_MAX + 64];
		snprintf(pipe_path, sizeof pipe_path, "%s/trace_pipe", g_inst);
		pfd = open(pipe_path, O_RDONLY | O_NONBLOCK);
		if (pfd < 0) {
			fprintf(stderr, "open %s: %s\n", pipe_path, strerror(errno));
			return 1;
		}
	}

	struct evvec vec = {0};
	int nproc = 0;
	uint64_t t0 = now_ms(), last_scan = 0;
	char buf[65536];
	char line[LINE_MAX_LEN];
	size_t llen = 0;

	scan_pkg(pkg, &nproc, eb_active ? &er : NULL);
	last_scan = now_ms();

	while (!g_stop) {
		uint64_t el = now_ms() - t0;
		if (el >= dur)
			break;
		if (now_ms() - last_scan >= SCAN_INTERVAL_MS) {
			scan_pkg(pkg, &nproc, eb_active ? &er : NULL);
			last_scan = now_ms();
		}
		if (eb_active) {
			struct pollfd p = { .fd = er.rb_fd, .events = POLLIN };
			(void)poll(&p, 1, 50);
			ebpf_rec_drain(&er, record_ev_cb, &vec);
			continue;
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
					if (vec.n == vec.cap) {
						vec.cap = vec.cap ? vec.cap * 2 : 4096;
						vec.e = xrealloc(vec.e, vec.cap * sizeof(*vec.e));
					}
					vec.e[vec.n++] = e;
				}
				llen = 0;
			} else if (llen < sizeof line - 1) {
				line[llen++] = buf[i];
			}
		}
	}

	scan_pkg(pkg, &nproc, eb_active ? &er : NULL);
	if (eb_active) {
		ebpf_rec_drain(&er, record_ev_cb, &vec);
		ebpf_rec_close(&er);
	} else {
		close(pfd);
		inst_cleanup();
	}
	const char *mode = eb_active ? "ebpf" : "tracefs";
	size_t events_total = vec.n;

	struct frec *fs = NULL;
	size_t nfs = 0, nkeep = 0, next = 0;
	uint64_t total = 0, total_bytes = 0;
	build_rec_fs(vec.e, vec.n, &fs, &nfs, &nkeep, &next, &total, &total_bytes);
	free(vec.e);

	if (discard_weak && (total < LEARN_MIN_BYTES || next < LEARN_MIN_EXTENTS)) {
		printf("record pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu (%.2f MB) procs=%d discarded=weak mode=%s\n",
		       pkg, events_total, nkeep, nfs, next, (unsigned long long)total,
		       (double)total / 1048576.0, nproc, mode);
		free_rec_fs(fs, nfs);
		return 0;
	}

	struct prof np;
	memset(&np, 0, sizeof np);
	rec_fs_to_prof(fs, nfs, &np);
	int new_runs = 0;
	if (profile_finalize(pdir, pkg, &np, &new_runs)) {
		fprintf(stderr, "write %s/%s.prof: %s\n", pdir, pkg, strerror(errno));
		free_rec_fs(fs, nfs);
		return 1;
	}
	printf("record pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu (%.2f MB) procs=%d cap64m=%s mode=%s runs=%d\n",
	       pkg, events_total, nkeep, nfs, next, (unsigned long long)total,
	       (double)total / 1048576.0, nproc, total_bytes > MAX_PREFETCH_BYTES ? "hit" : "no",
	       mode, new_runs);
	free_rec_fs(fs, nfs);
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

static int fd_get(struct fdentry *cache, int *ncache, const char *path, int *nopens,
		  uint64_t *size_out)
{
	for (int i = 0; i < *ncache; i++)
		if (!strcmp(cache[i].path, path)) {
			if (size_out)
				*size_out = cache[i].size;
			return cache[i].fd;
		}

	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	(*nopens)++;
	uint64_t size = UINT64_MAX;
	struct stat st;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode))
		size = (uint64_t)st.st_size;
	if (*ncache == FD_CACHE_MAX) {
		close(cache[0].fd);
		free(cache[0].path);
		memmove(&cache[0], &cache[1], sizeof(*cache) * (FD_CACHE_MAX - 1));
		(*ncache)--;
	}
	cache[*ncache].path = xstrdup(path);
	cache[*ncache].fd = fd;
	cache[*ncache].size = size;
	(*ncache)++;
	if (size_out)
		*size_out = size;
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

static int strset_has(char **list, size_t n, const char *s)
{
	for (size_t i = 0; i < n; i++)
		if (!strcmp(list[i], s))
			return 1;
	return 0;
}

static void strset_add(char ***list, size_t *n, size_t *cap, const char *s)
{
	if (strset_has(*list, *n, s))
		return;
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 64;
		*list = xrealloc(*list, *cap * sizeof(**list));
	}
	(*list)[(*n)++] = xstrdup(s);
}

static void strset_free(char **list, size_t n)
{
	for (size_t i = 0; i < n; i++)
		free(list[i]);
	free(list);
}

static int cmd_replay(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: io_prefetch replay <pkg> [--profile-dir <d>]\n");
		return 1;
	}
	const char *pkg = argv[1];
	const char *pdir = PROF_DIR;
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--profile-dir") && i + 1 < argc)
			pdir = argv[++i];
	}
	char prof[PATH_MAX];
	snprintf(prof, sizeof prof, "%s/%s.prof", pdir, pkg);

	struct prof pf;
	if (prof_load_file(prof, &pf)) {
		fprintf(stderr, "no profile %s: %s\n", prof, strerror(errno));
		return 1;
	}
	size_t npe = pf.n;
	struct pext *pe = pf.e;
	if (!npe) {
		fprintf(stderr, "empty profile %s\n", prof);
		prof_free(&pf);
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

	/* PSI-based adaptive budget (read-only) */
	struct psi_state ps;
	int psi_ok = (psi_read_state(&ps) == 0);
	const char *psimode = psi_ok ? "normal" : "unknown";
	uint64_t budget = MAX_PREFETCH_BYTES;
	int psi_high = (ps.mem_ok && ps.mem10 >= 40.0) ||
		       (ps.avail_ok && ps.avail_mb < 1500);
	int psi_medium = (ps.mem_ok && ps.mem10 >= 15.0) ||
			 (ps.io_ok && ps.io10 >= 25.0) ||
			 (ps.avail_ok && ps.avail_mb < 2500);
	if (psi_high) {
		printf("replay skipped pkg=%s reason=psi_high\n", pkg);
		free(up);
		prof_free(&pf);
		return 0;
	}
	if (psi_medium) {
		psimode = "medium";
		budget = 16UL << 20;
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
	uint64_t queued = 0, queued_bytes = 0;
	char **tried = NULL;
	size_t ntried = 0, tcap = 0;
	char **failed_paths = NULL;
	size_t nfailed = 0, fcap = 0;

	for (size_t i = 0; i < npe; i++) {
		if (queued_bytes >= budget)
			break;
		if (strset_has(failed_paths, nfailed, pe[i].path))
			continue;
		if (!strset_has(tried, ntried, pe[i].path))
			strset_add(&tried, &ntried, &tcap, pe[i].path);
		uint64_t sz = UINT64_MAX;
		int fd = fd_get(cache, &ncache, pe[i].path, &nopens, &sz);
		if (fd < 0) {
			open_fail++;
			strset_add(&failed_paths, &nfailed, &fcap, pe[i].path);
			continue;
		}
		uint64_t off = pe[i].off, len = pe[i].len;
		if (sz != UINT64_MAX) {
			if (off >= sz)
				continue;
			if (off + len > sz)
				len = sz - off;
		}
		if (len > budget - queued_bytes)
			len = budget - queued_bytes;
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
		queued++;
		queued_bytes += len;
		if (queued_bytes >= budget)
			break;
	}
	if (use_uring && nb)
		ring_submit(&r, batch, nb, &failed);

	uint64_t el = now_ms() - t0;
	fd_free_all(cache, &ncache);
	if (use_uring)
		ring_free(&r);

	printf("replay pkg=%s mode=%s files=%d unique_files=%zu extents=%zu bytes=%llu (%.2f MB) elapsed_ms=%llu failed_sqe=%llu open_fail=%llu tried_unique=%zu budget=%llu queued_extents=%zu queued_bytes=%llu psi=%s\n",
	       pkg, mode, nopens, nup, npe, (unsigned long long)total,
	       (double)total / 1048576.0, (unsigned long long)el,
	       (unsigned long long)failed, (unsigned long long)open_fail,
	       ntried, (unsigned long long)budget, queued, (unsigned long long)queued_bytes, psimode);

	int stale = (ntried >= 4 && open_fail * 2 > (uint64_t)ntried);
	if (stale) {
		if (!unlink(prof))
			log_append("stale profile removed pkg=%s (open_fail=%llu/%zu)",
				   pkg, (unsigned long long)open_fail, ntried);
		else
			log_append("stale profile unlink failed pkg=%s: %s", pkg, strerror(errno));
	} else if (queued > 0) {
		utimensat(AT_FDCWD, prof, NULL, 0);
	}
	strset_free(tried, ntried);
	strset_free(failed_paths, nfailed);
	free(up);
	prof_free(&pf);
	return 0;
}

static int sys_bpf(enum bpf_cmd cmd, union bpf_attr *attr, unsigned int size)
{
	return (int)syscall(SYS_bpf, cmd, attr, size);
}

static int sys_perf_event_open(struct perf_event_attr *attr, pid_t pid, int cpu,
			       int group_fd, unsigned long flags)
{
	return (int)syscall(SYS_perf_event_open, attr, pid, cpu, group_fd, flags);
}

static void ebpf_close(struct ebpf_trigger *eb)
{
	if (!eb)
		return;
	if (eb->pe_fd >= 0) {
		close(eb->pe_fd);
		eb->pe_fd = -1;
	}
	if (eb->prod_map && eb->prod_map != MAP_FAILED) {
		munmap(eb->prod_map, eb->page_sz + 2 * EBPF_RB_SIZE);
		eb->prod_map = NULL;
	}
	if (eb->cons_map && eb->cons_map != MAP_FAILED) {
		munmap(eb->cons_map, eb->page_sz);
		eb->cons_map = NULL;
	}
	if (eb->prog_fd >= 0) {
		close(eb->prog_fd);
		eb->prog_fd = -1;
	}
	if (eb->rb_fd >= 0) {
		close(eb->rb_fd);
		eb->rb_fd = -1;
	}
}

static int read_tp_id(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	char buf[32];
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	long id = strtol(buf, NULL, 10);
	return (id > 0 && id < INT_MAX) ? (int)id : -1;
}

/*
 * Attach a read-only eBPF tracepoint program to task:task_rename backed by a
 * private 64 KiB BPF_MAP_TYPE_RINGBUF. Multi-attach safe: coexists cleanly
 * with any other eBPF hooks (netd, tc, kprobes, etc.) on the device.
 */
static int ebpf_setup(struct ebpf_trigger *eb, char *errbuf, size_t errsz)
{
	memset(eb, 0, sizeof *eb);
	eb->rb_fd = -1;
	eb->prog_fd = -1;
	eb->pe_fd = -1;

	eb->tp_id = read_tp_id(TRACE_ROOT "/events/task/task_rename/id");
	if (eb->tp_id < 0) {
		snprintf(errbuf, errsz, "task_rename id unreadable: %s", strerror(errno));
		return -1;
	}

	eb->page_sz = (size_t)sysconf(_SC_PAGESIZE);
	if (!eb->page_sz)
		eb->page_sz = PAGE_BYTES;
	eb->rb_mask = EBPF_RB_SIZE - 1;

	union bpf_attr attr;
	memset(&attr, 0, sizeof attr);
	attr.map_type = BPF_MAP_TYPE_RINGBUF;
	attr.max_entries = (uint32_t)EBPF_RB_SIZE;
	snprintf(attr.map_name, sizeof attr.map_name, "iopref_rb");
	eb->rb_fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof attr);
	if (eb->rb_fd < 0) {
		snprintf(errbuf, errsz, "BPF_MAP_CREATE ringbuf: %s", strerror(errno));
		return -1;
	}

	eb->cons_map = mmap(NULL, eb->page_sz, PROT_READ | PROT_WRITE, MAP_SHARED,
			    eb->rb_fd, 0);
	if (eb->cons_map == MAP_FAILED) {
		snprintf(errbuf, errsz, "mmap ringbuf cons: %s", strerror(errno));
		ebpf_close(eb);
		return -1;
	}
	eb->prod_map = mmap(NULL, eb->page_sz + 2 * EBPF_RB_SIZE, PROT_READ, MAP_SHARED,
			    eb->rb_fd, (off_t)eb->page_sz);
	if (eb->prod_map == MAP_FAILED) {
		snprintf(errbuf, errsz, "mmap ringbuf prod: %s", strerror(errno));
		ebpf_close(eb);
		return -1;
	}
	eb->cons_pos = (unsigned long *)eb->cons_map;
	eb->prod_pos = (unsigned long *)eb->prod_map;
	eb->data = (const uint8_t *)eb->prod_map + eb->page_sz;

	/*
	 * Tracepoint ABI (verified on Linux 6.18 arm64):
	 *   offset 12: char oldcomm[16]
	 *   offset 28: char newcomm[16]
	 * Filters uid >= LEARN_UID_MIN, main thread (tgid == pid), oldcomm
	 * prefix in {"zygo", "usap", "main", "<pre"}, newcomm != "<pre".
	 */
	struct bpf_insn prog[] = {
		/*  0 */ BPF_MOV64_REG(BPF_REG_6, BPF_REG_1),
		/*  1 */ BPF_EMIT_CALL(BPF_FUNC_get_current_uid_gid),
		/*  2 */ BPF_MOV32_REG(BPF_REG_7, BPF_REG_0),
		/*  3 */ BPF_JMP_IMM(BPF_JLT, BPF_REG_7, LEARN_UID_MIN, 32),
		/*  4 */ BPF_EMIT_CALL(BPF_FUNC_get_current_pid_tgid),
		/*  5 */ BPF_MOV64_REG(BPF_REG_8, BPF_REG_0),
		/*  6 */ BPF_ALU64_IMM(BPF_RSH, BPF_REG_8, 32),
		/*  7 */ BPF_MOV32_REG(BPF_REG_0, BPF_REG_0),
		/*  8 */ BPF_JMP_REG(BPF_JNE, BPF_REG_8, BPF_REG_0, 27),
		/*  9 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 12),
		/* 10 */ BPF_JMP32_IMM(BPF_JEQ, BPF_REG_1, 0x6f67797a, 4), /* "zygo" */
		/* 11 */ BPF_JMP32_IMM(BPF_JEQ, BPF_REG_1, 0x70617375, 3), /* "usap" */
		/* 12 */ BPF_JMP32_IMM(BPF_JEQ, BPF_REG_1, 0x6e69616d, 2), /* "main" */
		/* 13 */ BPF_JMP32_IMM(BPF_JEQ, BPF_REG_1, 0x6572703c, 1), /* "<pre" */
		/* 14 */ BPF_JMP_IMM(BPF_JA, 0, 0, 21),
		/* 15 */ BPF_LDX_MEM(BPF_W, BPF_REG_2, BPF_REG_6, 28),
		/* 16 */ BPF_JMP32_IMM(BPF_JEQ, BPF_REG_2, 0x6572703c, 19),
		/* 17..18 */ BPF_LD_MAP_FD(BPF_REG_1, eb->rb_fd),
		/* 19 */ BPF_MOV64_IMM(BPF_REG_2, (int32_t)sizeof(struct ebpf_ev)),
		/* 20 */ BPF_MOV64_IMM(BPF_REG_3, 0),
		/* 21 */ BPF_EMIT_CALL(BPF_FUNC_ringbuf_reserve),
		/* 22 */ BPF_JMP_IMM(BPF_JEQ, BPF_REG_0, 0, 13),
		/* 23 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_8, 0),
		/* 24 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_7, 4),
		/* 25 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 28),
		/* 26 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 8),
		/* 27 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 32),
		/* 28 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 12),
		/* 29 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 36),
		/* 30 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 16),
		/* 31 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 40),
		/* 32 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 20),
		/* 33 */ BPF_MOV64_REG(BPF_REG_1, BPF_REG_0),
		/* 34 */ BPF_MOV64_IMM(BPF_REG_2, BPF_RB_FORCE_WAKEUP),
		/* 35 */ BPF_EMIT_CALL(BPF_FUNC_ringbuf_submit),
		/* 36 */ BPF_MOV64_IMM(BPF_REG_0, 0),
		/* 37 */ BPF_EXIT_INSN(),
	};

	char vlog[4096];
	memset(vlog, 0, sizeof vlog);
	memset(&attr, 0, sizeof attr);
	attr.prog_type = BPF_PROG_TYPE_TRACEPOINT;
	attr.insn_cnt = (uint32_t)(sizeof(prog) / sizeof(prog[0]));
	attr.insns = (uint64_t)(uintptr_t)prog;
	attr.license = (uint64_t)(uintptr_t)"GPL";
	attr.log_level = 1;
	attr.log_size = sizeof vlog;
	attr.log_buf = (uint64_t)(uintptr_t)vlog;
	snprintf(attr.prog_name, sizeof attr.prog_name, "iopref_rename");

	eb->prog_fd = sys_bpf(BPF_PROG_LOAD, &attr, sizeof attr);
	if (eb->prog_fd < 0) {
		snprintf(errbuf, errsz, "BPF_PROG_LOAD: %s (%s)", strerror(errno), vlog);
		ebpf_close(eb);
		return -1;
	}

	/*
	 * perf_event_attach_bpf_prog() attaches to tp_event->prog_array globally
	 * across all CPUs, so a single tracepoint perf_event fd suffices.
	 */
	long ncpus = sysconf(_SC_NPROCESSORS_CONF);
	if (ncpus <= 0)
		ncpus = 8;
	if (ncpus > EBPF_MAX_CPUS)
		ncpus = EBPF_MAX_CPUS;

	for (int c = 0; c < (int)ncpus; c++) {
		struct perf_event_attr pe;
		memset(&pe, 0, sizeof pe);
		pe.type = PERF_TYPE_TRACEPOINT;
		pe.size = sizeof pe;
		pe.config = (uint64_t)eb->tp_id;
		pe.sample_period = 1;
		pe.wakeup_events = 1;

		int pfd = sys_perf_event_open(&pe, -1, c, -1, PERF_FLAG_FD_CLOEXEC);
		if (pfd < 0)
			continue;
		if (ioctl(pfd, PERF_EVENT_IOC_SET_BPF, eb->prog_fd) < 0 ||
		    ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0) < 0) {
			close(pfd);
			continue;
		}
		eb->pe_fd = pfd;
		break;
	}
	if (eb->pe_fd < 0) {
		snprintf(errbuf, errsz, "perf_event attach failed: %s", strerror(errno));
		ebpf_close(eb);
		return -1;
	}
	return 0;
}

/*
 * v2 record engine: filemap:mm_filemap_add_to_page_cache -> 256 KiB ringbuf.
 * Program: tgid = current_pid_tgid >> 32; lookup watch_tgid; reserve 32 B;
 * write {tgid,s_dev,ino,index,order,pad[7]}; submit(flags=0).
 */
static void ebpf_rec_close(struct ebpf_rec *er)
{
	if (!er)
		return;
	if (er->pe_fd >= 0) {
		close(er->pe_fd);
		er->pe_fd = -1;
	}
	if (er->prod_map && er->prod_map != MAP_FAILED) {
		munmap(er->prod_map, er->page_sz + 2 * er->rb_size);
		er->prod_map = NULL;
	}
	if (er->cons_map && er->cons_map != MAP_FAILED) {
		munmap(er->cons_map, er->page_sz);
		er->cons_map = NULL;
	}
	if (er->prog_fd >= 0) {
		close(er->prog_fd);
		er->prog_fd = -1;
	}
	if (er->rb_fd >= 0) {
		close(er->rb_fd);
		er->rb_fd = -1;
	}
	if (er->watch_fd >= 0) {
		close(er->watch_fd);
		er->watch_fd = -1;
	}
}

static int ebpf_rec_open(struct ebpf_rec *er, char *errbuf, size_t errsz)
{
	memset(er, 0, sizeof *er);
	er->watch_fd = -1;
	er->rb_fd = -1;
	er->prog_fd = -1;
	er->pe_fd = -1;

	er->tp_id = read_tp_id(TRACE_ROOT "/events/filemap/" EVNAME "/id");
	if (er->tp_id < 0) {
		snprintf(errbuf, errsz, "filemap tracepoint id unreadable: %s", strerror(errno));
		return -1;
	}
	er->page_sz = (size_t)sysconf(_SC_PAGESIZE);
	if (!er->page_sz)
		er->page_sz = PAGE_BYTES;
	er->rb_size = EBPF_REC_RB_SIZE;
	er->rb_mask = er->rb_size - 1;

	union bpf_attr attr;
	memset(&attr, 0, sizeof attr);
	attr.map_type = BPF_MAP_TYPE_HASH;
	attr.key_size = sizeof(uint32_t);
	attr.value_size = sizeof(uint32_t);
	attr.max_entries = WATCH_TGID_MAX;
	snprintf(attr.map_name, sizeof attr.map_name, "watch_tgid");
	er->watch_fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof attr);
	if (er->watch_fd < 0) {
		snprintf(errbuf, errsz, "BPF_MAP_CREATE watch_tgid: %s", strerror(errno));
		return -1;
	}

	memset(&attr, 0, sizeof attr);
	attr.map_type = BPF_MAP_TYPE_RINGBUF;
	attr.max_entries = (uint32_t)er->rb_size;
	snprintf(attr.map_name, sizeof attr.map_name, "rec_rb");
	er->rb_fd = sys_bpf(BPF_MAP_CREATE, &attr, sizeof attr);
	if (er->rb_fd < 0) {
		snprintf(errbuf, errsz, "BPF_MAP_CREATE rec_rb: %s", strerror(errno));
		ebpf_rec_close(er);
		return -1;
	}

	er->cons_map = mmap(NULL, er->page_sz, PROT_READ | PROT_WRITE, MAP_SHARED,
			    er->rb_fd, 0);
	if (er->cons_map == MAP_FAILED) {
		er->cons_map = NULL;
		snprintf(errbuf, errsz, "mmap rec_rb cons: %s", strerror(errno));
		ebpf_rec_close(er);
		return -1;
	}
	er->prod_map = mmap(NULL, er->page_sz + 2 * er->rb_size, PROT_READ, MAP_SHARED,
			    er->rb_fd, (off_t)er->page_sz);
	if (er->prod_map == MAP_FAILED) {
		er->prod_map = NULL;
		snprintf(errbuf, errsz, "mmap rec_rb prod: %s", strerror(errno));
		ebpf_rec_close(er);
		return -1;
	}
	er->cons_pos = (unsigned long *)er->cons_map;
	er->prod_pos = (unsigned long *)er->prod_map;
	er->data = (const uint8_t *)er->prod_map + er->page_sz;

	/* filemap tracepoint ABI: i_ino@16, index@24, s_dev@32, order@36 */
	struct bpf_insn prog[] = {
		/*  0 */ BPF_MOV64_REG(BPF_REG_6, BPF_REG_1),
		/*  1 */ BPF_EMIT_CALL(BPF_FUNC_get_current_pid_tgid),
		/*  2 */ BPF_MOV64_REG(BPF_REG_7, BPF_REG_0),
		/*  3 */ BPF_ALU64_IMM(BPF_RSH, BPF_REG_7, 32),
		/*  4 */ BPF_STX_MEM(BPF_W, BPF_REG_10, BPF_REG_7, -4),
		/*  5 */ BPF_MOV64_REG(BPF_REG_2, BPF_REG_10),
		/*  6 */ BPF_ALU64_IMM(BPF_ADD, BPF_REG_2, -4),
		/*  7..8 */ BPF_LD_MAP_FD(BPF_REG_1, er->watch_fd),
		/*  9 */ BPF_EMIT_CALL(BPF_FUNC_map_lookup_elem),
		/* 10 */ BPF_JMP_IMM(BPF_JEQ, BPF_REG_0, 0, 19),
		/* 11..12 */ BPF_LD_MAP_FD(BPF_REG_1, er->rb_fd),
		/* 13 */ BPF_MOV64_IMM(BPF_REG_2, (int32_t)sizeof(struct ebpf_rec_ev)),
		/* 14 */ BPF_MOV64_IMM(BPF_REG_3, 0),
		/* 15 */ BPF_EMIT_CALL(BPF_FUNC_ringbuf_reserve),
		/* 16 */ BPF_JMP_IMM(BPF_JEQ, BPF_REG_0, 0, 13),
		/* 17 */ BPF_ST_MEM(BPF_DW, BPF_REG_0, 24, 0), /* order+pad clear */
		/* 18 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_7, 0),
		/* 19 */ BPF_LDX_MEM(BPF_W, BPF_REG_1, BPF_REG_6, 32),
		/* 20 */ BPF_STX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 4),
		/* 21 */ BPF_LDX_MEM(BPF_DW, BPF_REG_1, BPF_REG_6, 16),
		/* 22 */ BPF_STX_MEM(BPF_DW, BPF_REG_0, BPF_REG_1, 8),
		/* 23 */ BPF_LDX_MEM(BPF_DW, BPF_REG_1, BPF_REG_6, 24),
		/* 24 */ BPF_STX_MEM(BPF_DW, BPF_REG_0, BPF_REG_1, 16),
		/* 25 */ BPF_LDX_MEM(BPF_B, BPF_REG_1, BPF_REG_6, 36),
		/* 26 */ BPF_STX_MEM(BPF_B, BPF_REG_0, BPF_REG_1, 24),
		/* 27 */ BPF_MOV64_REG(BPF_REG_1, BPF_REG_0),
		/* 28 */ BPF_MOV64_IMM(BPF_REG_2, 0), /* adaptive wake */
		/* 29 */ BPF_EMIT_CALL(BPF_FUNC_ringbuf_submit),
		/* 30 */ BPF_MOV64_IMM(BPF_REG_0, 0),
		/* 31 */ BPF_EXIT_INSN(),
	};

	char vlog[8192];
	memset(vlog, 0, sizeof vlog);
	memset(&attr, 0, sizeof attr);
	attr.prog_type = BPF_PROG_TYPE_TRACEPOINT;
	attr.insn_cnt = (uint32_t)(sizeof(prog) / sizeof(prog[0]));
	attr.insns = (uint64_t)(uintptr_t)prog;
	attr.license = (uint64_t)(uintptr_t)"GPL";
	attr.log_level = 1;
	attr.log_size = sizeof vlog;
	attr.log_buf = (uint64_t)(uintptr_t)vlog;
	snprintf(attr.prog_name, sizeof attr.prog_name, "iopref_record");
	er->prog_fd = sys_bpf(BPF_PROG_LOAD, &attr, sizeof attr);
	if (er->prog_fd < 0) {
		size_t vl = strlen(vlog);
		const char *tail = vl > 3000 ? vlog + vl - 3000 : vlog;
		snprintf(errbuf, errsz, "BPF_PROG_LOAD record: %s (%s)", strerror(errno), tail);
		ebpf_rec_close(er);
		return -1;
	}

	long ncpus = sysconf(_SC_NPROCESSORS_CONF);
	if (ncpus <= 0)
		ncpus = 8;
	if (ncpus > EBPF_MAX_CPUS)
		ncpus = EBPF_MAX_CPUS;
	for (int c = 0; c < (int)ncpus; c++) {
		struct perf_event_attr pe;
		memset(&pe, 0, sizeof pe);
		pe.type = PERF_TYPE_TRACEPOINT;
		pe.size = sizeof pe;
		pe.config = (uint64_t)er->tp_id;
		pe.sample_period = 1;
		pe.wakeup_events = 1;
		int pfd = sys_perf_event_open(&pe, -1, c, -1, PERF_FLAG_FD_CLOEXEC);
		if (pfd < 0)
			continue;
		if (ioctl(pfd, PERF_EVENT_IOC_SET_BPF, er->prog_fd) < 0 ||
		    ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0) < 0) {
			close(pfd);
			continue;
		}
		er->pe_fd = pfd;
		break;
	}
	if (er->pe_fd < 0) {
		snprintf(errbuf, errsz, "perf_event attach record failed: %s", strerror(errno));
		ebpf_rec_close(er);
		return -1;
	}
	return 0;
}

static int ebpf_rec_watch(struct ebpf_rec *er, uint32_t tgid, uint32_t flags)
{
	union bpf_attr attr;
	memset(&attr, 0, sizeof attr);
	attr.map_fd = (uint32_t)er->watch_fd;
	attr.key = (uint64_t)(uintptr_t)&tgid;
	attr.value = (uint64_t)(uintptr_t)&flags;
	attr.flags = BPF_ANY;
	return sys_bpf(BPF_MAP_UPDATE_ELEM, &attr, sizeof attr);
}

static void ebpf_rec_unwatch(struct ebpf_rec *er, uint32_t tgid)
{
	union bpf_attr attr;
	memset(&attr, 0, sizeof attr);
	attr.map_fd = (uint32_t)er->watch_fd;
	attr.key = (uint64_t)(uintptr_t)&tgid;
	sys_bpf(BPF_MAP_DELETE_ELEM, &attr, sizeof attr);
}

static void ebpf_rec_drain(struct ebpf_rec *er,
			   void (*cb)(const struct ebpf_rec_ev *, void *), void *ctx)
{
	unsigned long prod = __atomic_load_n(er->prod_pos, __ATOMIC_ACQUIRE);
	unsigned long cons = *er->cons_pos;
	while (cons < prod) {
		const uint32_t *lp = (const uint32_t *)(er->data + (cons & er->rb_mask));
		uint32_t len = __atomic_load_n(lp, __ATOMIC_ACQUIRE);
		if (len & EBPF_RB_BUSY_BIT)
			break;
		uint32_t rec_len = len & ~(EBPF_RB_BUSY_BIT | EBPF_RB_DISCARD_BIT);
		unsigned long data_off = (cons + EBPF_RB_HDR_SZ) & er->rb_mask;
		cons += ((unsigned long)rec_len + EBPF_RB_HDR_SZ + 7UL) & ~7UL;
		if (!(len & EBPF_RB_DISCARD_BIT) && rec_len >= sizeof(struct ebpf_rec_ev)) {
			struct ebpf_rec_ev ev;
			memcpy(&ev, er->data + data_off, sizeof ev);
			cb(&ev, ctx);
		}
		__atomic_store_n(er->cons_pos, cons, __ATOMIC_RELEASE);
	}
}

/*
 * Read the full argv[0] installed by Android's setArgV0() in
 * /proc/<pid>/cmdline. Ignore transient zygote/usap names.
 */
static int read_proc_cmdline(uint32_t pid, char *buf, size_t bufsz)
{
	char path[64];
	if (bufsz < 2)
		return -1;
	snprintf(path, sizeof path, "/proc/%u/cmdline", pid);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, bufsz - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	if (!buf[0] || !strncmp(buf, "zygote", 6) || !strncmp(buf, "usap", 4) ||
	    !strcmp(buf, "main") || !strncmp(buf, "<pre", 4))
		return -1;
	return 0;
}

/*
 * Match an eBPF task_rename event to an existing profile in @dir.
 * Prefers /proc/<pid>/cmdline (full package name); if setArgV0 hasn't run yet,
 * falls back to matching the 15-char comm against .prof files in @dir (exact,
 * or suffix/prefix match).
 */
static int ebpf_match_profile(const char *dir, const struct ebpf_ev *ev,
			      char *base_out, size_t base_sz,
			      char *proc_out, size_t proc_sz)
{
	char cmd[PATH_MAX];
	if (read_proc_cmdline(ev->pid, cmd, sizeof cmd) == 0) {
		snprintf(proc_out, proc_sz, "%s", cmd);
		if (prof_exists(dir, cmd, base_out, base_sz))
			return 1;
	}

	char comm[17];
	memcpy(comm, ev->comm, 16);
	comm[16] = 0;
	size_t clen = strlen(comm);
	if (clen < 4)
		return 0;
	snprintf(proc_out, proc_sz, "%s", comm);
	if (prof_exists(dir, comm, base_out, base_sz))
		return 1;

	/* Android prctl(PR_SET_NAME) keeps the trailing 15 chars of long pkg names */
	DIR *d = opendir(dir);
	if (!d)
		return 0;
	int found = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t nl = strlen(de->d_name);
		if (nl <= 5 || strcmp(de->d_name + nl - 5, ".prof"))
			continue;
		size_t plen = nl - 5;
		if (plen >= clen &&
		    (!memcmp(de->d_name + plen - clen, comm, clen) ||
		     !memcmp(de->d_name, comm, clen))) {
			size_t copy = plen < base_sz - 1 ? plen : base_sz - 1;
			memcpy(base_out, de->d_name, copy);
			base_out[copy] = 0;
			found = 1;
			break;
		}
	}
	closedir(d);
	return found;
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

	struct ebpf_trigger eb;
	char eberr[4096];
	eberr[0] = 0;
	int eb_ok = (ebpf_setup(&eb, eberr, sizeof eberr) == 0);
	struct ebpf_rec er;
	char rerr[4096];
	rerr[0] = 0;
	int rec_ok = (ebpf_rec_open(&er, rerr, sizeof rerr) == 0);
	struct psi_state ps;
	int psi_ok = (psi_read_state(&ps) == 0);
	if (eb_ok) {
		printf("confirm mode=io_uring ring_entries=%u sqe_rc=%d failed=%llu elapsed_ms=%llu ebpf=ok tp_id=%d ebpf_trigger=ok ebpf_record=%s psi=%s\n",
		       RING_ENTRIES, rc, (unsigned long long)failed, (unsigned long long)el,
		       eb.tp_id, rec_ok ? "ok" : "fallback", psi_ok ? "ok" : "fallback");
		if (!rec_ok)
			fprintf(stderr, "confirm: ebpf record unavailable: %s\n", rerr);
		ebpf_close(&eb);
	} else {
		printf("confirm mode=io_uring ring_entries=%u sqe_rc=%d failed=%llu elapsed_ms=%llu ebpf=fallback reason=%s ebpf_trigger=fallback ebpf_record=%s psi=%s\n",
		       RING_ENTRIES, rc, (unsigned long long)failed, (unsigned long long)el,
		       eberr, rec_ok ? "ok" : "fallback", psi_ok ? "ok" : "fallback");
		if (!rec_ok)
			fprintf(stderr, "confirm: ebpf record unavailable: %s\n", rerr);
	}
	if (rec_ok)
		ebpf_rec_close(&er);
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

static void trigger_replay(const char *self, const char *pdir, const char *src,
			   const char *proc, const char *base,
			   struct cool **cs, size_t *ncs, size_t *ccap,
			   struct child **kids, size_t *nk, size_t *kcap)
{
	uint64_t now = now_ms();
	uint64_t *slot = cool_slot(cs, ncs, ccap, base);
	if (*slot && now - *slot < COOLDOWN_MS) {
		*slot = now;
		return;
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
		if (strcmp(pdir, PROF_DIR) != 0)
			execl(self, self, "replay", base, "--profile-dir", pdir, (char *)NULL);
		else
			execl(self, self, "replay", base, (char *)NULL);
		_exit(127);
	}
	if (pid > 0)
		kid_add(kids, nk, kcap, pid, 0);
	log_append("%s proc=%s base=%s replay_pid=%d", src, proc, base, (int)pid);
}

/* ---------- v2 daemon: pre-record slots ---------- */
static void slot_reset(struct recslot *s)
{
	if (s->evs)
		munmap(s->evs, s->cap * sizeof(*s->evs));
	memset(s, 0, sizeof *s);
}

static void slots_clear_if_idle(struct recslot *slots)
{
	for (int i = 0; i < REC_SLOTS; i++)
		if (slots[i].used)
			return;
	pm_clear();
	ts_clear();
	malloc_trim(0);
}

static struct recslot *slot_find_tgid(struct recslot *slots, uint32_t tgid)
{
	for (int i = 0; i < REC_SLOTS; i++)
		if (slots[i].used && slots[i].tgid == tgid)
			return &slots[i];
	return NULL;
}

static struct recslot *slot_find_name(struct recslot *slots, const char *proc)
{
	struct recslot *exact = NULL, *suffix = NULL;
	int exact_ambiguous = 0, suffix_ambiguous = 0;
	for (int i = 0; i < REC_SLOTS; i++) {
		struct recslot *s = &slots[i];
		if (!s->used || s->confirmed || s->refine)
			continue;
		if (!strcmp(s->proc, proc) || (s->base[0] && !strcmp(s->base, proc))) {
			if (exact)
				exact_ambiguous = 1;
			else
				exact = s;
			continue;
		}
		/* Only the original, genuinely 15-byte comm may use suffix matching. */
		size_t clen = strlen(s->comm), plen = strlen(proc);
		if (clen == 15 && plen > clen && !strcmp(proc + plen - clen, s->comm)) {
			if (suffix)
				suffix_ambiguous = 1;
			else
				suffix = s;
		}
	}
	if (exact_ambiguous)
		return NULL;
	if (exact)
		return exact;
	return suffix_ambiguous ? NULL : suffix;
}

static struct recslot *slot_alloc(struct recslot *slots)
{
	for (int i = 0; i < REC_SLOTS; i++)
		if (!slots[i].used)
			return &slots[i];
	return NULL;
}

static void slot_append_ev(struct recslot *s, const struct ebpf_rec_ev *re)
{
	if (s->nev == SLOT_MAX_EVENTS) {
		s->dropped++;
		if (!s->overflow_logged) {
			s->overflow_logged = 1;
			log_append("preelearn overflow pid=%u cap=%d", s->tgid, SLOT_MAX_EVENTS);
		}
		return;
	}
	if (s->nev == s->cap) {
		size_t nc = s->cap ? s->cap * 2 : 1024;
		if (nc > SLOT_MAX_EVENTS)
			nc = SLOT_MAX_EVENTS;
		void *n;
		if (s->evs)
			n = mremap(s->evs, (size_t)s->cap * sizeof(*s->evs),
				   (size_t)nc * sizeof(*s->evs), MREMAP_MAYMOVE);
		else
			n = mmap(NULL, (size_t)nc * sizeof(*s->evs), PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (n == MAP_FAILED) {
			if (!s->overflow_logged) {
				s->overflow_logged = 1;
				log_append("preelearn mmap failed pid=%u: %s", s->tgid, strerror(errno));
			}
			return;
		}
		s->evs = n;
		s->cap = nc;
	}
	struct ev *e = &s->evs[s->nev++];
	memset(e, 0, sizeof *e);
	e->tid = (int32_t)re->tgid;
	e->maj = re->s_dev >> 20;
	e->min = re->s_dev & 0xFFFFFu;
	e->ino = re->ino;
	e->ofs = re->index << 12;
	e->order = re->order;
	e->t_ms = now_ms();
}

static void daemon_rec_cb(const struct ebpf_rec_ev *re, void *ctx)
{
	struct recslot *slots = ctx;
	for (int i = 0; i < REC_SLOTS; i++) {
		if (slots[i].used && slots[i].tgid == re->tgid) {
			slot_append_ev(&slots[i], re);
			return;
		}
	}
}

static struct recslot *slot_start(struct recslot *slots, struct ebpf_rec *er,
				  uint32_t tgid, const char *proc, const char *base,
				  int refine, int confirmed, uint64_t start_ms)
{
	if (slot_find_tgid(slots, tgid))
		return NULL;
	struct recslot *s = slot_alloc(slots);
	if (!s)
		return NULL;
	memset(s, 0, sizeof *s);
	s->used = 1;
	s->confirmed = confirmed;
	s->refine = refine;
	s->tgid = tgid;
	if (proc)
		snprintf(s->proc, sizeof s->proc, "%s", proc);
	if (base)
		snprintf(s->base, sizeof s->base, "%s", base);
	s->start_ms = start_ms;
	s->end_ms = start_ms + LEARN_DURATION_MS;
	s->confirm_deadline_ms = start_ms + PRE_CONFIRM_MS;
	s->last_scan_ms = start_ms;
	ts_add((int32_t)tgid);
	scan_pid_paths((int)tgid);
	if (ebpf_rec_watch(er, tgid, refine ? 2 : 1) < 0) {
		log_append("watch_tgid add failed pid=%u: %s", tgid, strerror(errno));
		slot_reset(s);
		slots_clear_if_idle(slots);
		return NULL;
	}
	return s;
}

static void slot_drop(struct recslot *slots, struct recslot *s, struct ebpf_rec *er,
		      const char *why)
{
	if (!s->used)
		return;
	if (er)
		ebpf_rec_unwatch(er, s->tgid);
	log_append("%s drop pid=%u pkg=%s reason=%s", s->refine ? "refine" : "preelearn",
		   s->tgid, s->base[0] ? s->base : s->proc, why);
	slot_reset(s);
	slots_clear_if_idle(slots);
}

static void slot_finalize(struct recslot *slots, struct recslot *s, struct ebpf_rec *er,
			  const char *pdir)
{
	if (!s->used)
		return;
	const char *pkg = s->base[0] ? s->base : s->proc;
	if (!pkg[0]) {
		slot_drop(slots, s, er, "no_pkg");
		return;
	}
	uint32_t tgid = s->tgid;
	int refine = s->refine;
	char pkgbuf[PATH_MAX];
	snprintf(pkgbuf, sizeof pkgbuf, "%s", pkg);
	if (er)
		ebpf_rec_unwatch(er, tgid);
	scan_pid_paths((int)tgid);
	struct frec *fs = NULL;
	size_t nfs = 0, nkeep = 0, next = 0;
	uint64_t total = 0, total_bytes = 0;
	size_t nev = s->nev;
	uint64_t dropped = s->dropped;
	build_rec_fs(s->evs, s->nev, &fs, &nfs, &nkeep, &next, &total, &total_bytes);
	if (total < LEARN_MIN_BYTES || next < LEARN_MIN_EXTENTS) {
		log_append("%s discard weak pid=%u pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu dropped=%llu",
			   refine ? "refine" : "preelearn", tgid, pkgbuf, nev, nkeep, nfs, next,
			   (unsigned long long)total, (unsigned long long)dropped);
		free_rec_fs(fs, nfs);
		slot_reset(s);
		slots_clear_if_idle(slots);
		return;
	}
	struct prof np;
	memset(&np, 0, sizeof np);
	rec_fs_to_prof(fs, nfs, &np);
	int new_runs = 0;
	int rc = profile_finalize(pdir, pkgbuf, &np, &new_runs);
	if (rc) {
		log_append("%s write failed pid=%u pkg=%s: %s", refine ? "refine" : "preelearn",
			   tgid, pkgbuf, strerror(errno));
	} else {
		log_append("%s write pid=%u pkg=%s events=%zu kept=%zu files=%zu extents=%zu bytes=%llu runs=%d dropped=%llu",
			   refine ? "refine" : "preelearn", tgid, pkgbuf, nev, nkeep, nfs, next,
			   (unsigned long long)total, new_runs, (unsigned long long)dropped);
	}
	free_rec_fs(fs, nfs);
	slot_reset(s);
	slots_clear_if_idle(slots);
}

static int profile_meta(const char *path, int *runs, uint64_t *updated)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	*runs = 1;
	*updated = 0;
	char line[512];
	if (fgets(line, sizeof line, f) && strstr(line, "# iopref_v2")) {
		char *r = strstr(line, "runs=");
		char *u = strstr(line, "updated=");
		if (r)
			*runs = atoi(r + 5);
		if (u)
			*updated = strtoull(u + 8, NULL, 10);
	}
	fclose(f);
	if (*runs < 1)
		*runs = 1;
	return 0;
}

static void maybe_start_refine(struct recslot *slots, struct ebpf_rec *er,
			       const char *pdir, const char *proc,
			       const char *base, uint32_t tgid)
{
	if (!er)
		return;
	char path[PATH_MAX];
	snprintf(path, sizeof path, "%s/%s.prof", pdir, base);
	int runs = 0;
	uint64_t updated = 0;
	if (profile_meta(path, &runs, &updated))
		return;
	uint64_t now_s = (uint64_t)time(NULL);
	if (runs >= 4 || now_s < updated || now_s - updated <= REFINE_INTERVAL_S)
		return;
	if (slot_find_tgid(slots, tgid))
		return;
	struct recslot *s = slot_start(slots, er, tgid, proc, base, 1, 1, now_ms());
	if (s)
		log_append("refine start pid=%u base=%s runs=%d", tgid, base, runs);
	else
		log_append("refine skipped pid=%u base=%s slots full", tgid, base);
}

static void maybe_start_learn(struct recslot *slots, struct ebpf_rec *er,
			      const struct ebpf_ev *ev)
{
	if (!er || ev->uid < LEARN_UID_MIN)
		return;
	char comm[17];
	memcpy(comm, ev->comm, 16);
	comm[16] = 0;
	if (strchr(comm, ':'))
		return;
	if (slot_find_tgid(slots, ev->pid))
		return;
	/*
	 * comm is limited to 15 bytes and long package names arrive truncated
	 * (com.twitter.android -> "twitter.android"). Resolve full argv[0] now;
	 * am_proc_start can still overwrite it with the authoritative proc name.
	 */
	char proc[PATH_MAX];
	if (read_proc_cmdline(ev->pid, proc, sizeof proc) != 0)
		snprintf(proc, sizeof proc, "%s", comm);
	if (strchr(proc, ':'))
		return;
	struct recslot *s = slot_start(slots, er, ev->pid, proc, proc, 0, 0, now_ms());
	if (s) {
		snprintf(s->comm, sizeof s->comm, "%s", comm);
		log_append("preelearn start pid=%u proc=%s", ev->pid, proc);
	} else {
		log_append("preelearn skipped pid=%u proc=%s slots full", ev->pid, proc);
	}
}

static void ebpf_drain(struct ebpf_trigger *eb, const char *self, const char *pdir,
		       struct cool **cs, size_t *ncs, size_t *ccap,
		       struct child **kids, size_t *nk, size_t *kcap,
		       int auto_learn, struct recslot *slots, struct ebpf_rec *rec)
{
	unsigned long prod = __atomic_load_n(eb->prod_pos, __ATOMIC_ACQUIRE);
	unsigned long cons = *eb->cons_pos;

	while (cons < prod) {
		const uint32_t *lp = (const uint32_t *)(eb->data + (cons & eb->rb_mask));
		uint32_t len = __atomic_load_n(lp, __ATOMIC_ACQUIRE);
		if (len & EBPF_RB_BUSY_BIT)
			break;
		uint32_t rec_len = len & ~(EBPF_RB_BUSY_BIT | EBPF_RB_DISCARD_BIT);
		unsigned long data_off = (cons + EBPF_RB_HDR_SZ) & eb->rb_mask;
		cons += ((unsigned long)rec_len + EBPF_RB_HDR_SZ + 7UL) & ~7UL;

		if (!(len & EBPF_RB_DISCARD_BIT) && rec_len >= sizeof(struct ebpf_ev)) {
			struct ebpf_ev ev;
			memcpy(&ev, eb->data + data_off, sizeof ev);
			char base[PATH_MAX], proc[PATH_MAX];
			if (ebpf_match_profile(pdir, &ev, base, sizeof base,
					       proc, sizeof proc)) {
				trigger_replay(self, pdir, "ebpf_rename", proc, base,
					       cs, ncs, ccap, kids, nk, kcap);
				if (auto_learn && rec)
					maybe_start_refine(slots, rec, pdir, proc, base, ev.pid);
			} else if (auto_learn && rec) {
				maybe_start_learn(slots, rec, &ev);
			}
		}
		__atomic_store_n(eb->cons_pos, cons, __ATOMIC_RELEASE);
	}
}

static pid_t start_logcat(int *fd_out)
{
	int pfd[2];
	if (pipe(pfd))
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		close(pfd[1]);
		execl("/system/bin/logcat", "logcat", "-b", "events", "-T", "1", "-v", "brief", (char *)NULL);
		_exit(127);
	}
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	close(pfd[1]);
	int fl = fcntl(pfd[0], F_GETFL, 0);
	if (fl >= 0)
		fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
	*fd_out = pfd[0];
	return pid;
}

static void stop_logcat(pid_t pid, int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
	if (pid <= 0)
		return;
	kill(pid, SIGTERM);
	int st;
	for (int i = 0; i < 20; i++) {
		pid_t r = waitpid(pid, &st, WNOHANG);
		if (r == pid || (r < 0 && errno == ECHILD)) {
			pid = 0;
			break;
		}
		usleep(10000);
	}
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
	}
}

static void handle_logcat_line(char *line, const char *self, const char *pdir,
		       int auto_learn,
		       struct cool **cs, size_t *ncs, size_t *ccap,
		       struct child **kids, size_t *nk, size_t *kcap,
		       struct recslot *slots, struct ebpf_rec *er)
{
	char *p = strstr(line, "am_proc_start");
	if (!p)
		return;
	char *lb = strchr(p, '[');
	char *rb = strrchr(p, ']');
	if (!lb || !rb || rb < lb)
		return;
	*rb = 0;
	char *tok[8];
	int nt = 0;
	char *save = NULL;
	for (char *t = strtok_r(lb + 1, ",", &save); t && nt < 8;
	     t = strtok_r(NULL, ",", &save))
		tok[nt++] = t;
	if (nt < 4)
		return;
	char *proc = tok[3];
	if (!*proc)
		return;
	long uid = strtol(tok[2], NULL, 10);
	int pid = atoi(tok[1]);

	char base[PATH_MAX];
	if (prof_exists(pdir, proc, base, sizeof base)) {
		trigger_replay(self, pdir, "am_proc_start", proc, base,
			       cs, ncs, ccap, kids, nk, kcap);
		return;
	}
	if (!auto_learn || nt < 5)
		return;
	const char *htype = tok[4];
	struct recslot *s = slot_find_tgid(slots, (uint32_t)pid);
	if (!s)
		s = slot_find_name(slots, proc);
	if (s) {
		if (s->refine || s->confirmed)
			return;
		/* Replace the possibly 15-byte comm name with the full proc name. */
		snprintf(s->proc, sizeof s->proc, "%s", proc);
		snprintf(s->base, sizeof s->base, "%s", proc);
		if (uid >= LEARN_UID_MIN && !strchr(proc, ':') && strstr(htype, "activity")) {
			if (s->tgid != (uint32_t)pid) {
				uint32_t old = s->tgid;
				if (!er) {
					log_append("preelearn rekey failed old_pid=%u pid=%d pkg=%s: no rec engine",
						   old, pid, proc);
					slot_reset(s);
					slots_clear_if_idle(slots);
					return;
				}
				/*
				 * A suffix-matched slot belongs to an older tgid; its events and
				 * timestamps are not valid for this pid. Drop it and start a fresh
				 * confirmed capture (slot_start also registers ts_add/scan/watcher).
				 */
				slot_drop(slots, s, er, "rekey");
				s = slot_start(slots, er, (uint32_t)pid, proc, proc, 0, 1, now_ms());
				if (!s) {
					log_append("preelearn rekey failed old_pid=%u pid=%d pkg=%s",
						   old, pid, proc);
					return;
				}
				log_append("preelearn rekey old_pid=%u pid=%d pkg=%s",
					   old, pid, proc);
			} else {
				s->confirmed = 1;
			}
			log_append("preelearn confirm pid=%d pkg=%s uid=%ld hosting=%s", pid, proc, uid, htype);
		} else {
			slot_drop(slots, s, er, !strstr(htype, "activity") ? "no_activity" :
				  (strchr(proc, ':') ? "subproc" : "uid"));
		}
		return;
	}
	if (er && uid >= LEARN_UID_MIN && !strchr(proc, ':') && strstr(htype, "activity")) {
		struct recslot *ns = slot_start(slots, er, (uint32_t)pid, proc, proc, 0, 1, now_ms());
		if (ns)
			log_append("preelearn late-start pid=%d pkg=%s uid=%ld hosting=%s", pid, proc, uid, htype);
		else
			log_append("preelearn late-start skipped pid=%d pkg=%s slots full", pid, proc);
	}
}

static int cmd_daemon(int argc, char **argv)
{
	const char *pdir = PROF_DIR;
	int auto_learn = 0;
	int use_ebpf = 1;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--profile-dir") && i + 1 < argc)
			pdir = argv[++i];
		else if (!strcmp(argv[i], "--auto-learn"))
			auto_learn = 1;
		else if (!strcmp(argv[i], "--no-ebpf"))
			use_ebpf = 0;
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

	struct ebpf_trigger eb;
	char eberr[4096];
	eberr[0] = 0;
	int eb_active = 0;
	if (use_ebpf) {
		if (ebpf_setup(&eb, eberr, sizeof eberr) == 0)
			eb_active = 1;
		else
			log_append("ebpf trigger fallback to logcat: %s", eberr);
	}
	struct ebpf_rec er;
	char rerr[4096];
	rerr[0] = 0;
	int rec_active = 0;
	if (use_ebpf) {
		if (ebpf_rec_open(&er, rerr, sizeof rerr) == 0)
			rec_active = 1;
		else
			log_append("ebpf record unavailable: %s", rerr);
	}

	int log_fd = -1;
	pid_t logcat_pid = start_logcat(&log_fd);
	uint64_t next_logcat_ms = 0;
	if (log_fd < 0) {
		log_append("logcat start failed: %s", strerror(errno));
		logcat_pid = -1;
		next_logcat_ms = now_ms() + 5000;
	}

	struct cool *cs = NULL;
	size_t ncs = 0, ccap = 0;
	struct child *kids = NULL;
	size_t nk = 0, kcap = 0;
	struct recslot slots[REC_SLOTS];
	memset(slots, 0, sizeof slots);
	char lbuf[8192];
	size_t lpos = 0;

	log_append("daemon start profile_dir=%s auto_learn=%d ebpf_trigger=%d ebpf_record=%d v2=1",
		   pdir, auto_learn, eb_active, rec_active);

	while (!g_stop) {
		(void)reap_kids(kids, &nk, 0);
		uint64_t nowm = now_ms();
		if (log_fd < 0 && nowm >= next_logcat_ms) {
			logcat_pid = start_logcat(&log_fd);
			if (log_fd >= 0) {
				log_append("logcat restarted pid=%d", (int)logcat_pid);
				next_logcat_ms = 0;
			} else {
				logcat_pid = -1;
				next_logcat_ms = nowm + 5000;
				log_append("logcat restart failed: %s", strerror(errno));
			}
		}

		struct pollfd pfds[3];
		int nfds = 0, idx_eb = -1, idx_rec = -1, idx_log = -1;
		if (eb_active) {
			idx_eb = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = eb.rb_fd, .events = POLLIN, .revents = 0 };
		}
		if (rec_active) {
			idx_rec = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = er.rb_fd, .events = POLLIN, .revents = 0 };
		}
		if (log_fd >= 0) {
			idx_log = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = log_fd, .events = POLLIN, .revents = 0 };
		}
		int pr = poll(pfds, (nfds_t)nfds, 100);
		if (pr < 0 && errno != EINTR)
			break;
		if (idx_eb >= 0 && (pfds[idx_eb].revents & POLLIN))
			ebpf_drain(&eb, self, pdir, &cs, &ncs, &ccap, &kids, &nk, &kcap,
				   auto_learn, slots, rec_active ? &er : NULL);
		if (idx_rec >= 0 && (pfds[idx_rec].revents & POLLIN))
			ebpf_rec_drain(&er, daemon_rec_cb, slots);
		if (idx_log >= 0 && (pfds[idx_log].revents & (POLLIN | POLLHUP | POLLERR))) {
			for (;;) {
				ssize_t n = read(log_fd, lbuf + lpos, sizeof lbuf - 1 - lpos);
				if (n > 0) {
					lpos += (size_t)n;
					lbuf[lpos] = 0;
					char *st = lbuf, *nl;
					while ((nl = strchr(st, '\n'))) {
						*nl = 0;
						handle_logcat_line(st, self, pdir, auto_learn,
								   &cs, &ncs, &ccap, &kids, &nk, &kcap,
								   slots, rec_active ? &er : NULL);
						st = nl + 1;
					}
					size_t rem = lpos - (size_t)(st - lbuf);
					if (rem && st != lbuf)
						memmove(lbuf, st, rem);
					lpos = (rem < sizeof lbuf - 1) ? rem : 0;
				} else if (n == 0) {
					stop_logcat(logcat_pid, &log_fd);
					logcat_pid = -1;
					lpos = 0;
					next_logcat_ms = now_ms() + 5000;
					break;
				} else {
					if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
						break;
					stop_logcat(logcat_pid, &log_fd);
					logcat_pid = -1;
					lpos = 0;
					next_logcat_ms = now_ms() + 5000;
					break;
				}
			}
		}

		for (int i = 0; i < REC_SLOTS; i++) {
			struct recslot *s = &slots[i];
			if (!s->used)
				continue;
			if (kill((pid_t)s->tgid, 0) < 0 && errno == ESRCH) {
				if (s->confirmed || s->refine)
					slot_finalize(slots, s, rec_active ? &er : NULL, pdir);
				else
					slot_drop(slots, s, rec_active ? &er : NULL, "exit");
				continue;
			}
			if (!s->confirmed && nowm >= s->confirm_deadline_ms) {
				slot_drop(slots, s, rec_active ? &er : NULL, "confirm_timeout");
				continue;
			}
			if (nowm >= s->end_ms) {
				if (s->confirmed || s->refine)
					slot_finalize(slots, s, rec_active ? &er : NULL, pdir);
				else
					slot_drop(slots, s, rec_active ? &er : NULL, "timeout");
				continue;
			}
			if (nowm - s->last_scan_ms >= SCAN_INTERVAL_MS) {
				scan_pid_paths((int)s->tgid);
				s->last_scan_ms = nowm;
			}
		}
	}

	for (int i = 0; i < REC_SLOTS; i++) {
		if (slots[i].used) {
			if (rec_active)
				ebpf_rec_unwatch(&er, slots[i].tgid);
			slot_reset(&slots[i]);
		}
	}
	if (rec_active)
		ebpf_rec_close(&er);
	if (eb_active)
		ebpf_close(&eb);
	stop_logcat(logcat_pid, &log_fd);
	(void)reap_kids(kids, &nk, 0);
	log_append("daemon stop");
	return 0;
}

static void usage(void)
{
	printf("io_prefetch v2 - pure eBPF self-learning cold-start I/O engine\n"
	       "usage:\n"
	       "  io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak] [--no-ebpf]\n"
	       "  io_prefetch replay <pkg> [--profile-dir <d>]\n"
	       "  io_prefetch daemon [--profile-dir <d>] [--auto-learn] [--no-ebpf]\n"
	       "  io_prefetch confirm\n"
	       "  io_prefetch --help\n"
	       "record=filemap eBPF (fallback tracefs) + v2 profile fusion; replay=io_uring + PSI budget\n"
	       "daemon=task_rename eBPF trigger + %dx%dms pre-record slots + logcat confirm\n"
	       "auto-learn: uid>=%d, activity within %d ms, no ':' in process name, %d slots,\n"
	       "            %d ms capture, %d profiles LRU, discard under %lu MiB or %d extents\n"
	       "paths: profiles=%s log=%s\n",
	       REC_SLOTS, PRE_CONFIRM_MS, LEARN_UID_MIN, PRE_CONFIRM_MS, REC_SLOTS,
	       LEARN_DURATION_MS, LEARN_MAX_PROFILES,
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
