// SPDX-License-Identifier: GPL-2.0-only
/*
 * test-move-measure-hugetlb - migrate 2MB hugetlb pages between
 * NUMA nodes and measure move_pages(2) wall time.
 *
 * Rationale: anon allocations advised with MADV_HUGEPAGE do not
 * reliably collapse to 2MB pages by the time the test runs
 * (khugepaged scans periodically), so the migration ends up walking
 * many base pages instead of a few large folios and hides any
 * large-folio benefit.  Explicit 2MB hugetlb pages give a clean
 * order-9 migration through migrate_pages(), which is exactly the
 * folio_mc_copy() / folio_copy() call site under test.
 *
 * Prereq: enough 2MB hugepages reserved on the source node.  The
 * driver script reserves them via
 * /sys/devices/system/node/nodeN/hugepages/hugepages-2048kB/nr_hugepages
 * before each run.
 *
 * Usage: test-move-measure-hugetlb <num_pages> <src_node> <dst_node>
 *
 * Cache-cold: we stream-read a 2 GiB victim buffer between touching
 * the hugetlb pages and calling move_pages(), so the source folios
 * are not in any level of the CPU cache hierarchy when the kernel
 * starts copying.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <numa.h>
#include <numaif.h>
#include <unistd.h>
#include <time.h>
#include <stdint.h>
#include <errno.h>
#include <sys/mman.h>
#include <linux/mman.h>

#define HP_SIZE (2UL * 1024 * 1024)
#define FLUSH_BYTES (2UL * 1024 * 1024 * 1024)
#define FLUSH_STRIDE 64
#define CACHELINE 64

/*
 * Fully dirty a hugepage: write one non-zero value per cache line.
 *
 * Touching only the first byte (addr[i][0] = x) is not enough when the
 * source is CXL.mem: on some Zen 5 + CXL configurations move_pages()
 * takes a fast path that skips the data copy for clean/zero hugepages,
 * because the physical cache-line dirty bits never travelled back over
 * the CXL link. Writing every cache line in every hugepage removes
 * that ambiguity: every line is dirty, has a distinct non-zero value,
 * and the kernel has no choice but to actually move the data.
 *
 * The per-line value is derived from (page_idx, offset) so it is also
 * unique across the whole region, which makes misdirected copies easy
 * to notice if they ever happen.
 */
static void dirty_hugepage(void *page, unsigned long page_idx)
{
	unsigned long *p = (unsigned long *)page;
	unsigned long i, n = HP_SIZE / CACHELINE;

	for (i = 0; i < n; i++)
		p[(i * CACHELINE) / sizeof(unsigned long)] =
			0xdead000000000000UL | (page_idx << 20) | i;
}

static unsigned long long ns_now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000000000ULL +
	       (unsigned long long)t.tv_nsec;
}

static char *g_flush_buf;
static size_t g_flush_bytes;

static void flush_caches(void)
{
	volatile unsigned char sink = 0;
	size_t i;

	for (i = 0; i < g_flush_bytes; i += FLUSH_STRIDE)
		sink ^= g_flush_buf[i];
	(void)sink;
}

