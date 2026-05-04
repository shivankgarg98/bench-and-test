// SPDX-License-Identifier: GPL-2.0-only
/*
 * frag - hugepage-grain fragmenter for compaction benchmarks.
 *
 * Allocates TARGET_MB of anonymous memory on the current task's NUMA
 * policy, then for each 2 MB region inside it, frees FREE_PCT% of the
 * 4 KB sub-pages (evenly spaced via MADV_DONTNEED).  The leftover
 * pinned pages prevent the buddy allocator from reconstructing
 * order-9 blocks, so the next caller that asks for an order-9 page
 * (e.g. by writing nr_hugepages or running compact_alloc.ko) is
 * forced to invoke direct compaction with real page migration.
 *
 * Bind to a NUMA node via `numactl --membind=N --cpunodebind=N` before
 * launching; the fragmenter does not set its own policy.
 *
 * The process holds the still-pinned pages until SIGTERM/SIGINT.  Set
 * /proc/self/oom_score_adj to -1000 so the OOM killer prefers other
 * victims when memory gets tight in busy modes.
 *
 * Usage:
 *     frag <TARGET_MB> <FREE_PCT>
 *
 * On success prints "READY freed=<pages> pinned=<pages>" to stderr,
 * then sleeps until signalled.  Drivers should grep for "^READY " in
 * the captured stderr to know when the fragmentation is in place.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <signal.h>

#define HP		(2UL * 1024 * 1024)
#define PG_PER_HP	512

static volatile int run = 1;

static void stop(int s) { (void)s; run = 0; }

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <TARGET_MB> <FREE_PCT>\n", argv[0]);
		return 1;
	}

	size_t mb  = (size_t)atol(argv[1]);
	int    pct = atoi(argv[2]);
	if (mb < 4 || pct < 1 || pct > 99) {
		fprintf(stderr, "TARGET_MB must be >= 4 and FREE_PCT in [1, 99]\n");
		return 1;
	}

	size_t psz = (size_t)getpagesize();
	size_t bytes = (mb * 1024UL * 1024 / HP) * HP;
	size_t fph = (size_t)pct * PG_PER_HP / 100;
	if (!fph)
		fph = 1;
	size_t stride = PG_PER_HP / fph;
	if (!stride)
		stride = 1;

	signal(SIGTERM, stop);
	signal(SIGINT,  stop);

	FILE *f = fopen("/proc/self/oom_score_adj", "w");
	if (f) {
		fprintf(f, "-1000");
		fclose(f);
	}

	void *b = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
		       MAP_ANONYMOUS | MAP_PRIVATE | MAP_POPULATE, -1, 0);
	if (b == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	if (madvise(b, bytes, MADV_NOHUGEPAGE) < 0) {
		perror("madvise(MADV_NOHUGEPAGE)");
		munmap(b, bytes);
		return 1;
	}

	for (size_t o = 0; o < bytes; o += psz)
		*(volatile char *)((char *)b + o) = 1;

	size_t nhp = bytes / HP, freed = 0;
	for (size_t h = 0; h < nhp; h++) {
		char *hb = (char *)b + h * HP;
		size_t fr = 0;

		/* Forward pass: every `stride`-th sub-page. */
		for (size_t p = 0; p < PG_PER_HP && fr < fph; p += stride)
			if (!madvise(hb + p * psz, psz, MADV_DONTNEED))
				fr++;

		/* Backward pass: fill any remainder if FREE_PCT wasn't a
		 * clean fraction of PG_PER_HP. */
		for (size_t p = PG_PER_HP - 1; fr < fph && p > 0; p--)
			if ((p % stride) &&
			    !madvise(hb + p * psz, psz, MADV_DONTNEED))
				fr++;
		freed += fr;
	}

	fprintf(stderr, "READY freed=%zu pinned=%zu\n",
		freed, nhp * PG_PER_HP - freed);

	while (run)
		pause();

	munmap(b, bytes);
	return 0;
}
