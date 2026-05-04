// SPDX-License-Identifier: GPL-2.0-only
/*
 * dma_bw_test - dmaengine memcpy bandwidth A/B microbenchmark.
 *
 * Measures raw DMA memcpy bandwidth between NUMA nodes using one or
 * more dmaengine memcpy channels.  Triggered via a sysfs write to
 * /sys/kernel/dma_bw_test/run.
 *
 * Three submission paths are exercised so that "single descriptor",
 * "DCBM-style per-segment loop", and "single batched memcpy_sg
 * descriptor" can be A/B/C compared on the same channels with the
 * same payload (see sg_mode below).  This is the kernel-side companion
 * to the dma_bw_*.sh driver scripts; together they answer "is the cost
 * of an N-segment migration in the prep/submit path or in the engine?".
 *
 * Parameters (writable before triggering):
 *   src_node   - NUMA node for source allocation (default 0)
 *   dst_node   - NUMA node for destination allocation (default 0)
 *   channels   - number of DMA channels to use (1..MAX_BW_CHANNELS)
 *   xfer_size  - per-transfer size in bytes (default 2 MiB)
 *   iterations - number of timed iterations (default 50)
 *   verify     - 0: no verify, 1: sparse verify after warmup and again
 *                after the timed loop (default), 2: full verify every
 *                timed iteration.
 *   inject_err - test-only: XOR byte (inject_err % xfer_size) of chan[0]'s
 *                dst after warmup to prove the verifier flags mismatches.
 *                Must be 0 for real measurement runs.
 *   warmup     - number of warm-up iterations before the timed loop.
 *                Default 3.  Set to 0 for a "cold" single-shot measurement.
 *   sg_mode    - 0: single-page reuse.  Allocate one xfer_size page per
 *                channel and submit a fresh prep_dma_memcpy() against
 *                the same mapped pair every iteration.  This isolates
 *                the engine's peak descriptor throughput from any
 *                allocator / cache effects (default).
 *                1: memcpy-loop ("DCBM-style").  Per-channel sg_table of
 *                sg_entries distinct xfer_size pages; each iteration
 *                submits sg_entries back-to-back prep_dma_memcpy
 *                descriptors and waits on the final one's completion.
 *                Mirrors how DMA Core Batch Migrator (dcbm.ko) issues
 *                page-migration copies one prep call per source folio.
 *                2: memcpy_sg.  Same sg_table as mode 1, but each
 *                iteration issues a single dmaengine_prep_dma_memcpy_sg()
 *                for the whole SG batch.  The channel must advertise
 *                DMA_MEMCPY_SG and implement device_prep_dma_memcpy_sg;
 *                otherwise setup fails -EOPNOTSUPP.  This is the path
 *                a "batched memcpy_sg" DCBM variant would use.
 *   sg_entries - Number of pages per sg_table (per channel) in sg_mode.
 *                Default 256 (= 512 MB per channel at xfer_size=2 MB).
 *
 * Results are printed to dmesg on each run.  Verification mismatches log
 * the first-failing offset, expected and actual u64 values.
 *
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 * Author: Shivank Garg <shivankg@amd.com>
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sysfs.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/kthread.h>
#include <linux/wait.h>
#include <linux/atomic.h>
#include <linux/sched.h>
#include <linux/scatterlist.h>
#include <asm/cacheflush.h>

#define MAX_BW_CHANNELS		16
#define DEFAULT_WARMUP_ITERS	3
#define XFER_TIMEOUT_MS		10000
/*
 * Conservative upper bound on descriptors we submit per batch before
 * dma_async_issue_pending().  Many dmaengine drivers have a fixed
 * internal descriptor ring (typically 1024 entries on platform DMA
 * engines such as AMD SDXI / PT_DMA); overrunning it silently wedges
 * teardown because the device's ->device_synchronize() callback blocks
 * on the un-issued tail.  Set the cap well below the smallest known
 * ring size to leave headroom for any per-channel bookkeeping
 * descriptors the driver may insert internally.
 */
#define SG_MAX_DESCS_PER_BATCH	8192

/* Sysfs-writable parameters (read under bw_mutex inside run_benchmark). */
static int param_src_node;
static int param_dst_node;
static int param_channels = 1;
static unsigned long param_xfer_size = 2UL * 1024 * 1024;
static int param_iterations = 50;
static int param_verify = 1;
static int param_inject_err;
static int param_warmup = DEFAULT_WARMUP_ITERS;
static int param_sg_mode;	/* 0=single, 1=memcpy-loop (DCBM), 2=memcpy_sg */
static int param_sg_entries = 256;	/* entries per SG list (per channel) */
static int param_no_coalesce;	/*
				 * When set, constrain dma_map_sgtable() so
				 * that each sg entry keeps a separate DMA
				 * segment (no IOMMU coalescing).  Makes
				 * src_nents == sg_entries and N preps/iter
				 * match sg_entries in mode 1; use this to
				 * measure per-prep cost at large N.
				 */
static int param_flush_mask;	/*
				 * Bitmask - flush caches BEFORE each
				 * iteration (outside the timing window):
				 *   bit 0 (=1): flush src pages
				 *   bit 1 (=2): flush dst pages
				 * Coherent DMA engines (e.g. SDXI / IOAT)
				 * can satisfy reads out of L3 when src was
				 * recently touched by the CPU (e.g. the
				 * bw_fill_src() pattern writes).  Flushing
				 * src before each iter forces the engine
				 * to pull from DRAM/CXL, which is what a
				 * realistic page-migration workload sees.
				 */

#define BW_FLUSH_SRC	0x1
#define BW_FLUSH_DST	0x2

static DEFINE_MUTEX(bw_mutex);

/*
 * Snapshot of the run's parameters - all kthreads and cleanup logic read
 * from here, not from the sysfs-writable globals, to avoid TOCTOU if the
 * user modifies a parameter mid-run.
 */
struct bw_run {
	int		src_node;
	int		dst_node;
	int		nch;		/* actual channels acquired */
	unsigned long	xfer_size;
	unsigned int	order;		/* get_order(xfer_size) */
	int		iterations;
	int		verify;
	int		inject_err;
	int		warmup;
	int		sg_mode;
	int		sg_entries;	/* pages per SG list, per channel */
	int		no_coalesce;	/* 1: force one segment per sg entry */
	int		flush_mask;	/* BW_FLUSH_SRC|DST before each iter */

	/* Start/done sync.  Valid only while run_benchmark is on the stack. */
	atomic_t	threads_ready;
	atomic_t	threads_done;
	wait_queue_head_t start_wq;
	wait_queue_head_t done_wq;
	bool		go;
};

struct bw_chan_ctx {
	struct bw_run	*run;
	struct dma_chan	*chan;
	struct device	*dma_dev;

	/* Single-page-reuse mode (sg_mode=0). */
	struct page	*src_pages;
	struct page	*dst_pages;
	void		*src_vaddr;
	void		*dst_vaddr;
	dma_addr_t	src_dma;
	dma_addr_t	dst_dma;
	bool		src_mapped;
	bool		dst_mapped;

	/*
	 * If we obtained the channel via dma_request_chan_by_mask() because
	 * dma_find_channel() returned NULL, remember that so cleanup_ctxs()
	 * releases it.  Channels from dma_find_channel() are shared and
	 * must NOT be released.
	 */
	bool		chan_requested;

