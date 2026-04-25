// SPDX-License-Identifier: GPL-2.0-only
/*
 * test-page-move-mthp - measure move_pages(2) throughput on
 * mTHP-backed (anon transparent huge page) allocations of any order.
 *
 *   1. Configurable src/dst NUMA nodes on the command line, so CXL
 *      directions (e.g. 0 -> 2, 2 -> 0) can be tested in addition to
 *      DRAM <-> DRAM.
 *
 *   2. A 2 GiB cache-flush victim buffer is streamed through every
 *      level of the CPU cache between "touch the pages" and "call
 *      move_pages" so the source folios are cold by the time the
 *      kernel starts copying.  This matches realistic memory-tiering
 *      migrations where the source page has been idle for seconds.
 *
 *   3. After fault-in, verifies that mTHP was actually allocated at
 *      the requested order (via /proc/self/pagemap + /proc/kpageflags).
 *      At high orders the kernel will fall back to base pages when
 *      memory is fragmented; without this check the tool would
 *      silently report a base-page migration number.
 *
 * Prereq: the requested mTHP size must be enabled.  set-mthp.sh
 * does this on kernels with CONFIG_TRANSPARENT_HUGEPAGE_MTHP=y by
 * writing the per-order
 * /sys/kernel/mm/transparent_hugepage/hugepages-<size>/enabled file.
 *
 * Usage:
 *     test-page-move-mthp <page_count> <page_order> [src_node] [dst_node]
 *
 * Output (one line, parser-friendly):
 *     time_spent: ... seconds, pagesize: N, pages: M, throughput: X GB/s
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <inttypes.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <numa.h>
#include <numaif.h>
#include <math.h>

#define PAGE_4K (4UL * 1024)

#define FLUSH_BYTES   (2UL * 1024 * 1024 * 1024)
#define FLUSH_STRIDE  64

/* /proc/kpageflags bit for THP (KPF_THP, see include/uapi/linux/kernel-page-flags.h) */
#define KPF_THP           22
#define KPF_COMPOUND_HEAD 15

#define PFN_MASK          ((1UL << 55) - 1)
#define PRESENT_MASK      (1UL << 63)

static char *g_flush_buf;

static void flush_caches(void)
{
	volatile unsigned char sink = 0;
	size_t i;

	for (i = 0; i < FLUSH_BYTES; i += FLUSH_STRIDE)
		sink ^= g_flush_buf[i];
	(void)sink;
}

static double get_s(void)
{
	struct timeval tp;

	gettimeofday(&tp, NULL);
	return (double)tp.tv_sec + (double)tp.tv_usec * 1e-6;
}

/*
 * Return the /proc/kpageflags value for the 4K base page that backs
 * @vaddr, or 0 if anything goes wrong.
 */
static uint64_t read_kpf(int pagemap_fd, int kpageflags_fd,
			 unsigned long vaddr, unsigned base_pageshift)
{
	uint64_t paddr, flags;
	off_t pmo = ((off_t)(vaddr >> base_pageshift)) * sizeof(paddr);

	if (pread(pagemap_fd, &paddr, sizeof(paddr), pmo) != sizeof(paddr))
		return 0;
	if (!(paddr & PRESENT_MASK))
		return 0;

	if (pread(kpageflags_fd, &flags, sizeof(flags),
		  ((off_t)(paddr & PFN_MASK)) * sizeof(flags)) != sizeof(flags))
		return 0;
	return flags;
}

