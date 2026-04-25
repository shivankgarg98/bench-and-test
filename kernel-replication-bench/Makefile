# SPDX-License-Identifier: GPL-2.0-only
#
# Tiny syscall microbenchmarks.  Each binary issues one or more raw
# syscalls in a tight loop (bypassing libc wrappers) and prints
# wall-time + iteration count on stdout.
#
# Usage:
#     make             # builds all of fork mmap_bench open_close mount_bench kill_bench
#     make clean
#

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -D_GNU_SOURCE

BINS := fork mmap_bench open_close mount_bench kill_bench

all: $(BINS)

fork: fork.c
	$(CC) $(CFLAGS) -o $@ $<

mmap_bench: mmap_bench.c
	$(CC) $(CFLAGS) -o $@ $<

open_close: open_close.c
	$(CC) $(CFLAGS) -o $@ $<

mount_bench: mount_bench.c
	$(CC) $(CFLAGS) -o $@ $<

kill_bench: kill_bench.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(BINS)

.PHONY: all clean