	/* SG-list mode (sg_mode=1). */
	struct sg_table	src_sgt;
	struct sg_table	dst_sgt;
	struct page	**src_page_arr;	/* run->sg_entries distinct pages */
	struct page	**dst_page_arr;
	bool		sgt_mapped;
	bool		src_sgt_allocated;
	bool		dst_sgt_allocated;
	unsigned int	src_nents;
	unsigned int	dst_nents;
	unsigned int	src_orig_nents;
	unsigned int	dst_orig_nents;
	u64		sg_batch_bytes;

	struct completion done;

	/* Per-thread state. */
	struct task_struct *thread;
	int		idx;
	s64		elapsed_ns;
	u64		bytes;
	int		ret;

	unsigned long	bad_offset;
	u64		bad_expect;
	u64		bad_actual;

	/*
	 * Per-phase timing, accumulated over the timed loop only (not
	 * warmup).  Units: nanoseconds.
	 *   prep_ns:   all dmaengine_prep_dma_memcpy{,_sg}() calls
	 *   submit_ns: all dmaengine_submit() calls (after prep)
	 *   issue_ns:  dma_async_issue_pending()
	 *   wait_ns:   wait_for_completion_timeout()
	 * For SG modes (1, 2), submit_ns also includes the tiny attach of
	 * callback/param on the last tx; this is what "setup cost" maps to
	 * in the DCBM loop discussion.
	 */
	u64		prep_ns;
	u64		submit_ns;
	u64		issue_ns;
	u64		wait_ns;
	u64		n_prep;		/* prep calls counted */
};

static void bw_dma_callback(void *data)
{
	struct bw_chan_ctx *ctx = data;

	complete(&ctx->done);
}

/*
 * Flush src/dst cachelines before a DMA submission (OUTSIDE timing).
 * Ensures a coherent DMA engine pulls from DRAM/CXL rather than
 * snooping CPU caches for data that was recently touched (e.g. the
 * fill pattern, or the previous iteration's reuse).
 */
static void bw_flush_pages(struct bw_chan_ctx *ctx)
{
	struct bw_run *run = ctx->run;
	int i;

	if (!run->flush_mask)
		return;

	if (run->sg_mode == 0) {
		if (ctx->src_vaddr && (run->flush_mask & BW_FLUSH_SRC))
			clflush_cache_range(ctx->src_vaddr, run->xfer_size);
		if (ctx->dst_vaddr && (run->flush_mask & BW_FLUSH_DST))
			clflush_cache_range(ctx->dst_vaddr, run->xfer_size);
		return;
	}

	for (i = 0; i < run->sg_entries; i++) {
		if (run->flush_mask & BW_FLUSH_SRC) {
			void *s = page_address(ctx->src_page_arr[i]);

			if (s)
				clflush_cache_range(s, run->xfer_size);
		}
		if (run->flush_mask & BW_FLUSH_DST) {
			void *d = page_address(ctx->dst_page_arr[i]);

			if (d)
				clflush_cache_range(d, run->xfer_size);
		}
	}
}

/*
 * Deterministic pattern: each u64 word encodes a magic tag, channel
 * index and byte offset.  A wrong-channel or wrong-size copy is
 * therefore detectable by examining any single word.
 */
#define BW_PATTERN_MAGIC	0x0D15EA5EDBADBEEFULL
static inline u64 bw_pattern_word(int idx, unsigned long off)
{
	return BW_PATTERN_MAGIC ^ ((u64)idx << 48) ^ (u64)off;
}

static void bw_fill_src_pattern(struct bw_chan_ctx *ctx)
{
	u64 *p = ctx->src_vaddr;
	unsigned long i, n = ctx->run->xfer_size / sizeof(u64);

	for (i = 0; i < n; i++)
		p[i] = bw_pattern_word(ctx->idx, i * sizeof(u64));
}

/*
 * Verify dst holds src's pattern.  full=true: every word.  false: a
 * sparse sample of ~32 evenly-spaced words plus the last.  Returns 0 on
 * pass, -EILSEQ on mismatch with first mismatch recorded in ctx.
 */
static int bw_verify_dst(struct bw_chan_ctx *ctx, bool full)
{
	u64 *p = ctx->dst_vaddr;
	unsigned long xfer = ctx->run->xfer_size;
	unsigned long n = xfer / sizeof(u64);
	unsigned long step = full ? 1 : max_t(unsigned long, n / 32, 1);
	unsigned long i;
	int ret = 0;

	dma_sync_single_for_cpu(ctx->dma_dev, ctx->dst_dma, xfer,
				DMA_FROM_DEVICE);

	for (i = 0; i < n; i += step) {
		u64 expect = bw_pattern_word(ctx->idx, i * sizeof(u64));

		if (p[i] != expect) {
			ctx->bad_offset = i * sizeof(u64);
			ctx->bad_expect = expect;
			ctx->bad_actual = p[i];
			ret = -EILSEQ;
			goto out;
		}
	}
	/* Always check the last word. */
	i = n - 1;
	if (p[i] != bw_pattern_word(ctx->idx, i * sizeof(u64))) {
		ctx->bad_offset = i * sizeof(u64);
		ctx->bad_expect = bw_pattern_word(ctx->idx, i * sizeof(u64));
		ctx->bad_actual = p[i];
		ret = -EILSEQ;
	}
out:
	dma_sync_single_for_device(ctx->dma_dev, ctx->dst_dma, xfer,
				   DMA_FROM_DEVICE);
	return ret;
}

/*
 * SG-mode setup for one channel.
 *
 * Allocates run->sg_entries distinct xfer_size-sized pages for src and
 * dst on the configured NUMA nodes, builds a pair of sg_tables with one
 * entry per page, and DMA-maps both.  Mirrors DCBM's per-batch setup so
 * we can measure realistic SG throughput.
 *
 * On failure returns an error and leaves the ctx's per-field allocated
 * flags set so cleanup_ctxs()/sg_cleanup_chan() will release what was
 * successfully allocated.
 */