int main(int argc, char **argv)
{
	unsigned long num_pages;
	int src_node, tgt_node;
	int *status_array, *nodes_array;
	char *page_base;
	void **addr;
	unsigned long i;
	unsigned long nodemask;
	unsigned long long before, after;
	double time_s;
	long rc;

	if (argc != 4) {
		fprintf(stderr,
			"usage: %s <num_pages> <src_node> <dst_node>\n",
			argv[0]);
		return 1;
	}

	num_pages = (unsigned long)atol(argv[1]);
	src_node = atoi(argv[2]);
	tgt_node = atoi(argv[3]);

	fprintf(stderr,
		"pid %u: hugetlb 2MB src=%d dst=%d num_pages=%lu (%lu MB)\n",
		getpid(), src_node, tgt_node, num_pages,
		num_pages * HP_SIZE / (1024 * 1024));

	status_array = calloc(num_pages, sizeof(int));
	nodes_array = calloc(num_pages, sizeof(int));
	addr = calloc(num_pages, sizeof(void *));

	/*
	 * Allocate and fault the flush buffer BEFORE applying
	 * set_mempolicy(MPOL_BIND, src_node) for the hugetlb
	 * allocation. This keeps the flush buffer on the process's
	 * original node policy (default-local, which should be
	 * node 0 on this pinned workload), avoiding two pitfalls:
	 *
	 *   - we don't want the flush buffer on src_node when
	 *     src_node is a slow tier (CXL); reading 2 GiB of CXL
	 *     between the migration and the timed call would both
	 *     hold the CXL link busy and is not what "flush local
	 *     cache" means.
	 *   - we don't want the flush buffer to contend with the
	 *     destination folio allocation either.
	 */
	g_flush_bytes = FLUSH_BYTES;
	g_flush_buf = aligned_alloc(FLUSH_STRIDE, g_flush_bytes);
	if (!status_array || !nodes_array || !addr || !g_flush_buf) {
		fprintf(stderr, "allocation failed\n");
		return 1;
	}
	/* Fault it in (commits to whatever current policy says). */
	memset(g_flush_buf, 0x5a, g_flush_bytes);

	/*
	 * Now bind policy to src node for the hugetlb mmap.
	 */
	nodemask = 1UL << src_node;
	if (set_mempolicy(MPOL_BIND, &nodemask, sizeof(nodemask) * 8) < 0) {
		perror("set_mempolicy");
		return 1;
	}

	page_base = mmap(NULL, HP_SIZE * num_pages, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
			 MAP_HUGE_2MB, -1, 0);
	if (page_base == MAP_FAILED) {
		fprintf(stderr,
			"mmap MAP_HUGETLB failed: %s\n"
			"Hint: reserve 2MB hugepages first, e.g.\n"
			"  echo %lu > /proc/sys/vm/nr_hugepages\n",
			strerror(errno), num_pages);
		return 1;
	}

	/*
	 * Fault in and fully dirty every hugepage WHILE the MPOL_BIND
	 * policy is still active. Hugetlb mmap is lazy: pages are
	 * allocated at first-touch, not at mmap time. Resetting the
	 * policy before we touch all pages lets subsequent faults pick
	 * a different node, which silently puts our "source" data on
	 * the wrong NUMA node and makes the migration test bogus.
	 */
	for (i = 0; i < num_pages; i++) {
		addr[i] = page_base + i * HP_SIZE;
		dirty_hugepage(addr[i], i);
		nodes_array[i] = tgt_node;
	}

	/*
	 * Only now, after all hugepages are faulted into src_node,
	 * reset the process memory policy so the destination folio
	 * allocations inside move_pages() are not constrained to
	 * src_node.
	 */
	if (set_mempolicy(MPOL_DEFAULT, NULL, 0) < 0)
		perror("warn: set_mempolicy(MPOL_DEFAULT)");

	/* Verify the pages are on the source node. */
	rc = move_pages(0, num_pages, addr, NULL, status_array, 0);
	if (rc < 0) {
		perror("move_pages verify");
		return 1;
	}
	{
		unsigned long wrong = 0;

		for (i = 0; i < num_pages; i++)
			if (status_array[i] != src_node) {
				if (wrong < 4)
					fprintf(stderr,
						"WARN page %lu on node %d (wanted %d)\n",
						i, status_array[i], src_node);
				wrong++;
			}
		if (wrong)
			fprintf(stderr,
				"WARN: %lu/%lu pages NOT on src node %d\n",
				wrong, num_pages, src_node);
	}

	/* Kick the source folios out of the local cache hierarchy. */
	flush_caches();

	before = ns_now();
	rc = move_pages(0, num_pages, addr, nodes_array, status_array,
			MPOL_MF_MOVE);
	after = ns_now();

	if (rc < 0) {
		perror("move_pages");
		return 1;
	}
	if (rc > 0)
		fprintf(stderr, "move_pages: %ld pages didn't migrate\n", rc);

	/* How many pages actually landed on the target node? */
	{
		unsigned long moved = 0;

		for (i = 0; i < num_pages; i++)
			if (status_array[i] == tgt_node)
				moved++;
		if (moved != num_pages)
			fprintf(stderr,
				"WARN: only %lu/%lu pages landed on dst node %d\n",
				moved, num_pages, tgt_node);
	}

	time_s = (double)(after - before) / 1e9;

	{
		double total_gb =
			(double)num_pages * HP_SIZE / (1024.0 * 1024.0 * 1024.0);

		printf("time_spent: %15.9f seconds, pages: %lu, throughput %0.2f GB/s\n",
		       time_s, num_pages, total_gb / time_s);
	}

	return 0;
}
