# SPDX-License-Identifier: GPL-2.0-only
#
# Page-table inspection helpers.
#
# Builds the three C utilities only.  The two C++ files
# (parse-page-table.cpp, ptdump_to_page_tables.cpp) require external
# headers that are not present in this repository (see README.md);
# they are kept here as source-only references and are not built.
#
# Usage:
#     make             # builds dump-page-table, dump-pagetable-pte, fragmentor
#     make clean
#

CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra

BINS := dump-page-table dump-pagetable-pte fragmentor

all: $(BINS)

dump-page-table: dump-page-table.c
	$(CC) $(CFLAGS) -o $@ $<

dump-pagetable-pte: dump-pagetable-pte.c
	$(CC) $(CFLAGS) -o $@ $<

fragmentor: fragmentor.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(BINS)

.PHONY: all clean