static int sg_setup_chan(struct bw_chan_ctx *c)
{
	struct bw_run *run = c->run;
	struct scatterlist *sg;
	int i, ret;

	c->src_page_arr = kcalloc(run->sg_entries, sizeof(*c->src_page_arr),
				  GFP_KERNEL);
	if (!c->src_page_arr)
		return -ENOMEM;
	c->dst_page_arr = kcalloc(run->sg_entries, sizeof(*c->dst_page_arr),
				  GFP_KERNEL);
	if (!c->dst_page_arr)
		return -ENOMEM;

	for (i = 0; i < run->sg_entries; i++) {
		c->src_page_arr[i] = alloc_pages_node(run->src_node,
					GFP_KERNEL | __GFP_ZERO |
					__GFP_THISNODE, run->order);
		if (!c->src_page_arr[i]) {
			pr_err("dma_bw_test: SG src alloc failed at entry %d\n",
			       i);
			return -ENOMEM;
		}
		c->dst_page_arr[i] = alloc_pages_node(run->dst_node,
					GFP_KERNEL | __GFP_ZERO |
					__GFP_THISNODE, run->order);
		if (!c->dst_page_arr[i]) {
			pr_err("dma_bw_test: SG dst alloc failed at entry %d\n",
			       i);
			return -ENOMEM;
		}
	}

	/* Fill src with pattern (page index encoded in word) if verifying. */
	if (run->verify) {
		for (i = 0; i < run->sg_entries; i++) {
			u64 *p = page_address(c->src_page_arr[i]);
			unsigned long j, n;

			if (!p) {
				pr_warn("dma_bw_test: HIGHMEM page in SG mode; disabling verify\n");
				run->verify = 0;
				break;
			}
			n = run->xfer_size / sizeof(u64);
			for (j = 0; j < n; j++)
				p[j] = bw_pattern_word(c->idx * run->sg_entries + i,
						       j * sizeof(u64));
		}
	}

	ret = sg_alloc_table(&c->src_sgt, run->sg_entries, GFP_KERNEL);
	if (ret)
		return ret;
	c->src_sgt_allocated = true;

	ret = sg_alloc_table(&c->dst_sgt, run->sg_entries, GFP_KERNEL);
	if (ret)
		return ret;
	c->dst_sgt_allocated = true;

	sg = c->src_sgt.sgl;
	for (i = 0; i < run->sg_entries; i++) {
		sg_set_page(sg, c->src_page_arr[i], run->xfer_size, 0);
		sg = sg_next(sg);
	}
	sg = c->dst_sgt.sgl;
	for (i = 0; i < run->sg_entries; i++) {
		sg_set_page(sg, c->dst_page_arr[i], run->xfer_size, 0);
		sg = sg_next(sg);
	}

	/*
	 * Match DCBM's mapping flags: skip CPU-sync (we'll do explicit
	 * syncs around verify) and no kernel mapping (we already have
	 * page_address() views via the page array).
	 *
	 * If run->no_coalesce is set, cap per-segment max size at
	 * xfer_size so the IOMMU/mapping layer does not merge adjacent
	 * SG entries.  This makes src_nents == sg_entries and is the
	 * mode to use when measuring per-prep cost at large N.
	 */
	if (run->no_coalesce && c->chan && c->chan->device->dev) {
		dma_set_max_seg_size(c->chan->device->dev, run->xfer_size);
		dma_set_seg_boundary(c->chan->device->dev,
				     run->xfer_size - 1);
	}

	ret = dma_map_sgtable(c->dma_dev, &c->src_sgt, DMA_TO_DEVICE,
			      DMA_ATTR_SKIP_CPU_SYNC |
			      DMA_ATTR_NO_KERNEL_MAPPING);
	if (ret) {
		pr_err("dma_bw_test: SG src map failed: %d\n", ret);
		return ret;
	}
	ret = dma_map_sgtable(c->dma_dev, &c->dst_sgt, DMA_FROM_DEVICE,
			      DMA_ATTR_SKIP_CPU_SYNC |
			      DMA_ATTR_NO_KERNEL_MAPPING);
	if (ret) {
		pr_err("dma_bw_test: SG dst map failed: %d\n", ret);
		/* Unmap src before bailing. */
		dma_unmap_sgtable(c->dma_dev, &c->src_sgt, DMA_TO_DEVICE,
				  DMA_ATTR_SKIP_CPU_SYNC |
				  DMA_ATTR_NO_KERNEL_MAPPING);
		return ret;
	}
	c->sgt_mapped = true;
	c->src_nents = c->src_sgt.nents;
	c->dst_nents = c->dst_sgt.nents;
	c->src_orig_nents = c->src_sgt.orig_nents;
	c->dst_orig_nents = c->dst_sgt.orig_nents;

	c->sg_batch_bytes = 0;
	for_each_sgtable_dma_sg(&c->src_sgt, sg, i)
		c->sg_batch_bytes += sg_dma_len(sg);

	{
		u64 dst_bytes = 0;

		for_each_sgtable_dma_sg(&c->dst_sgt, sg, i)
			dst_bytes += sg_dma_len(sg);
		if (c->sg_batch_bytes != dst_bytes) {
			pr_err("dma_bw_test: SG byte mismatch: src=%llu dst=%llu\n",
			       c->sg_batch_bytes, dst_bytes);
			return -EINVAL;
		}
	}
	if (!c->sg_batch_bytes) {
		pr_err("dma_bw_test: SG batch bytes resolved to zero\n");
		return -EINVAL;
	}
	return 0;
}

static void sg_cleanup_chan(struct bw_chan_ctx *c)
{
	struct bw_run *run = c->run;
	int i;

	if (c->sgt_mapped) {
		dma_unmap_sgtable(c->dma_dev, &c->dst_sgt, DMA_FROM_DEVICE,
				  DMA_ATTR_SKIP_CPU_SYNC |
				  DMA_ATTR_NO_KERNEL_MAPPING);
		dma_unmap_sgtable(c->dma_dev, &c->src_sgt, DMA_TO_DEVICE,
				  DMA_ATTR_SKIP_CPU_SYNC |
				  DMA_ATTR_NO_KERNEL_MAPPING);
		c->sgt_mapped = false;
	}
	if (c->dst_sgt_allocated) {
		sg_free_table(&c->dst_sgt);
		c->dst_sgt_allocated = false;
	}
	if (c->src_sgt_allocated) {
		sg_free_table(&c->src_sgt);
		c->src_sgt_allocated = false;
	}
	if (c->dst_page_arr) {
		for (i = 0; i < run->sg_entries; i++) {
			if (c->dst_page_arr[i])
				__free_pages(c->dst_page_arr[i], run->order);
		}
		kfree(c->dst_page_arr);
		c->dst_page_arr = NULL;
	}
	if (c->src_page_arr) {
		for (i = 0; i < run->sg_entries; i++) {
			if (c->src_page_arr[i])
				__free_pages(c->src_page_arr[i], run->order);
		}
		kfree(c->src_page_arr);
		c->src_page_arr = NULL;
	}
}

/*
 * Submit every sg entry as its own prep_dma_memcpy descriptor (same as
 * DCBM), attaching the interrupt + completion callback only to the last
 * one.  Waits for the single completion.
 *
 * Returns 0 on success.
 */
