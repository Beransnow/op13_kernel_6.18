// SPDX-License-Identifier: GPL-2.0
/*
 * mc64k: does a 64K mTHP folio survive memcomp whole?
 * 4 MB anon, 64K aligned, written; folio sizes read from /proc/kpageflags (root).
 * Then MADV_PAGEOUT into memcomp tokens and one byte read per 64K chunk:
 * if memcomp stored the folio as one 16-page object and restored it as one,
 * every chunk comes back as a single 64K folio (16 pages, 1 head).
 *
 * The chunk counts are the verdict, not the data alone: exit 0 needs every chunk
 * paged out as memcomp tokens and every chunk that was a 64K folio read back as
 * one. A chunk that was not a 64K folio after the write (64K mTHP off, fragmented
 * memory) is not judged; when none was, there was nothing to test and that is a
 * failure. Exit: 1 not root, 2 wrong data, 3 round trip incomplete.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096UL
#define CH (64 * 1024UL)
#define LEN (4 * 1024 * 1024UL)
#define NCH (int)(LEN / CH)
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define KPF_COMPOUND_HEAD 15
#define KPF_COMPOUND_TAIL 16

static int pm, kf;
/* per chunk: W one 64K folio, T all memcomp tokens, o other */
static unsigned char wr[NCH], out[NCH], back[NCH];

/* the bracketed setting of 64K mTHP, for the messages */
static const char *thp64k(void)
{
	static char b[128], *l, *r;
	int fd = open("/sys/kernel/mm/transparent_hugepage/hugepages-64kB/enabled", O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof(b) - 1);

	if (fd >= 0)
		close(fd);
	if (n <= 0 || !(l = strchr(b, '[')) || !(r = strchr(l, ']')))
		return "unknown";
	*r = 0;
	return l + 1;
}

/* per 64K chunk: 16 = one whole 64K folio, else count of small/other pages */
static void survey(const char *what, unsigned char *p, unsigned char *cls)
{
	int whole = 0, tok = 0, other = 0;

	for (size_t c = 0; c < LEN; c += CH) {
		int heads = 0, tails = 0, present = 0, t = 0;

		for (size_t o = 0; o < CH; o += PG) {
			uint64_t e = 0, f = 0;

			if (pread(pm, &e, 8, ((uintptr_t)(p + c + o) / PG) * 8) != 8)
				continue;
			if (!(e >> 63)) {
				t += ((e >> 62) & 1) && (e & 31) == 30;
				continue;
			}
			present++;
			if (pread(kf, &f, 8, (e & ((1ULL << 55) - 1)) * 8) != 8)
				continue;
			heads += (f >> KPF_COMPOUND_HEAD) & 1;
			tails += (f >> KPF_COMPOUND_TAIL) & 1;
		}
		if (present == 16 && heads == 1 && tails == 15) {
			whole++;
			cls[c / CH] = 'W';
		} else if (t == 16) {
			tok++;
			cls[c / CH] = 'T';
		} else {
			other++;
			cls[c / CH] = 'o';
		}
	}
	printf("%-28s chunks: whole 64K folio %2d, all memcomp tokens %2d, other %2d (of %d)\n",
	       what, whole, tok, other, NCH);
}

/* 0 when every chunk went out as memcomp tokens and every 64K folio came back whole */
static int judge(void)
{
	int folios = 0, outside = 0, broken = 0;

	for (int c = 0; c < NCH; c++) {
		folios += wr[c] == 'W';
		outside += out[c] != 'T';
		broken += wr[c] == 'W' && back[c] != 'W';
	}
	if (outside) {
		printf("FAIL: %d of %d chunks were not paged out into memcomp\n", outside, NCH);
		return 3;
	}
	if (!folios) {
		printf("FAIL: no chunk was a 64K folio after the write (64K mTHP: %s)\n", thp64k());
		return 3;
	}
	if (broken) {
		printf("FAIL: %d of %d 64K folios did not come back whole (64K mTHP: %s)\n",
		       broken, folios, thp64k());
		return 3;
	}
	if (folios < NCH)
		printf("note: %d chunks were not a 64K folio after the write (64K mTHP: %s)\n",
		       NCH - folios, thp64k());
	return 0;
}

int main(void)
{
	unsigned char *raw, *p;
	volatile unsigned char s = 0;

	pm = open("/proc/self/pagemap", O_RDONLY);
	kf = open("/proc/kpageflags", O_RDONLY);
	if (pm < 0 || kf < 0) {
		perror("pagemap/kpageflags (needs root)");
		return 1;
	}
	raw = mmap(NULL, LEN + CH, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	p = (unsigned char *)(((uintptr_t)raw + CH - 1) & ~(CH - 1));
	madvise(p, LEN, MADV_HUGEPAGE);
	for (size_t i = 0; i < LEN; i++)
		p[i] = (unsigned char)(i * 7 + 3) ^ (unsigned char)(i >> 9);
	survey("after write", p, wr);
	for (int i = 0; i < 20; i++)
		if (madvise(p, LEN, MADV_PAGEOUT)) {
			perror("MADV_PAGEOUT");
			return 3;
		}
	survey("after MADV_PAGEOUT", p, out);
	for (size_t c = 0; c < LEN; c += CH)
		s += p[c + 5 * PG];	/* fault in the middle of each chunk */
	survey("after 1 read per chunk", p, back);
	for (size_t i = 0; i < LEN; i++)
		if (p[i] != ((unsigned char)(i * 7 + 3) ^ (unsigned char)(i >> 9))) {
			printf("WRONG DATA at %zu\n", i);
			return 2;
		}
	printf("data: every byte correct\n");
	return judge();
}
