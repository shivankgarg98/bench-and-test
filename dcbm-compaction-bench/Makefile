# SPDX-License-Identifier: GPL-2.0-only
#
# Userspace helpers for the compaction benchmarks: a NUMA-aware
# fragmenter and a tight-loop CPU hog.
#
# The companion kernel module (compact_alloc/) builds via its own
# Makefile against $(KDIR); see compact_alloc/Makefile.
#
# Usage:
#     make             # builds frag and hog with -O2 -Wall -Wextra
#     make clean
#

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -D_GNU_SOURCE

BINS := frag hog

all: $(BINS)

frag: frag.c
	$(CC) $(CFLAGS) -o $@ $<

hog: hog.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(BINS)

.PHONY: all clean