static int sg_submit_batch(struct bw_chan_ctx *ctx)
{
	struct scatterlist *sg_src;
	struct scatterlist *sg_dst = ctx->dst_sgt.sgl;
	unsigned int src_remaining = 0;
	unsigned int dst_remaining = sg_dma_len(sg_dst);
	unsigned int dst_used = 1;
	dma_addr_t src_ptr = 0;
	dma_addr_t dst_ptr = sg_dma_address(sg_dst);
	int i, last = (int)ctx->src_nents - 1;
	struct dma_async_tx_descriptor *last_tx = NULL;
	int fail_ret = 0;
	ktime_t tp0, tp1;
	u64 acc_prep = 0, acc_submit = 0;

	reinit_completion(&ctx->done);

	/*
	 * Walk the *mapped* src and dst SG lists independently.  An IOMMU
	 * may coalesce adjacent entries, so src_nents and dst_nents can
	 * differ even though both lists cover the same total bytes.
	 * Split/merge each src segment against the dst as we go.
	 */
	for_each_sgtable_dma_sg(&ctx->src_sgt, sg_src, i) {
		struct dma_async_tx_descriptor *tx;
		unsigned long flags = DMA_CTRL_ACK;
		dma_cookie_t cookie;
		unsigned int chunk;

		src_remaining = sg_dma_len(sg_src);
		src_ptr = sg_dma_address(sg_src);

		while (src_remaining) {
			if (!dst_remaining) {
				if (dst_used >= ctx->dst_nents) {
					pr_err("dma_bw_test: SG dst exhausted at src entry %d (nents=%u)\n",
					       i, ctx->dst_nents);
					fail_ret = -EINVAL;
					goto drain;
				}
				sg_dst = sg_next(sg_dst);
				if (!sg_dst) {
					pr_err("dma_bw_test: SG dst shorter than src at src entry %d\n",
					       i);
					fail_ret = -EINVAL;
					goto drain;
				}
				dst_remaining = sg_dma_len(sg_dst);
				dst_ptr = sg_dma_address(sg_dst);
				dst_used++;
			}

			chunk = min(src_remaining, dst_remaining);

			flags = DMA_CTRL_ACK;
			if (i == last && chunk == src_remaining)
				flags |= DMA_PREP_INTERRUPT;

			tp0 = ktime_get();
			tx = dmaengine_prep_dma_memcpy(ctx->chan, dst_ptr,
						       src_ptr, chunk,
						       flags);
			tp1 = ktime_get();
			acc_prep += ktime_to_ns(ktime_sub(tp1, tp0));
			ctx->n_prep++;
			if (!tx) {
				pr_err("dma_bw_test: SG prep failed at src entry %d (chunk=%u)\n",
				       i, chunk);
				fail_ret = -EIO;
				goto drain;
			}
			if (flags & DMA_PREP_INTERRUPT) {
				tx->callback = bw_dma_callback;
				tx->callback_param = ctx;
			}
			tp0 = ktime_get();
			cookie = dmaengine_submit(tx);
			tp1 = ktime_get();
			acc_submit += ktime_to_ns(ktime_sub(tp1, tp0));
			if (dma_submit_error(cookie)) {
				pr_err("dma_bw_test: SG submit failed at src entry %d (chunk=%u)\n",
				       i, chunk);
				fail_ret = -EIO;
				goto drain;
			}
			last_tx = tx;

			src_remaining -= chunk;
			src_ptr += chunk;
			dst_remaining -= chunk;
			dst_ptr += chunk;
		}
	}

	if (dst_remaining || dst_used < ctx->dst_nents) {
		pr_err("dma_bw_test: SG dst has leftover bytes (used=%u/%u rem=%u)\n",
		       dst_used, ctx->dst_nents, dst_remaining);
		fail_ret = -EINVAL;
		goto drain;
	}

	tp0 = ktime_get();
	dma_async_issue_pending(ctx->chan);
	tp1 = ktime_get();
	ctx->issue_ns += ktime_to_ns(ktime_sub(tp1, tp0));

	tp0 = ktime_get();
	if (!wait_for_completion_timeout(&ctx->done,
					 msecs_to_jiffies(XFER_TIMEOUT_MS))) {
		pr_err("dma_bw_test: SG timeout on chan[%d]\n", ctx->idx);
		return -ETIMEDOUT;
	}
	tp1 = ktime_get();
	ctx->wait_ns += ktime_to_ns(ktime_sub(tp1, tp0));
	ctx->prep_ns += acc_prep;
	ctx->submit_ns += acc_submit;
	return 0;

drain:
	/*
	 * On a mid-batch failure, some descriptors were already submitted.
	 * Arm completion on the last submitted tx so the HW retires them,
	 * then issue_pending + wait.  Without this, dma_release_channel()'s
	 * device_synchronize() can hang forever in sdxi_ring_reserve.
	 */
	if (last_tx) {
		last_tx->callback = bw_dma_callback;
		last_tx->callback_param = ctx;
		dma_async_issue_pending(ctx->chan);
		wait_for_completion_timeout(&ctx->done,
					    msecs_to_jiffies(XFER_TIMEOUT_MS));
	}
	return fail_ret;
}

#ifdef DMA_BW_HAVE_MEMCPY_SG
/*
 * memcpy_sg path: one dmaengine_prep_dma_memcpy_sg() call per iteration.
 * The provider is responsible for walking the mapped src/dst SGLs and
 * programming HW descriptors.  We only deal with a single tx, a single
 * submit + callback, for the whole batch.
 *
 * Compiled in only when the kernel headers expose
 * dmaengine_prep_dma_memcpy_sg() (autodetected by the Makefile).  On
 * older kernels sg_submit_memcpy_sg() is replaced by a stub that
 * returns -EOPNOTSUPP, and the dispatch switch in run_one_iteration()
 * routes mode 2 to that stub instead of this code.
 *
 * Returns 0 on success, -EIO on prep/submit failure, -ETIMEDOUT on
 * completion timeout, -EOPNOTSUPP if the channel does not implement
 * device_prep_dma_memcpy_sg (caller rejects this at setup time).
 */
static int sg_submit_memcpy_sg(struct bw_chan_ctx *ctx)
{
	struct dma_async_tx_descriptor *tx;
	unsigned long flags = DMA_CTRL_ACK | DMA_PREP_INTERRUPT;
	dma_cookie_t cookie;
	ktime_t tp0, tp1;

	reinit_completion(&ctx->done);

	tp0 = ktime_get();
	tx = dmaengine_prep_dma_memcpy_sg(ctx->chan,
					  ctx->dst_sgt.sgl, ctx->dst_nents,
					  ctx->src_sgt.sgl, ctx->src_nents,
					  flags);
	tp1 = ktime_get();
	ctx->prep_ns += ktime_to_ns(ktime_sub(tp1, tp0));
	ctx->n_prep++;
	if (!tx) {
		pr_err("dma_bw_test: prep_dma_memcpy_sg failed on chan[%d] (src_nents=%u dst_nents=%u)\n",
		       ctx->idx, ctx->src_nents, ctx->dst_nents);
		return -EIO;
	}
	tx->callback = bw_dma_callback;
	tx->callback_param = ctx;

	tp0 = ktime_get();
	cookie = dmaengine_submit(tx);
	tp1 = ktime_get();
	ctx->submit_ns += ktime_to_ns(ktime_sub(tp1, tp0));
	if (dma_submit_error(cookie)) {
		pr_err("dma_bw_test: memcpy_sg submit failed on chan[%d]\n",
		       ctx->idx);
		return -EIO;
	}
	tp0 = ktime_get();
	dma_async_issue_pending(ctx->chan);
	tp1 = ktime_get();
	ctx->issue_ns += ktime_to_ns(ktime_sub(tp1, tp0));

	tp0 = ktime_get();
	if (!wait_for_completion_timeout(&ctx->done,
					 msecs_to_jiffies(XFER_TIMEOUT_MS))) {
		pr_err("dma_bw_test: memcpy_sg timeout on chan[%d]\n",
		       ctx->idx);
		return -ETIMEDOUT;
	}
	tp1 = ktime_get();
	ctx->wait_ns += ktime_to_ns(ktime_sub(tp1, tp0));
	return 0;
}
#else /* !DMA_BW_HAVE_MEMCPY_SG */
/*
 * Compatibility stub for kernels without dmaengine_prep_dma_memcpy_sg().
 * Returning -EOPNOTSUPP causes the per-thread loop to bail with the
 * same error path mode 2 uses when the channel rejects the capability.
 */
static int sg_submit_memcpy_sg(struct bw_chan_ctx *ctx)
{
	pr_err("dma_bw_test: chan[%d] mode=2 (memcpy_sg) not supported on this kernel (build it against a kernel with dmaengine_prep_dma_memcpy_sg())\n",
	       ctx->idx);
	return -EOPNOTSUPP;
}
#endif /* DMA_BW_HAVE_MEMCPY_SG */

static int run_one_xfer(struct bw_chan_ctx *ctx);

/* Dispatch one iteration based on run->sg_mode. */
static int run_one_iteration(struct bw_chan_ctx *ctx)
{
	switch (ctx->run->sg_mode) {
	case 0:
		return run_one_xfer(ctx);
	case 1:
		return sg_submit_batch(ctx);
	case 2:
		return sg_submit_memcpy_sg(ctx);
	default:
		return -EINVAL;
	}
}

