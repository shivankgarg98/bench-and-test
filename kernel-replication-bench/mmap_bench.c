// SPDX-License-Identifier: GPL-2.0-only
/*
 * mmap_bench - measure mmap()/munmap() cost.
 *
 * Loops mmap(PAGE_SIZE) + munmap() N times via the raw syscalls
 * (bypassing libc wrappers) and prints the wall-clock cost.  Two
 * variants:
 *   --plain    MAP_SHARED|MAP_ANON                 (no extra cost)
 *   --locked   MAP_SHARED|MAP_ANON|MAP_LOCKED      (page is mlocked,
 *              so the kernel does the rlimit / accounting work in the
 *              syscall path)
 *
 * The --locked variant reproduces the difference one would expect
 * when a workload uses MAP_LOCKED for latency-sensitive memory; the
 * delta between the two is a useful proxy for the "is mlock cheap on
 * this kernel?" question.
 *
 * Prints one line:
 *     mmap:<plain|locked> us=<elapsed_us> n=<iterations>
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#define ITERS		1024
#define MMAP_BYTES	4096UL

static double now_us(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (double)t.tv_sec * 1e6 + (double)t.tv_usec;
}

static int run(int locked)
{
	int flags = MAP_SHARED | MAP_ANON | (locked ? MAP_LOCKED : 0);
	double t0, t1;
	int i;

	t0 = now_us();
	for (i = 0; i < ITERS; i++) {
		void *p = (void *)syscall(SYS_mmap, NULL, MMAP_BYTES,
					  PROT_READ | PROT_WRITE,
					  flags, -1, 0);
		if (p == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		if (syscall(SYS_munmap, p, MMAP_BYTES) < 0) {
			perror("munmap");
			return 1;
		}
	}
	t1 = now_us();

	printf("mmap:%s us=%.1f n=%d\n",
	       locked ? "locked" : "plain", t1 - t0, ITERS);
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = (argc > 1) ? argv[1] : "--plain";

	if (!strcmp(mode, "--plain"))
		return run(0);
	if (!strcmp(mode, "--locked"))
		return run(1);

	fprintf(stderr, "usage: %s [--plain|--locked]\n", argv[0]);
	return 1;
}
