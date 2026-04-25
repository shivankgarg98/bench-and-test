// SPDX-License-Identifier: GPL-2.0-only
/*
 * fork - measure SYS_fork latency, both single-shot and 1024-iteration.
 *
 * Calls SYS_fork directly (bypassing the libc fork() wrapper, which on
 * glibc additionally fiddles with malloc/atfork lists) so the number
 * we report is closer to the kernel-only cost of a fork.
 *
 * Two modes:
 *   --single   one fork, parent waits for child (default).
 *   --bulk     1024 forks; parent does NOT wait.  Measures the cost of
 *              creating processes back-to-back when none of them block
 *              the parent.
 *
 * Prints one line, parser-friendly:
 *     fork:<single|bulk> us=<elapsed_us> n=<iterations>
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>

#define BULK_ITERS 1024

static double now_us(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (double)t.tv_sec * 1e6 + (double)t.tv_usec;
}

static int run_single(void)
{
	double t0 = now_us();
	pid_t pid = (pid_t)syscall(SYS_fork);

	if (pid > 0) {
		(void)wait(NULL);
	} else if (pid == 0) {
		_exit(0);
	} else {
		perror("fork");
		return 1;
	}
	printf("fork:single us=%.1f n=1\n", now_us() - t0);
	return 0;
}

static int run_bulk(void)
{
	double t0 = now_us();
	int i;

	for (i = 0; i < BULK_ITERS; i++) {
		pid_t pid = (pid_t)syscall(SYS_fork);

		if (pid == 0)
			_exit(0);
		if (pid < 0) {
			perror("fork");
			return 1;
		}
		/* Intentionally do NOT wait().  Children become zombies
		 * the parent will reap below, but the timed window only
		 * captures the cost of N forks, not N waits. */
	}
	printf("fork:bulk us=%.1f n=%d\n", now_us() - t0, BULK_ITERS);
	while (wait(NULL) > 0)
		;
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode = (argc > 1) ? argv[1] : "--single";

	if (!strcmp(mode, "--single"))
		return run_single();
	if (!strcmp(mode, "--bulk"))
		return run_bulk();

	fprintf(stderr, "usage: %s [--single|--bulk]\n", argv[0]);
	return 1;
}