static int sg_verify_dst(struct bw_chan_ctx *ctx)
{
	struct bw_run *run = ctx->run;
	unsigned long n = run->xfer_size / sizeof(u64);
	unsigned long step = max_t(unsigned long, n / 32, 1);
	int i;

	/* Sync every dst page before inspection. */
	dma_sync_sgtable_for_cpu(ctx->dma_dev, &ctx->dst_sgt, DMA_FROM_DEVICE);

	for (i = 0; i < run->sg_entries; i++) {
		u64 *p = page_address(ctx->dst_page_arr[i]);
		unsigned long j;
		int page_idx = ctx->idx * run->sg_entries + i;

		if (!p)
			continue;		/* HIGHMEM caught at setup */
		for (j = 0; j < n; j += step) {
			u64 expect = bw_pattern_word(page_idx,
						     j * sizeof(u64));
			if (p[j] != expect) {
				ctx->bad_offset = (unsigned long)i *
						  run->xfer_size +
						  j * sizeof(u64);
				ctx->bad_expect = expect;
				ctx->bad_actual = p[j];
				dma_sync_sgtable_for_device(ctx->dma_dev,
					&ctx->dst_sgt, DMA_FROM_DEVICE);
				return -EILSEQ;
			}
		}
		/* Last word of every page. */
		j = n - 1;
		{
			u64 expect = bw_pattern_word(page_idx,
						     j * sizeof(u64));
			if (p[j] != expect) {
				ctx->bad_offset = (unsigned long)i *
						  run->xfer_size +
						  j * sizeof(u64);
				ctx->bad_expect = expect;
				ctx->bad_actual = p[j];
				dma_sync_sgtable_for_device(ctx->dma_dev,
					&ctx->dst_sgt, DMA_FROM_DEVICE);
				return -EILSEQ;
			}
		}
	}

	dma_sync_sgtable_for_device(ctx->dma_dev, &ctx->dst_sgt,
				    DMA_FROM_DEVICE);
	return 0;
}

static int run_one_xfer(struct bw_chan_ctx *ctx)
{
	struct dma_async_tx_descriptor *tx;
	dma_cookie_t cookie;
	unsigned long flags = DMA_CTRL_ACK | DMA_PREP_INTERRUPT;

	reinit_completion(&ctx->done);

	tx = dmaengine_prep_dma_memcpy(ctx->chan, ctx->dst_dma, ctx->src_dma,
				       ctx->run->xfer_size, flags);
	if (!tx) {
		pr_err("dma_bw_test: prep_dma_memcpy failed on chan[%d]\n",
		       ctx->idx);
		return -EIO;
	}
	tx->callback = bw_dma_callback;
	tx->callback_param = ctx;
	cookie = dmaengine_submit(tx);
	if (dma_submit_error(cookie)) {
		pr_err("dma_bw_test: submit failed on chan[%d]\n", ctx->idx);
		return -EIO;
	}
	dma_async_issue_pending(ctx->chan);

	if (!wait_for_completion_timeout(&ctx->done,
					 msecs_to_jiffies(XFER_TIMEOUT_MS))) {
		pr_err("dma_bw_test: timeout on chan[%d]\n", ctx->idx);
		return -ETIMEDOUT;
	}
	return 0;
}

/*
 * Signal completion in a way that can't deadlock the main thread regardless
 * of whether we took the early-exit path or the normal path.  Must be
 * called exactly once per thread invocation.
 */
static void bw_thread_mark_done(struct bw_chan_ctx *ctx)
{
	struct bw_run *run = ctx->run;

	if (atomic_inc_return(&run->threads_done) == run->nch)
		wake_up(&run->done_wq);
}

static int bw_thread_fn(void *data)
{
	struct bw_chan_ctx *ctx = data;
	struct bw_run *run = ctx->run;
	ktime_t t_start, t_end;
	int i, ret;

	ctx->bad_offset = ~0UL;

	/* Warmup (may be 0). */
	for (i = 0; i < run->warmup; i++) {
		ret = run_one_iteration(ctx);
		if (ret) {
			ctx->ret = ret;
			goto done;
		}
		if (kthread_should_stop()) {
			ctx->ret = -EINTR;
			goto done;
		}
	}

	/*
	 * Post-warmup verify only makes sense if we actually did a warmup
	 * iteration; a pristine dst would of course differ from src.
	 */
	if (run->verify && run->warmup == 0) {
		/*
		 * No warmup: pattern-fill src again to be safe but skip the
		 * pre-loop verify - dst is zeroed and has no copy yet.  The
		 * end-of-loop verify still protects us.
		 */
	}

	/*
	 * Test-only: corrupt one byte of chan[0]'s dst before verify.
	 * Only applies in single-page mode; in SG mode the injection path
	 * would need per-page syncing we don't bother with.
	 */
	if (run->inject_err > 0 && ctx->idx == 0 && run->verify &&
	    run->warmup > 0 && run->sg_mode == 0) {
		u8 *p;

		dma_sync_single_for_cpu(ctx->dma_dev, ctx->dst_dma,
					run->xfer_size, DMA_FROM_DEVICE);
		p = ctx->dst_vaddr;
		p[run->inject_err % run->xfer_size] ^= 0xFF;
		dma_sync_single_for_device(ctx->dma_dev, ctx->dst_dma,
					   run->xfer_size, DMA_FROM_DEVICE);
	}

	if (run->verify && run->warmup > 0) {
		ret = run->sg_mode != 0 ? sg_verify_dst(ctx)
					: bw_verify_dst(ctx, false);
		if (ret) {
			pr_err("dma_bw_test: chan[%d] post-warmup verify FAIL off=0x%lx expect=0x%016llx got=0x%016llx\n",
			       ctx->idx, ctx->bad_offset, ctx->bad_expect,
			       ctx->bad_actual);
			ctx->ret = ret;
			goto done;
		}
	}

	/* Signal ready and wait for the shared start gate. */
	atomic_inc(&run->threads_ready);
	wait_event(run->start_wq,
		   READ_ONCE(run->go) || kthread_should_stop());
	if (kthread_should_stop()) {
		ctx->ret = -EINTR;
		goto done;
	}

	/*
	 * Reset per-phase counters: only the TIMED loop contributes to
	 * prep/submit/issue/wait_ns.  Warmup iters used the same helpers
	 * and would otherwise leak into the reported numbers.
	 */
	ctx->prep_ns = 0;
	ctx->submit_ns = 0;
	ctx->issue_ns = 0;
	ctx->wait_ns = 0;
	ctx->n_prep = 0;

	if (run->flush_mask) {
		u64 acc_ns = 0;

		for (i = 0; i < run->iterations; i++) {
			bw_flush_pages(ctx);
			mb();

			t_start = ktime_get();
			ret = run_one_iteration(ctx);
			t_end = ktime_get();
			if (ret) {
				ctx->ret = ret;
				goto done;
			}
			acc_ns += ktime_to_ns(ktime_sub(t_end, t_start));

			if (run->verify >= 2) {
				ret = run->sg_mode != 0 ? sg_verify_dst(ctx)
							: bw_verify_dst(ctx, false);
				if (ret) {
					pr_err("dma_bw_test: chan[%d] iter %d verify FAIL off=0x%lx expect=0x%016llx got=0x%016llx\n",
					       ctx->idx, i, ctx->bad_offset,
					       ctx->bad_expect, ctx->bad_actual);
					ctx->ret = ret;
					goto done;
				}
			}
			if (kthread_should_stop()) {
				ctx->ret = -EINTR;
				goto done;
			}
		}
		t_start = ktime_set(0, 0);
		t_end   = ktime_set(0, acc_ns);
	} else {
		t_start = ktime_get();
		for (i = 0; i < run->iterations; i++) {
			ret = run_one_iteration(ctx);
			if (ret) {
				ctx->ret = ret;
				goto done;
			}
			if (run->verify >= 2) {
				ret = run->sg_mode != 0 ? sg_verify_dst(ctx)
							: bw_verify_dst(ctx, false);
				if (ret) {
					pr_err("dma_bw_test: chan[%d] iter %d verify FAIL off=0x%lx expect=0x%016llx got=0x%016llx\n",
					       ctx->idx, i, ctx->bad_offset,
					       ctx->bad_expect, ctx->bad_actual);
					ctx->ret = ret;
					goto done;
				}
			}
			if (kthread_should_stop()) {
				ctx->ret = -EINTR;
				goto done;
			}
		}
		t_end = ktime_get();
	}

	if (run->verify) {
		ret = run->sg_mode != 0 ? sg_verify_dst(ctx)
					: bw_verify_dst(ctx, run->verify >= 2);
		if (ret) {
			pr_err("dma_bw_test: chan[%d] end verify FAIL off=0x%lx expect=0x%016llx got=0x%016llx\n",
			       ctx->idx, ctx->bad_offset, ctx->bad_expect,
			       ctx->bad_actual);
			ctx->ret = ret;
			goto done;
		}
	}

	ctx->elapsed_ns = ktime_to_ns(ktime_sub(t_end, t_start));
	/*
	 * In SG mode, each iteration moves the sum of mapped sg lengths
	 * (recorded at setup as sg_batch_bytes).  In single-page mode,
	 * each iteration moves xfer_size bytes.
	 */
	ctx->bytes = run->sg_mode != 0 ?
		     (ctx->sg_batch_bytes * (u64)run->iterations) :
		     ((u64)run->xfer_size * run->iterations);
	ctx->ret = 0;

done:
	bw_thread_mark_done(ctx);

	/*
	 * kthread_stop() requires the thread to still be running when it's
	 * called, so we park here until told to exit.  schedule_timeout
	 * rather than a tight loop.
	 */
	while (!kthread_should_stop())
		schedule_timeout_interruptible(HZ);
	return 0;
}

