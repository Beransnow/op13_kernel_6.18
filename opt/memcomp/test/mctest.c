// SPDX-License-Identifier: GPL-2.0
/*
 * mctest: memcomp no-swap checks, run as /init in a QEMU guest without swap.
 * Every case writes a pattern that can be regenerated, pushes the pages out
 * (MADV_PAGEOUT or memory pressure), reads them back and compares every byte:
 * 4K and 64K mTHP anon pageout, UFFDIO_MOVE of memcomp tokens (4K, 64K),
 * memfd (shmem), fork/COW, and 1400 MB written in a 1 GB guest. It ends with
 * "== mctest: N failures ==" and powers the guest off.
 *
 * Build (static, arm64) and run against an Image built with memcomp
 * (CONFIG_MEMCOMP=y, no zram; the GKI .config of a memcomp=true build will do):
 *
 *   aarch64-linux-gnu-gcc -O2 -static -o mctest mctest.c
 *   mkdir -p rd/proc rd/sys rd/dev && cp mctest rd/init
 *   (cd rd && find . | cpio -o -H newc | gzip) > rd.cpio.gz
 *   qemu-system-aarch64 -M virt -cpu max -m 1024 -smp 4 -nographic -no-reboot \
 *     -kernel Image -initrd rd.cpio.gz \
 *     -append "console=ttyAMA0 loglevel=4 rdinit=/init transparent_hugepage=always"
 *
 * UFFDIO_MOVE's destination is registered before the source is written: two
 * adjacent anonymous mappings merge into one VMA, and a large folio faulted in
 * across their boundary would already occupy the destination (EEXIST, as
 * UFFDIO_MOVE must answer), which says nothing about memcomp.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define PG 4096UL
#define MB (1024UL * 1024)

static int fails;

static void stat_line(const char *tag)
{
	char buf[256] = "";
	int fd = open("/sys/kernel/mm/memcomp/stat", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

	if (fd >= 0)
		close(fd);
	if (n > 0)
		buf[n] = 0;
	printf("  [%s] memcomp stat (logical compressed pool): %s", tag, n > 0 ? buf : "unavailable\n");
}

static unsigned long long stored(void)
{
	unsigned long long a = 0, b, c;
	FILE *f = fopen("/sys/kernel/mm/memcomp/stat", "r");

	if (f) {
		if (fscanf(f, "%llu %llu %llu", &a, &b, &c) != 3)
			a = 0;
		fclose(f);
	}
	return a;
}

/* compressible but page-unique: a seeded run in the first quarter, zeros after */
static void fill(unsigned char *p, size_t len, unsigned seed)
{
	for (size_t off = 0; off < len; off += PG) {
		uint32_t x = seed * 2654435761u ^ (uint32_t)(off / PG);

		memset(p + off, 0, PG);
		for (size_t i = 0; i < PG / 4; i += 4) {
			x ^= x << 13; x ^= x >> 17; x ^= x << 5;
			memcpy(p + off + i, &x, 4);
		}
		if ((off / PG) % 7 == 3)	/* some same-filled pages */
			memset(p + off, 0x5a, PG);
	}
}

static long verify(const unsigned char *p, size_t len, unsigned seed)
{
	static unsigned char ref[PG];

	for (size_t off = 0; off < len; off += PG) {
		uint32_t x = seed * 2654435761u ^ (uint32_t)(off / PG);

		memset(ref, 0, PG);
		for (size_t i = 0; i < PG / 4; i += 4) {
			x ^= x << 13; x ^= x >> 17; x ^= x << 5;
			memcpy(ref + i, &x, 4);
		}
		if ((off / PG) % 7 == 3)
			memset(ref, 0x5a, PG);
		if (memcmp(p + off, ref, PG))
			return (long)off;
	}
	return -1;
}

static void result(const char *name, int ok, const char *detail)
{
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", name, detail ? ": " : "", detail ? detail : "");
	if (!ok)
		fails++;
}

static void *map_aligned(size_t len, size_t align)
{
	unsigned char *p = mmap(NULL, len + align, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uintptr_t a;

	if (p == MAP_FAILED)
		return NULL;
	a = ((uintptr_t)p + align - 1) & ~(align - 1);
	return (void *)a;
}

static void write_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);

	if (fd < 0 || write(fd, val, strlen(val)) < 0)
		printf("  (cannot write %s: %s)\n", path, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static void case_pageout(const char *name, size_t len, size_t align)
{
	unsigned char *p = map_aligned(len, align);
	unsigned long long before = stored();
	char d[128];
	long bad;

	if (!p) {
		result(name, 0, "mmap");
		return;
	}
	fill(p, len, 11);
	for (int i = 0; i < 4; i++)
		madvise(p, len, MADV_PAGEOUT);
	stat_line(name);
	snprintf(d, sizeof(d), "stored +%llu MB", (stored() - before) / MB);
	result(name, stored() > before, d);
	bad = verify(p, len, 11);
	snprintf(d, sizeof(d), "first bad offset %ld", bad);
	result(name, bad < 0, bad < 0 ? "every byte back" : d);
	munmap(p, len);
}

static int uffd_move(const char *name, size_t len, size_t align)
{
	unsigned char *src = map_aligned(len, align), *dst = map_aligned(len, align);
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MOVE };
	struct uffdio_register reg = { 0 };
	struct uffdio_move mv = { 0 };
	unsigned long long moved = 0;
	char d[160];
	int uffd, ret = 0;
	long bad;

	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api)) {
		result(name, 0, "userfaultfd setup");
		return 1;
	}
	reg.range.start = (uintptr_t)dst;
	reg.range.len = len;
	reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	if (ioctl(uffd, UFFDIO_REGISTER, &reg)) {
		result(name, 0, "UFFDIO_REGISTER");
		return 1;
	}
	fill(src, len, 23);	/* after the registration split dst off: no large folio reaches it */
	for (int i = 0; i < 8; i++)
		madvise(src, len, MADV_PAGEOUT);
	stat_line(name);
	/* move in a loop, as a user must: a move can stop short with -EAGAIN */
	while (moved < len) {
		mv.dst = (uintptr_t)dst + moved;
		mv.src = (uintptr_t)src + moved;
		mv.len = len - moved;
		mv.mode = UFFDIO_MOVE_MODE_DONTWAKE;
		mv.move = 0;
		errno = 0;
		ret = ioctl(uffd, UFFDIO_MOVE, &mv);
		if (mv.move > 0)
			moved += mv.move;
		if (ret && errno != EAGAIN)
			break;
		if (ret && mv.move <= 0)
			break;
	}
	snprintf(d, sizeof(d), "moved %llu of %zu, last ret %d errno %d", moved, len, ret, ret ? errno : 0);
	result(name, moved == len, d);
	if (moved == len) {
		bad = verify(dst, len, 23);
		snprintf(d, sizeof(d), "first bad offset %ld", bad);
		result(name, bad < 0, bad < 0 ? "every byte back" : d);
	}
	close(uffd);
	return 0;
}