static int verify_thp_allocation(char *pages, unsigned long page_count,
				 unsigned long pagesize, int page_order)
{
	int pagemap_fd, kpageflags_fd;
	unsigned base_pageshift;
	unsigned long base_pagesize = getpagesize();
	unsigned long thp_pages = 0, base_pages = 0, i;
	char pagemap_proc[64];

	/* For order 0 no verification needed. */
	if (page_order == 0)
		return 0;

	base_pageshift = (unsigned)log2(base_pagesize);
	snprintf(pagemap_proc, sizeof(pagemap_proc),
		 "/proc/%d/pagemap", getpid());
	pagemap_fd = open(pagemap_proc, O_RDONLY);
	kpageflags_fd = open("/proc/kpageflags", O_RDONLY);
	if (pagemap_fd < 0 || kpageflags_fd < 0) {
		if (pagemap_fd >= 0)
			close(pagemap_fd);
		if (kpageflags_fd >= 0)
			close(kpageflags_fd);
		fprintf(stderr, "warn: cannot open /proc/pid/pagemap or kpageflags; skipping THP verification\n");
		return 0;
	}

	for (i = 0; i < page_count; i++) {
		uint64_t flags = read_kpf(pagemap_fd, kpageflags_fd,
					  (unsigned long)(pages + i * pagesize),
					  base_pageshift);

		if (flags & (1UL << KPF_THP))
			thp_pages++;
		else
			base_pages++;
	}
	close(pagemap_fd);
	close(kpageflags_fd);

	if (base_pages > 0) {
		fprintf(stderr,
			"warn: only %lu/%lu requested folios are THP-backed "
			"(%lu base-page); the kernel fell back to base pages.\n"
			"      Throughput below reflects that fallback, not "
			"mTHP order %d.\n",
			thp_pages, page_count, base_pages, page_order);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	unsigned long page_count;
	int page_order = 9;
	int src_node = 0, dst_node = 1;
	unsigned long pagesize;
	char *page_base, *pages;
	void **addr;
	int *status, *nodes;
	unsigned long nodemask;
	unsigned long i;
	long rc;
	double begin, end;
	int errors = 0;

	if (argc < 3 || argc > 5) {
		fprintf(stderr,
			"usage: %s <page_count> <page_order> [src_node] [dst_node]\n",
			argv[0]);
		return 1;
	}
	if (sscanf(argv[1], "%lu", &page_count) != 1 || page_count == 0) {
		fprintf(stderr, "invalid page_count\n");
		return 1;
	}
	if (sscanf(argv[2], "%d", &page_order) != 1 ||
	    page_order < 0 || page_order > 9) {
		fprintf(stderr, "page_order must be 0..9\n");
		return 1;
	}
	if (argc >= 4)
		src_node = atoi(argv[3]);
	if (argc == 5)
		dst_node = atoi(argv[4]);

	pagesize = PAGE_4K * (1UL << page_order);

	fprintf(stderr,
		"pid=%u: page_count=%lu order=%d pagesize=%lu KB src=%d dst=%d\n",
		getpid(), page_count, page_order, pagesize / 1024,
		src_node, dst_node);

	page_base = aligned_alloc(pagesize, pagesize * page_count);
	addr    = calloc(page_count, sizeof(char *));
	status  = calloc(page_count, sizeof(int));
	nodes   = calloc(page_count, sizeof(int));
	g_flush_buf = aligned_alloc(FLUSH_STRIDE, FLUSH_BYTES);
	if (!page_base || !addr || !status || !nodes || !g_flush_buf) {
		fprintf(stderr, "allocation failed\n");
		return 1;
	}
	memset(g_flush_buf, 0x5a, FLUSH_BYTES);

	if (page_order > 0) {
		if (madvise(page_base, pagesize * page_count,
			    MADV_HUGEPAGE) < 0)
			perror("warn: madvise(MADV_HUGEPAGE)");
	}

	nodemask = 1UL << src_node;
	if (mbind(page_base, pagesize * page_count, MPOL_BIND, &nodemask,
		  sizeof(nodemask) * 8, MPOL_MF_STRICT) < 0) {
		perror("mbind");
		return 1;
	}

	pages = page_base;
	for (i = 0; i < page_count; i++) {
		/* Touch every sub-page to make sure the whole folio is
		 * faulted and populated. Writing to just the first byte
		 * of a hugepage only faults one 4K page on some kernels
		 * with mTHP misconfig.
		 */
		memset(pages + i * pagesize, (int)(i & 0xff), pagesize);
		addr[i]   = pages + i * pagesize;
		nodes[i]  = dst_node;
		status[i] = -123;
	}

	/* Confirm src pages really landed on the source node. */
	rc = move_pages(0, page_count, addr, NULL, status, 0);
	if (rc < 0) {
		perror("move_pages(verify)");
		return 1;
	}
	{
		unsigned long wrong = 0;

		for (i = 0; i < page_count; i++) {
			if (status[i] != src_node) {
				if (wrong < 4)
					fprintf(stderr,
						"WARN page %lu on node %d wanted %d\n",
						i, status[i], src_node);
				wrong++;
			}
		}
		if (wrong > 0)
			fprintf(stderr,
				"WARN: %lu/%lu pages NOT on src node %d (MPOL_BIND + MPOL_MF_STRICT didn't stick)\n",
				wrong, page_count, src_node);
	}

	/* Verify THP was actually allocated at the requested order. */
	if (verify_thp_allocation(pages, page_count, pagesize, page_order)) {
		fprintf(stderr,
			"error: requested mTHP order %d was not honored; refusing to report fallback-page timing\n",
			page_order);
		return 1;
	}

	/* Kick src/dst out of CPU caches before timing. */
	flush_caches();

	begin = get_s();
	rc = move_pages(0, page_count, addr, nodes, status, MPOL_MF_MOVE);
	end = get_s();

	if (rc < 0) {
		perror("move_pages");
		return 1;
	}
	if (rc > 0)
		fprintf(stderr, "move_pages: %ld pages didn't migrate\n", rc);

	/* Content check: first byte of every page should match. */
	for (i = 0; i < page_count; i++) {
		if ((unsigned char)pages[i * pagesize] != (unsigned char)(i & 0xff)) {
			if (errors < 4)
				fprintf(stderr, "*** page %lu content mismatch\n", i);
			errors++;
		}
	}
	if (errors)
		fprintf(stderr, "*** %d content errors\n", errors);

	{
		double total_mb = (double)page_count * pagesize / (1024.0 * 1024.0);
		double time_spent_sec = end - begin;

		/* Match the format of test-move-measure-zi / test-page-move-tput
		 * so existing parsers work unchanged.
		 */
		printf("time_spent: %15.9f seconds, pagesize: %lu, pages: %lu, throughput: %0.2f GB/s\n",
		       time_spent_sec, pagesize, page_count,
		       (total_mb / 1024.0) / time_spent_sec);
	}

	free(g_flush_buf);
	free(nodes);
	free(status);
	free(addr);
	free(page_base);
	return errors ? 1 : 0;
}