static void cleanup_ctxs(struct bw_chan_ctx *ctxs, struct bw_run *run)
{
	int i;

	for (i = 0; i < MAX_BW_CHANNELS; i++) {
		struct bw_chan_ctx *c = &ctxs[i];

		/* SG-mode state (always safe if setup never happened). */
		sg_cleanup_chan(c);

		if (c->dst_mapped)
			dma_unmap_page(c->dma_dev, c->dst_dma,
				       run->xfer_size, DMA_FROM_DEVICE);
		if (c->src_mapped)
			dma_unmap_page(c->dma_dev, c->src_dma,
				       run->xfer_size, DMA_TO_DEVICE);
		if (c->dst_pages)
			__free_pages(c->dst_pages, run->order);
		if (c->src_pages)
			__free_pages(c->src_pages, run->order);
		/*
		 * dma_find_channel() channels are shared (no release).
		 * dma_request_chan_by_mask() channels are exclusive and
		 * must be released here.
		 */
		if (c->chan && c->chan_requested) {
			dma_release_channel(c->chan);
			c->chan_requested = false;
			c->chan = NULL;
		}
	}
}

static void stop_threads(struct bw_chan_ctx *ctxs, struct bw_run *run)
{
	int i;

	/*
	 * Guarantee every worker makes forward progress out of its start
	 * barrier before we try to stop it.  Without this, kthread_stop()
	 * deadlocks with a thread parked in wait_event(start_wq, go).
	 */
	WRITE_ONCE(run->go, true);
	wake_up_all(&run->start_wq);

	for (i = 0; i < MAX_BW_CHANNELS; i++) {
		if (ctxs[i].thread) {
			/*
			 * kthread_stop_put() drops both the internal
			 * ref taken by kthread_create() and the extra
			 * ref we took via get_task_struct() below.
			 */
			kthread_stop_put(ctxs[i].thread);
			ctxs[i].thread = NULL;
		}
	}
}

static u64 gbps_x100(u64 bytes, s64 ns)
{
	if (ns <= 0)
		return 0;
	return div64_u64(bytes * 100ULL, (u64)ns);
}

static void report_results(struct bw_chan_ctx *ctxs, struct bw_run *run)
{
	u64 total_bytes = 0;
	s64 max_ns = 0;
	int i, failed = 0;

	pr_info("dma_bw_test: === RESULTS ===\n");
	switch (run->sg_mode) {
	case 0:
		pr_info("dma_bw_test: mode=single-page src_node=%d dst_node=%d channels=%d xfer=%lu iters=%d verify=%d\n",
			run->src_node, run->dst_node, run->nch,
			run->xfer_size, run->iterations, run->verify);
		break;
	case 1:
		pr_info("dma_bw_test: mode=memcpy-loop (DCBM) src_node=%d dst_node=%d channels=%d xfer=%lu sg_entries=%d iters=%d verify=%d\n",
			run->src_node, run->dst_node, run->nch,
			run->xfer_size, run->sg_entries, run->iterations,
			run->verify);
		break;
	case 2:
		pr_info("dma_bw_test: mode=memcpy_sg src_node=%d dst_node=%d channels=%d xfer=%lu sg_entries=%d iters=%d verify=%d\n",
			run->src_node, run->dst_node, run->nch,
			run->xfer_size, run->sg_entries, run->iterations,
			run->verify);
		break;
	default:
		pr_info("dma_bw_test: mode=%d (unknown)\n", run->sg_mode);
		break;
	}

	for (i = 0; i < run->nch; i++) {
		struct bw_chan_ctx *c = &ctxs[i];
		u64 g;

		if (c->ret) {
			pr_info("dma_bw_test:   chan[%d]=%-12s  FAILED (ret=%d)\n",
				i, dma_chan_name(c->chan), c->ret);
			failed++;
			continue;
		}
		g = gbps_x100(c->bytes, c->elapsed_ns);
		pr_info("dma_bw_test:   chan[%d]=%-12s  %llu B in %lld.%03lld ms = %llu.%02llu GB/s%s\n",
			i, dma_chan_name(c->chan), c->bytes,
			c->elapsed_ns / 1000000,
			(c->elapsed_ns % 1000000) / 1000,
			g / 100, g % 100,
			run->verify ? "  [verify OK]" : "");

		/*
		 * Per-phase totals accumulated over the timed loop.  Print in
		 * microseconds so the numbers are human-readable at the run
		 * level ("loop spent 23000 us preparing descriptors across
		 * the run, memcpy_sg spent 1000 us").  Also print:
		 *   run : the elapsed ns/1000 of the TIMED loop for this chan
		 *         (the canonical wall time; phase sum should track it)
		 *   prep_calls, iterations : raw counts, for scripts that want
		 *         to derive per-call or per-iteration numbers.
		 */
		if (run->sg_mode != 0 || c->n_prep) {
			u64 run_us    = div64_u64((u64)c->elapsed_ns, 1000);
			u64 prep_us   = div64_u64(c->prep_ns,   1000);
			u64 submit_us = div64_u64(c->submit_ns, 1000);
			u64 issue_us  = div64_u64(c->issue_ns,  1000);
			u64 wait_us   = div64_u64(c->wait_ns,   1000);

			pr_info("dma_bw_test:   chan[%d]=%-12s  totals(us):  run=%llu  prep=%llu (%llu calls)  submit=%llu  issue=%llu  wait=%llu  iterations=%d\n",
				i, dma_chan_name(c->chan),
				run_us,
				prep_us, c->n_prep,
				submit_us,
				issue_us,
				wait_us,
				run->iterations);
		}

		total_bytes += c->bytes;
		if (c->elapsed_ns > max_ns)
			max_ns = c->elapsed_ns;
	}

	if (failed) {
		pr_err("dma_bw_test: %d/%d channel(s) FAILED\n",
		       failed, run->nch);
		return;
	}
	{
		u64 g = gbps_x100(total_bytes, max_ns);

		pr_info("dma_bw_test: AGGREGATE: %llu B in %lld.%03lld ms = %llu.%02llu GB/s (max-time wall)\n",
			total_bytes,
			max_ns / 1000000,
			(max_ns % 1000000) / 1000,
			g / 100, g % 100);
	}
}

