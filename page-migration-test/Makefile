# SPDX-License-Identifier: GPL-2.0-only
#
# Userspace move_pages(2) benchmark tools.
#
# Usage:
#     make             # builds both binaries with -O2 -Wall -Wextra
#     make clean
#

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -D_GNU_SOURCE
LDLIBS  := -lnuma

BINS := test-move-measure-hugetlb test-page-move-mthp

all: $(BINS)

test-move-measure-hugetlb: test-move-measure-hugetlb.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

test-page-move-mthp: test-page-move-mthp.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS) -lm

clean:
	rm -f $(BINS)

.PHONY: all clean
