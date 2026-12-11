// SPDX-License-Identifier: GPL-2.0
/*
 * uffddbg: where UFFDIO_MOVE over memcomp tokens stops, and what the PTEs are there (pagemap:
 * present, none, or swap type/offset -- memcomp tokens are swap type 30). Run as /init in QEMU
 * as mctest.c is. Its CONTROL case writes the source before registering the destination: the two
 * adjacent mappings are one VMA then, a 16K mTHP straddles their boundary and 2 destination pages
 * are populated before the move, which UFFDIO_MOVE rightly answers with EEXIST. That was the
 * "EAGAIN then EEXIST" seen with memcomp on 6.6 and 6.18 at first: the test's, not memcomp's.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PG 4096UL
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static int pm = -1;

static const char *pte(void *a, char *b)
{
	uint64_t e = 0;

	pread(pm, &e, 8, ((uintptr_t)a / PG) * 8);
	if (e >> 63)
		sprintf(b, "present");
	else if ((e >> 62) & 1)
		sprintf(b, "swap type %d off %#llx", (int)(e & 31), (unsigned long long)((e >> 5) & ((1ULL << 50) - 1)));
	else
		sprintf(b, "none");
	return b;
}

static void *map_aligned(size_t len, size_t align)
{
	unsigned char *p = mmap(NULL, len + align, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return (void *)(((uintptr_t)p + align - 1) & ~(align - 1));
}

static int pattern, old_order;
static void run(const char *name, size_t len, size_t align, int resident)
{
	unsigned char *src = map_aligned(len, align), *dst = map_aligned(len, align);
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MOVE };
	struct uffdio_register reg = { 0 };
	struct uffdio_move mv = { 0 };
	size_t moved = 0;
	char b1[80], b2[80];
	int uffd, ret, calls = 0;

	if (old_order)
		for (size_t i = 0; i < len; i++)
			src[i] = (unsigned char)(i * 7 + 3);
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	ioctl(uffd, UFFDIO_API, &api);
	reg.range.start = (uintptr_t)dst;
	reg.range.len = len;
	reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	ioctl(uffd, UFFDIO_REGISTER, &reg);
	for (size_t i = 0; i < len; i++)
		src[i] = (unsigned char)(i * 7 + 3);
	if (pattern)	/* mctest's: same-filled every 7th page, zero-filled tails */
		for (size_t off = 0; off < len; off += PG) {
			memset(src + off + PG / 4, 0, PG - PG / 4);
			if ((off / PG) % 7 == 3)
				memset(src + off, 0x5a, PG);
		}
	for (int i = 0; i < 8; i++)
		madvise(src, len, MADV_PAGEOUT);
	if (resident)	/* fault the first page of every 64K back: its span becomes resident */
		for (size_t o = 0; o < len; o += 65536)
			(void)*(volatile unsigned char *)(src + o + PG);
	{
		int busy = 0;

		for (size_t o = 0; o < len; o += PG)
			busy += strcmp(pte(dst + o, b1), "none") != 0;
		printf("== %s: len %zu align %zu resident %d (dst pages not empty before the move: %d)\n",
		       name, len, align, resident, busy);
	}
	for (size_t o = 0; o < len; o += PG * 16)
		printf("  src+%#zx: %s\n", o, pte(src + o, b1));
	while (moved < len && calls < 10000) {
		mv.dst = (uintptr_t)dst + moved;
		mv.src = (uintptr_t)src + moved;
		mv.len = len - moved;
		mv.mode = UFFDIO_MOVE_MODE_DONTWAKE;
		mv.move = 0;
		errno = 0;
		ret = ioctl(uffd, UFFDIO_MOVE, &mv);
		calls++;
		if (ret)
			printf("  call %d at +%#zx: ret %d errno %d moved %lld | src %s | dst %s\n", calls, moved, ret, errno,
			       (long long)mv.move, pte(src + moved, b1), pte(dst + moved, b2));
		if (mv.move > 0)
			moved += mv.move;
		if (ret && errno != EAGAIN)
			break;
	}
	printf("  moved %zu of %zu in %d calls\n", moved, len, calls);
	if (moved < len)
		for (size_t o = moved > 8 * PG ? moved - 8 * PG : 0; o < moved + 8 * PG && o < len; o += PG)
			printf("    +%#zx src %s | dst %s\n", o, pte(src + o, b1), pte(dst + o, b2));
	else {
		size_t bad = len;

		for (size_t i = 0; i < len; i++)
			if (dst[i] != (pattern && (i / PG) % 7 == 3 ? 0x5a : pattern && i % PG >= PG / 4 ? 0 :
				       (unsigned char)(i * 7 + 3))) {
				bad = i;
				break;
			}
		printf("  verify: %s (first bad %zu)\n", bad == len ? "ok" : "BAD", bad);
	}
	close(uffd);
}

int main(void)
{
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	setvbuf(stdout, NULL, _IONBF, 0);
	pm = open("/proc/self/pagemap", O_RDONLY);
	{
		int f = open("/sys/kernel/mm/transparent_hugepage/hugepages-16kB/enabled", O_WRONLY);

		write(f, "always", 6);
		close(f);
	}
	old_order = 1;
	run("CONTROL 16K mTHP on, src written before dst registered", 1 << 20, PG, 0);
	old_order = 0;
	pattern = 1;
	run("4K folios, same-filled pages", 1 << 20, PG, 0);
	pattern = 0;
	run("4K folios", 1 << 20, PG, 0);
	int fd = open("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled", O_WRONLY);
	write(fd, "always", 6);
	close(fd);
	run("64K mTHP", 1 << 20, 65536, 0);
	run("64K mTHP, spans resident", 1 << 20, 65536, 1);
	pattern = 1;
	run("64K mTHP, same-filled pages", 1 << 20, 65536, 0);
	reboot(RB_POWER_OFF);
	return 0;
}
