// SPDX-License-Identifier: GPL-2.0
/*
 * mc64k: does a 64K mTHP folio survive memcomp whole?
 * 4 MB anon, 64K aligned, written; folio sizes read from /proc/kpageflags (root).
 * Then MADV_PAGEOUT into memcomp tokens and one byte read per 64K chunk:
 * if memcomp stored the folio as one 16-page object and restored it as one,
 * every chunk comes back as a single 64K folio (16 pages, 1 head).
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096UL
#define CH (64 * 1024UL)
#define LEN (4 * 1024 * 1024UL)
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#define KPF_COMPOUND_HEAD 15
#define KPF_COMPOUND_TAIL 16

static int pm, kf;

/* per 64K chunk: 16 = one whole 64K folio, else count of small/other pages */
static void survey(const char *what, unsigned char *p)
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
		if (present == 16 && heads == 1 && tails == 15)
			whole++;
		else if (t == 16)
			tok++;
		else
			other++;
	}
	printf("%-28s chunks: whole 64K folio %2d, all memcomp tokens %2d, other %2d (of %lu)\n",
	       what, whole, tok, other, LEN / CH);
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
	survey("after write", p);
	for (int i = 0; i < 20; i++)
		madvise(p, LEN, MADV_PAGEOUT);
	survey("after MADV_PAGEOUT", p);
	for (size_t c = 0; c < LEN; c += CH)
		s += p[c + 5 * PG];	/* fault in the middle of each chunk */
	survey("after 1 read per chunk", p);
	for (size_t i = 0; i < LEN; i++)
		if (p[i] != ((unsigned char)(i * 7 + 3) ^ (unsigned char)(i >> 9))) {
			printf("WRONG DATA at %zu\n", i);
			return 2;
		}
	printf("data: every byte correct\n");
	return 0;
}