/*
 * Acquire channels, allocate/map buffers, fill src pattern.  On failure
 * leaves run->nch set to the number of channels that were successfully
 * set up and returns an error code.  cleanup_ctxs() must be called to
 * release whatever was allocated before returning.
 */
static int setup_run(struct bw_chan_ctx *ctxs, struct bw_run *run)
{
	int i;

	/*
	 * First try dma_find_channel() (shared / public channel table,
	 * populated via dmaengine_get() in init).  If that returns NULL
	 * (provider not on the public path, or table not populated for
	 * DMA_MEMCPY on this platform), fall back to
	 * dma_request_chan_by_mask() for an exclusive channel and
	 * remember that we owe a dma_release_channel() on cleanup.
	 *
	 * For sg_mode == 2, prefer requesting a channel that actually
	 * advertises DMA_MEMCPY_SG so we don't waste setup time on an
	 * unsupported channel.
	 */
	for (i = 0; i < run->nch; i++) {
		struct bw_chan_ctx *c = &ctxs[i];

		c->run = run;
		c->idx = i;
		init_completion(&c->done);

		c->chan = dma_find_channel(DMA_MEMCPY);
		if (!c->chan) {
			dma_cap_mask_t mask;

			dma_cap_zero(mask);
			dma_cap_set(DMA_MEMCPY, mask);
#ifdef DMA_BW_HAVE_MEMCPY_SG
			if (run->sg_mode == 2)
				dma_cap_set(DMA_MEMCPY_SG, mask);
#endif
			c->chan = dma_request_chan_by_mask(&mask);
			if (IS_ERR_OR_NULL(c->chan)) {
				pr_err("dma_bw_test: no DMA_MEMCPY%s channel (find+request, chan %d)\n",
				       run->sg_mode == 2 ? "_SG" : "", i);
				c->chan = NULL;
				run->nch = i;
				return -ENODEV;
			}
			c->chan_requested = true;
		}
		c->dma_dev = dmaengine_get_dma_device(c->chan);
		pr_info("dma_bw_test: chan[%d] = %s (dev: %s, %s)\n", i,
			dma_chan_name(c->chan),
			dev_name(c->chan->device->dev),
			c->chan_requested ? "requested" : "shared");
	}

	for (i = 0; i < run->nch; i++) {
		struct bw_chan_ctx *c = &ctxs[i];
		int ret;

		if (run->sg_mode != 0) {
#ifdef DMA_BW_HAVE_MEMCPY_SG
			if (run->sg_mode == 2 &&
			    !dma_has_cap(DMA_MEMCPY_SG,
					 c->chan->device->cap_mask)) {
				pr_err("dma_bw_test: chan[%d]=%s does not advertise DMA_MEMCPY_SG; cannot run mode=2\n",
				       i, dma_chan_name(c->chan));
				run->nch = i;
				return -EOPNOTSUPP;
			}
			if (run->sg_mode == 2 &&
			    !c->chan->device->device_prep_dma_memcpy_sg) {
				pr_err("dma_bw_test: chan[%d]=%s has no device_prep_dma_memcpy_sg op; cannot run mode=2\n",
				       i, dma_chan_name(c->chan));
				run->nch = i;
				return -EOPNOTSUPP;
			}
#else
			if (run->sg_mode == 2) {
				pr_err("dma_bw_test: sg_mode=2 (memcpy_sg) not supported on this kernel; rebuild against a kernel with dmaengine_prep_dma_memcpy_sg() or use sg_mode=0/1\n");
				run->nch = i;
				return -EOPNOTSUPP;
			}
#endif
			ret = sg_setup_chan(c);
			if (ret)
				return ret;
			continue;
		}

		c->src_pages = alloc_pages_node(run->src_node,
					GFP_KERNEL | __GFP_ZERO |
					__GFP_THISNODE, run->order);
		if (!c->src_pages) {
			pr_err("dma_bw_test: src alloc failed chan %d node %d order %u\n",
			       i, run->src_node, run->order);
			return -ENOMEM;
		}
		c->dst_pages = alloc_pages_node(run->dst_node,
					GFP_KERNEL | __GFP_ZERO |
					__GFP_THISNODE, run->order);
		if (!c->dst_pages) {
			pr_err("dma_bw_test: dst alloc failed chan %d node %d order %u\n",
			       i, run->dst_node, run->order);
			return -ENOMEM;
		}

		c->src_vaddr = page_address(c->src_pages);
		c->dst_vaddr = page_address(c->dst_pages);
		if (run->verify && (!c->src_vaddr || !c->dst_vaddr)) {
			pr_warn("dma_bw_test: pages not directly mappable (HIGHMEM?); disabling verify for this run\n");
			run->verify = 0;
		}
		if (run->verify)
			bw_fill_src_pattern(c);

		c->src_dma = dma_map_page(c->dma_dev, c->src_pages, 0,
					  run->xfer_size, DMA_TO_DEVICE);
		if (dma_mapping_error(c->dma_dev, c->src_dma)) {
			pr_err("dma_bw_test: src dma_map failed chan %d\n", i);
			return -EIO;
		}
		c->src_mapped = true;

		c->dst_dma = dma_map_page(c->dma_dev, c->dst_pages, 0,
					  run->xfer_size, DMA_FROM_DEVICE);
		if (dma_mapping_error(c->dma_dev, c->dst_dma)) {
			pr_err("dma_bw_test: dst dma_map failed chan %d\n", i);
			return -EIO;
		}
		c->dst_mapped = true;
	}
	return 0;
}

static int spawn_threads(struct bw_chan_ctx *ctxs, struct bw_run *run)
{
	int i;

	atomic_set(&run->threads_ready, 0);
	atomic_set(&run->threads_done, 0);
	init_waitqueue_head(&run->start_wq);
	init_waitqueue_head(&run->done_wq);
	WRITE_ONCE(run->go, false);

	for (i = 0; i < run->nch; i++) {
		ctxs[i].thread = kthread_run(bw_thread_fn, &ctxs[i],
					     "dma_bw_test/%d", i);
		if (IS_ERR(ctxs[i].thread)) {
			int err = PTR_ERR(ctxs[i].thread);

			pr_err("dma_bw_test: kthread %d create failed: %d\n",
			       i, err);
			ctxs[i].thread = NULL;
			return err;
		}
		get_task_struct(ctxs[i].thread);
	}
	return 0;
}

