// SPDX-License-Identifier: GPL-2.0-only
/*
 * mount_bench - measure a single mount(proc) syscall.
 *
 * Mounts procfs onto /tmp/procfs_mount_tst once, times the mount
 * call (bypassing libc wrappers), unmounts and removes the
 * directory.  This is a heavyweight syscall (mounts a brand-new
 * superblock) so the per-call cost is dominated by kernel work and
 * is more sensitive to lock contention / dcache behaviour than the
 * cheap open/close path.
 *
 * Run as root (mount() requires CAP_SYS_ADMIN).
 *
 * Prints one line:
 *     mount us=<elapsed_us> n=1
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>

#define MOUNT_PATH "/tmp/procfs_mount_tst"

static double now_us(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return (double)t.tv_sec * 1e6 + (double)t.tv_usec;
}

int main(void)
{
	double t0, t1;
	long ret;

	if (mkdir(MOUNT_PATH, 0700) == -1) {
		perror("mkdir " MOUNT_PATH);
		return 1;
	}

	t0 = now_us();
	ret = syscall(SYS_mount, "proc", MOUNT_PATH, "proc", 0UL, NULL);
	t1 = now_us();

	if (ret == -1) {
		perror("mount " MOUNT_PATH);
		rmdir(MOUNT_PATH);
		return 1;
	}

	if (umount(MOUNT_PATH) < 0)
		perror("warn: umount " MOUNT_PATH);
	if (rmdir(MOUNT_PATH) < 0)
		perror("warn: rmdir " MOUNT_PATH);

	printf("mount us=%.1f n=1\n", t1 - t0);
	return 0;
}
