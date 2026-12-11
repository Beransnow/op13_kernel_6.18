// SPDX-License-Identifier: GPL-2.0
/*
 * uffd64k: the 6.6 phone test (other_patch/memcomp/bench/uffd-large-folio-phone.md) on 6.18.
 * 1 MB anon, MADV_HUGEPAGE (64K mTHP), pattern, MADV_PAGEOUT into memcomp tokens, then
 * UFFDIO_MOVE in 64 KB chunks, each retried on EAGAIN; then every destination byte is read back.
 * Reading a destination page that was never filled would block in the userfault: the reader is
 * a child with a timeout, so a hang is reported, not suffered.
 * Layouts: "adjacent" maps src and dst next to each other and writes src before registering dst
 * (the 6.6 test's order); "apart" puts a guard page between them and registers dst first.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define CH (64 * 1024UL)
#define LEN (1024 * 1024UL)
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static int pm;

static int kind(void *a)	/* 'P' present, 'T' memcomp token (swap type 30), 's' other swap, '-' none */
{
	uint64_t e = 0;

	pread(pm, &e, 8, ((uintptr_t)a / PG) * 8);
	if (e >> 63)
		return 'P';
	if ((e >> 62) & 1)
		return (e & 31) == 30 ? 'T' : 's';
	return '-';
}

static unsigned char pat(size_t i)
{
	return (unsigned char)(i * 7 + 3);
}

static int run(int apart, size_t shift, int pageout)
{
	unsigned char *base, *src, *dst;
	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_MOVE };
	struct uffdio_register reg = { 0 };
	int uffd, fails = 0, tokens = 0;
	size_t gap = apart ? CH : 0, c;
	char map[LEN / PG + 1];

	/* one reservation, 64K aligned: dst first, then src right after it (or after a guard) */
	base = mmap(NULL, 2 * LEN + gap + 2 * CH, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	base = (unsigned char *)(((uintptr_t)base + CH - 1) & ~(CH - 1));
	dst = mmap(base + shift, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	src = mmap(dst + LEN + gap, LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	madvise(src, LEN, MADV_HUGEPAGE);
	madvise(dst, LEN, MADV_HUGEPAGE);
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api)) {
		perror("userfaultfd");
		return 1;
	}
	reg.range.start = (uintptr_t)dst;
	reg.range.len = LEN;
	reg.mode = UFFDIO_REGISTER_MODE_MISSING;
	if (!apart)
		for (size_t i = 0; i < LEN; i++)
			src[i] = pat(i);
	if (ioctl(uffd, UFFDIO_REGISTER, &reg)) {
		perror("UFFDIO_REGISTER");
		return 1;
	}
	if (apart)
		for (size_t i = 0; i < LEN; i++)
			src[i] = pat(i);
	for (int i = 0; pageout && i < 20; i++)
		madvise(src, LEN, MADV_PAGEOUT);
	for (size_t o = 0; o < LEN; o += PG)
		tokens += kind(src + o) == 'T';
	if (pageout && tokens != LEN / PG) {
		printf("  MADV_PAGEOUT left %d of %d pages outside memcomp\n", (int)(LEN / PG) - tokens,
		       (int)(LEN / PG));
		fails++;
	}
	{
		int busy = 0;

		for (size_t o = 0; o < LEN; o += PG)
			busy += kind(dst + o) != '-';
		printf("== %s, %s, %s: src memcomp tokens %d/256, dst pages not empty before moving %d\n",
		       apart ? "apart (guard, dst registered first)" : "adjacent (6.6 order)",
		       shift ? "misaligned 48K" : "64K-aligned", pageout ? "paged out" : "present",
		       tokens, busy);
	}
	for (c = 0; c < LEN; c += CH) {
		size_t done = 0;
		int tries = 0;

		while (done < CH && tries < 50) {
			struct uffdio_move mv = { .dst = (uintptr_t)dst + c + done, .src = (uintptr_t)src + c + done,
						  .len = CH - done, .mode = UFFDIO_MOVE_MODE_DONTWAKE };
			int ret = ioctl(uffd, UFFDIO_MOVE, &mv);
			int err = ret ? errno : 0;

			tries++;
			if (mv.move > 0)
				done += mv.move;
			if (ret && err != EAGAIN) {
				printf("  chunk %2zu: %s after %zu bytes\n", c / CH, strerror(err), done);
				break;
			}
			if (ret)
				printf("  chunk %2zu: EAGAIN after %zu bytes, retrying\n", c / CH, done);
		}
		if (done != CH)
			fails++;
	}
	for (size_t o = 0; o < LEN; o += PG)
		map[o / PG] = kind(dst + o);
	map[LEN / PG] = 0;
	/* read every destination byte in a child: a never-filled page blocks in the userfault */
	pid_t pid = fork();
	int st = 0, t = 0;
	pid_t w;

	if (pid < 0) {
		perror("fork");
		fails++;
		goto out;
	}
	if (!pid) {
		for (size_t i = 0; i < LEN; i++)
			if (dst[i] != pat(i))
				_exit(2);
		_exit(0);
	}
	/* the child is reaped here and nowhere else, and its status is only read after a successful
	 * wait: a wait that fails is a failure, never a pass (st = 0 would read as "exited 0") */
	while (t < 50 && !(w = waitpid(pid, &st, WNOHANG))) {
		usleep(100000);
		t++;
	}
	if (!w) {
		kill(pid, SIGKILL);
		waitpid(pid, &st, 0);
		printf("  read-back: BLOCKED (a destination page was never filled)\n");
		fails++;
	} else if (w < 0) {
		printf("  read-back: WAIT FAILED (%s)\n", strerror(errno));
		kill(pid, SIGKILL);	/* a reader stuck in the userfault must not outlive the test */
		waitpid(pid, NULL, 0);
		fails++;
	} else if (WIFEXITED(st) && !WEXITSTATUS(st)) {
		printf("  read-back: every byte correct\n");
	} else if (WIFSIGNALED(st)) {
		printf("  read-back: reader killed by signal %d\n", WTERMSIG(st));
		fails++;
	} else {
		printf("  read-back: WRONG DATA\n");
		fails++;
	}
out:
	if (fails)
		printf("  dst after the moves: %s\n", map);
	printf("  result: %s (%d chunk/read failures)\n", fails ? "FAIL" : "PASS", fails);
	close(uffd);
	return fails;
}

int main(void)
{
	int f = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	pm = open("/proc/self/pagemap", O_RDONLY);
	{
		char b[64] = "";
		int fd = open("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled", O_RDONLY);

		read(fd, b, sizeof(b) - 1);
		close(fd);
		printf("64K mTHP: %s", b);
	}
	for (int r = 0; r < 3; r++)
		for (int po = 1; po >= 0; po--)
			for (int sh = 0; sh < 2; sh++)
				for (int ap = 0; ap < 2; ap++)
					f += run(ap, sh ? 48 * 1024 : 0, po);
	printf("== total failures: %d\n", f);
	return f != 0;
}