static void case_shmem(void)
{
	size_t len = 64 * MB;
	int fd = memfd_create("mctest", 0);
	unsigned char *p;
	unsigned long long before = stored();
	char d[128];
	long bad;

	if (fd < 0 || ftruncate(fd, len)) {
		result("shmem", 0, "memfd");
		return;
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	fill(p, len, 31);
	for (int i = 0; i < 4; i++)
		madvise(p, len, MADV_PAGEOUT);
	stat_line("shmem");
	snprintf(d, sizeof(d), "stored +%llu MB", (stored() - before) / MB);
	result("shmem stored", stored() > before, d);
	munmap(p, len);
	p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	bad = verify(p, len, 31);
	snprintf(d, sizeof(d), "first bad offset %ld", bad);
	result("shmem refault", bad < 0, bad < 0 ? "every byte back" : d);
	munmap(p, len);
	close(fd);
}

static void case_fork(void)
{
	size_t len = 64 * MB;
	unsigned char *p = map_aligned(len, PG);
	int st;
	pid_t pid;
	long bad;

	fill(p, len, 41);
	for (int i = 0; i < 4; i++)
		madvise(p, len, MADV_PAGEOUT);
	pid = fork();
	if (pid == 0) {
		long b = verify(p, len, 41);

		fill(p, len, 43);	/* COW: must not reach the parent */
		for (int i = 0; i < 4; i++)
			madvise(p, len, MADV_PAGEOUT);
		_exit(b < 0 && verify(p, len, 43) < 0 ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	result("fork child sees and rewrites its copy", WIFEXITED(st) && !WEXITSTATUS(st), NULL);
	bad = verify(p, len, 41);
	result("fork parent keeps its copy", bad < 0, NULL);
	munmap(p, len);
}

static void case_pressure(size_t len)
{
	unsigned char *p = map_aligned(len, PG);
	char d[160];
	long bad;

	if (!p) {
		result("pressure", 0, "mmap");
		return;
	}
	/* more than the guest's RAM, no swap: only memcomp can hold it */
	fill(p, len, 53);
	stat_line("pressure");
	bad = verify(p, len, 53);
	snprintf(d, sizeof(d), "%zu MB in a guest smaller than that, first bad %ld", len / MB, bad);
	result("pressure (no OOM, every byte back)", bad < 0, d);
	munmap(p, len);
	stat_line("pressure freed");
}

static void kmsg_scan(void)
{
	static const char *const bad_words[] = { "WARNING", "BUG", "Oops", "Bad swap", "bad page" };
	char line[1024];
	FILE *f = fopen("/dev/kmsg", "r");
	int bad = 0;

	if (!f)
		return;
	fcntl(fileno(f), F_SETFL, O_NONBLOCK);
	while (fgets(line, sizeof(line), f)) {
		char *s = strchr(line, ';');
		int hit = 0;

		for (unsigned i = 0; i < sizeof(bad_words) / sizeof(*bad_words); i++)
			hit |= !!strstr(line, bad_words[i]);
		bad += hit;
		if (hit || strstr(line, "memcomp"))
			printf("  kmsg: %s", s ? s + 1 : line);
	}
	fclose(f);
	result("kernel log has no WARNING/BUG/Oops/bad swap/bad page", !bad, NULL);
}

int main(int argc, char **argv)
{
	char buf[64] = "";
	int fd;

	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("== mctest: memcomp without swap ==\n");
	fd = open("/sys/kernel/mm/memcomp/compressor", O_RDONLY);
	if (fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0)
		printf("  compressor: %s", buf);
	if (fd >= 0)
		close(fd);
	stat_line("start");
	write_file("/proc/sys/vm/overcommit_memory", "1");
	write_file("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled", "always");
	write_file("/sys/kernel/mm/transparent_hugepage/hugepages-16kB/enabled", "always");

	case_pageout("anon 4K pageout", 256 * MB, PG);
	case_pageout("anon 64K mTHP pageout", 128 * MB, 64 * 1024);
	uffd_move("UFFDIO_MOVE 4K", 1 * MB, PG);
	uffd_move("UFFDIO_MOVE 64K mTHP", 4 * MB, 64 * 1024);
	case_shmem();
	case_fork();
	case_pressure(1400 * MB);
	kmsg_scan();
	printf("== mctest: %d failures ==\n", fails);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
