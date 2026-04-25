// SPDX-License-Identifier: GPL-2.0-only
/*
 * open_close - measure open() + close() pair cost.
 *
 * Loops open("/dev/null", O_RDONLY) + close() N times via the raw
 * syscalls (bypassing libc wrappers).  /dev/null is a stable, very
 * fast char device, so the timing is dominated by the kernel's
 * file_struct allocation, FD installation, and dentry lookup
 * fast-path rather than by any real I/O.
 *
 * Prints one line:
 *     open_close us=<elapsed_us> n=<iterations>
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/time.h>

#define ITERS 1024

static double now_us(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (double)t.tv_sec * 1e6 + (double)t.tv_usec;
}

int main(void)
{
	int i;
	double t0 = now_us();

	for (i = 0; i < ITERS; i++) {
		long fd = syscall(SYS_open, "/dev/null", O_RDONLY);

		if (fd < 0) {
			perror("open");
			return 1;
		}
		if (syscall(SYS_close, fd) < 0) {
			perror("close");
			return 1;
		}
	}
	printf("open_close us=%.1f n=%d\n", now_us() - t0, ITERS);
	return 0;
}
