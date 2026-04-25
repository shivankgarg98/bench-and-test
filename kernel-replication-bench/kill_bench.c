// SPDX-License-Identifier: GPL-2.0-only
/*
 * kill_bench - measure SIGUSR1 round-trip latency.
 *
 * Forks a child that installs a SIGUSR1 handler (which exits cleanly)
 * and then spins in a tight loop.  The parent times the cost of:
 *
 *   kill(child, SIGUSR1)  +  child.exit  +  parent.wait
 *
 * via gettimeofday() bracketed around the parent's send-and-reap
 * sequence.  This captures the kernel cost of signal delivery, signal
 * handling, exit, and reap, dominated by the signal path on a quiet
 * system.
 *
 * Prints one line:
 *     kill us=<elapsed_us> n=1
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>

static double now_us(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (double)t.tv_sec * 1e6 + (double)t.tv_usec;
}

static void sigusr1_handler(int sig)
{
	(void)sig;
	_exit(0);
}

int main(void)
{
	pid_t pid;
	double t0, t1;

	if (signal(SIGUSR1, sigusr1_handler) == SIG_ERR) {
		perror("signal");
		return 1;
	}

	pid = (pid_t)syscall(SYS_fork);
	if (pid < 0) {
		perror("fork");
		return 1;
	}
	if (pid == 0) {
		/* child: spin until SIGUSR1 fires the handler */
		while (1)
			;
	}

	t0 = now_us();
	if (kill(pid, SIGUSR1) < 0) {
		perror("kill");
		return 1;
	}
	(void)wait(NULL);
	t1 = now_us();

	printf("kill us=%.1f n=1\n", t1 - t0);
	return 0;
}
