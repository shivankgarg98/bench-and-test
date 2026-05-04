// SPDX-License-Identifier: GPL-2.0-only
/*
 * hog - tight-loop CPU consumer for "busy-mode" compaction benchmarks.
 *
 * Increments a counter as fast as possible (the asm clobber stops the
 * compiler from optimising the body away) until SIGTERM / SIGINT, then
 * writes the final count to the path passed in argv[1] (default
 * /dev/stderr).
 *
 * The counter value is the comparison metric: a baseline run gets
 * COUNT_baseline iterations in the same wall-clock window that a
 * patched run gets COUNT_patched.  COUNT_patched > COUNT_baseline ==>
 * the kernel handed back more CPU to the competing workload during
 * compaction (e.g. because the migration data path was offloaded to
 * a DMA engine instead of memcpy on the same CPU).
 *
 * Pin to a single CPU with `taskset -c <CPU>` so the comparison is
 * one-CPU-vs-one-CPU.  The driver scripts in this directory do this.
 *
 * Usage:
 *     taskset -c <CPU> hog [<output_path>]
 */
#include <stdio.h>
#include <signal.h>
#include <stdint.h>

static volatile int run = 1;

static void stop(int s) { (void)s; run = 0; }

int main(int argc, char **argv)
{
	const char *out = (argc > 1) ? argv[1] : "/dev/stderr";
	uint64_t c = 0;

	signal(SIGTERM, stop);
	signal(SIGINT,  stop);

	while (run) {
		c++;
		__asm__ volatile("" : "+r"(c));
	}

	FILE *f = fopen(out, "w");
	if (f) {
		fprintf(f, "%lu\n", c);
		fclose(f);
	}
	return 0;
}