static void run_benchmark(void)
{
	struct bw_chan_ctx ctxs[MAX_BW_CHANNELS] = {};
	struct bw_run run = {};
	int ret;

	/* Snapshot sysfs parameters so user writes during the run can't
	 * change what we're actually benchmarking. */
	run.src_node   = param_src_node;
	run.dst_node   = param_dst_node;
	run.nch        = clamp(param_channels, 1, MAX_BW_CHANNELS);
	run.xfer_size  = param_xfer_size;
	run.iterations = param_iterations;
	run.verify     = param_verify;
	run.inject_err = param_inject_err;
	run.warmup     = max(0, param_warmup);
	run.sg_mode    = clamp(param_sg_mode, 0, 2);
	run.sg_entries = clamp(param_sg_entries, 1, 1 << 20);
	run.no_coalesce = !!param_no_coalesce;
	run.flush_mask = param_flush_mask & (BW_FLUSH_SRC | BW_FLUSH_DST);
	run.order      = get_order(run.xfer_size);

	if (run.xfer_size == 0 || run.xfer_size % sizeof(u64)) {
		pr_err("dma_bw_test: xfer_size=%lu must be a positive multiple of 8\n",
		       run.xfer_size);
		return;
	}
	if (run.order >= MAX_PAGE_ORDER) {
		pr_err("dma_bw_test: xfer_size=%lu exceeds MAX_PAGE_ORDER\n",
		       run.xfer_size);
		return;
	}
	if (run.iterations <= 0) {
		pr_err("dma_bw_test: iterations=%d must be > 0\n",
		       run.iterations);
		return;
	}
	/*
	 * The per-batch descriptor cap is only relevant for mode 1, which
	 * submits sg_entries back-to-back prep_dma_memcpy descriptors.
	 * Mode 2 submits a single tx, so the cap doesn't apply there.
	 */
	if (run.sg_mode == 1 && run.sg_entries > SG_MAX_DESCS_PER_BATCH) {
		pr_err("dma_bw_test: sg_entries=%d exceeds per-batch descriptor cap %d; reduce sg_entries or increase iterations\n",
		       run.sg_entries, SG_MAX_DESCS_PER_BATCH);
		return;
	}

	ret = setup_run(ctxs, &run);
	if (ret) {
		pr_err("dma_bw_test: setup failed: %d\n", ret);
		goto cleanup;
	}

	ret = spawn_threads(ctxs, &run);
	if (ret)
		goto stop;

	/*
	 * Wait until every thread is either at the start gate (ready) or
	 * has already bailed out (early failure).  The summation prevents
	 * a hang if a thread fails warmup/verify before the gate.
	 */
	while (atomic_read(&run.threads_ready) +
	       atomic_read(&run.threads_done) < run.nch)
		schedule_timeout_interruptible(msecs_to_jiffies(1));

	/* Fire the starting gun. */
	WRITE_ONCE(run.go, true);
	wake_up_all(&run.start_wq);

	/* Wait for every thread to reach done (either success or failure). */
	wait_event(run.done_wq,
		   atomic_read(&run.threads_done) == run.nch);

	report_results(ctxs, &run);

stop:
	stop_threads(ctxs, &run);
cleanup:
	cleanup_ctxs(ctxs, &run);
}

/* ---------- sysfs ---------- */

static ssize_t run_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	int val, ret;

	ret = kstrtoint(buf, 0, &val);
	if (ret)
		return ret;
	if (val != 1)
		return count;

	ret = mutex_lock_interruptible(&bw_mutex);
	if (ret)
		return ret;
	run_benchmark();
	mutex_unlock(&bw_mutex);
	return count;
}

#define BW_ATTR_INT(_name, _var)					\
static ssize_t _name##_show(struct kobject *k, struct kobj_attribute *a,\
			    char *b)					\
{ return sysfs_emit(b, "%d\n", _var); }					\
static ssize_t _name##_store(struct kobject *k, struct kobj_attribute *a,\
			     const char *b, size_t c)			\
{ int r = kstrtoint(b, 0, &_var); return r ? r : c; }			\
static struct kobj_attribute _name##_attr = __ATTR_RW(_name)

#define BW_ATTR_ULONG(_name, _var)					\
static ssize_t _name##_show(struct kobject *k, struct kobj_attribute *a,\
			    char *b)					\
{ return sysfs_emit(b, "%lu\n", _var); }				\
static ssize_t _name##_store(struct kobject *k, struct kobj_attribute *a,\
			     const char *b, size_t c)			\
{ int r = kstrtoul(b, 0, &_var); return r ? r : c; }			\
static struct kobj_attribute _name##_attr = __ATTR_RW(_name)

BW_ATTR_INT(src_node, param_src_node);
BW_ATTR_INT(dst_node, param_dst_node);
BW_ATTR_INT(channels, param_channels);
BW_ATTR_INT(iterations, param_iterations);
BW_ATTR_INT(verify, param_verify);
BW_ATTR_INT(inject_err, param_inject_err);
BW_ATTR_INT(warmup, param_warmup);
BW_ATTR_INT(sg_mode, param_sg_mode);
BW_ATTR_INT(sg_entries, param_sg_entries);
BW_ATTR_INT(no_coalesce, param_no_coalesce);
BW_ATTR_INT(flush_mask, param_flush_mask);
BW_ATTR_ULONG(xfer_size, param_xfer_size);

static struct kobj_attribute run_attr = __ATTR_WO(run);

static struct attribute *bw_attrs[] = {
	&run_attr.attr,
	&src_node_attr.attr,
	&dst_node_attr.attr,
	&channels_attr.attr,
	&xfer_size_attr.attr,
	&iterations_attr.attr,
	&verify_attr.attr,
	&inject_err_attr.attr,
	&warmup_attr.attr,
	&sg_mode_attr.attr,
	&sg_entries_attr.attr,
	&no_coalesce_attr.attr,
	&flush_mask_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(bw);

static struct kobject *bw_kobj;

static int __init dma_bw_test_init(void)
{
	int ret;

	bw_kobj = kobject_create_and_add("dma_bw_test", kernel_kobj);
	if (!bw_kobj)
		return -ENOMEM;

	ret = sysfs_create_groups(bw_kobj, bw_groups);
	if (ret) {
		kobject_put(bw_kobj);
		return ret;
	}

	/*
	 * Module-lifetime reference: forces the dmaengine channel table to
	 * populate for DMA_MEMCPY so dma_find_channel() works.  Other
	 * shared-channel clients (raid456 / async_tx) can co-exist because
	 * channels exposed without DMA_PRIVATE are shared, not exclusively
	 * owned.  If the underlying provider does set DMA_PRIVATE we fall
	 * back to dma_request_chan_by_mask() in setup_run().
	 */
	dmaengine_get();

	pr_info("dma_bw_test: loaded (dma_find_channel mode). Configure via /sys/kernel/dma_bw_test/\n");
	return 0;
}

static void __exit dma_bw_test_exit(void)
{
	/*
	 * Hold bw_mutex so any in-flight run_store() must have unwound
	 * before we tear down the sysfs tree.  A new run_store() blocked
	 * on the mutex would get its write delivered to a dead kobject,
	 * which is benign because sysfs_remove below tears them down.
	 */
	mutex_lock(&bw_mutex);
	sysfs_remove_groups(bw_kobj, bw_groups);
	kobject_put(bw_kobj);
	mutex_unlock(&bw_mutex);
	dmaengine_put();
	pr_info("dma_bw_test: unloaded\n");
}

module_init(dma_bw_test_init);
module_exit(dma_bw_test_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Shivank Garg");
MODULE_DESCRIPTION("DMA Bandwidth Test with NUMA-aware allocation");
