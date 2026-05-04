// SPDX-License-Identifier: GPL-2.0
/*
 * compact_alloc - Force compaction by allocating order-9 pages.
 *
 * Allocates order-9 (2MB) pages on a given NUMA node.  Each allocation
 * enters the page allocator slow path which triggers direct compaction
 * with real page migration (MR_COMPACTION).
 *
 * Module parameters (input):
 *   target_hp  - number of 2MB pages to allocate (default: 16384)
 *   node       - NUMA node to allocate from      (default: 1)
 *   pin_cpu    - CPU to run the allocator on      (default: -1 = any)
 *   nofail     - use __GFP_NOFAIL per allocation  (default: 0)
 *   timeout_s  - abort after N seconds            (default: 300, nofail only)
 *
 * Results exposed via sysfs and dmesg:
 *   /sys/module/compact_alloc/parameters/nr_allocated
 *   /sys/module/compact_alloc/parameters/nr_failed
 *   /sys/module/compact_alloc/parameters/elapsed_us
 */
#include <linux/module.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/slab.h>
#include <linux/ktime.h>
#include <linux/sched.h>
#include <linux/cpumask.h>

#define ORDER 9
#define CONSECUTIVE_FAIL_LIMIT 500

static int target_hp = 16384;
module_param(target_hp, int, 0444);
MODULE_PARM_DESC(target_hp, "Number of order-9 pages to allocate");

static int node = 1;
module_param(node, int, 0444);
MODULE_PARM_DESC(node, "NUMA node to allocate on");

static int pin_cpu = -1;
module_param(pin_cpu, int, 0444);
MODULE_PARM_DESC(pin_cpu, "CPU to pin the allocator to (-1 = any)");

static int nofail;
module_param(nofail, int, 0444);
MODULE_PARM_DESC(nofail, "Use __GFP_NOFAIL (1=yes, default=0)");

static int timeout_s = 300;
module_param(timeout_s, int, 0444);
MODULE_PARM_DESC(timeout_s, "Timeout in seconds (0=unlimited, only with nofail)");

static int nr_allocated;
module_param(nr_allocated, int, 0444);

static int nr_failed;
module_param(nr_failed, int, 0444);

static long elapsed_us;
module_param(elapsed_us, long, 0444);

static struct page **pages;

static void reset_compaction_state(int nid)
{
	pg_data_t *pgdat = NODE_DATA(nid);
	int z;

	for (z = 0; z < MAX_NR_ZONES; z++) {
		struct zone *zone = &pgdat->node_zones[z];

		if (!populated_zone(zone))
			continue;
		zone->compact_defer_shift = 0;
		zone->compact_considered = 0;
		zone->compact_order_failed = ORDER + 1;
	}
}

static int __init compact_alloc_init(void)
{
	ktime_t t0, t1;
	int i, consecutive_fails = 0;

	if (target_hp <= 0 || node < 0 || node >= MAX_NUMNODES ||
	    !node_online(node)) {
		pr_err("compact_alloc: invalid params target_hp=%d node=%d\n",
		       target_hp, node);
		return -EINVAL;
	}

	pages = kvmalloc_array(target_hp, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;

	if (pin_cpu >= 0 && pin_cpu < nr_cpu_ids && cpu_online(pin_cpu)) {
		struct cpumask mask;

		cpumask_clear(&mask);
		cpumask_set_cpu(pin_cpu, &mask);
		set_cpus_allowed_ptr(current, &mask);
		pr_info("compact_alloc: pinned to CPU %d\n", pin_cpu);
	}

	reset_compaction_state(node);

	pr_info("compact_alloc: allocating %d order-%d pages on node %d\n",
		target_hp, ORDER, node);

	nr_allocated = 0;
	nr_failed = 0;
	t0 = ktime_get();

	for (i = 0; i < target_hp; i++) {
		struct page *p;
		gfp_t gfp = GFP_KERNEL | __GFP_COMP | __GFP_THISNODE |
			     __GFP_RETRY_MAYFAIL | __GFP_NOWARN;

		cond_resched();

		if (nofail) {
			ktime_t now = ktime_get();

			if (timeout_s > 0 &&
			    ktime_ms_delta(now, t0) > (s64)timeout_s * 1000) {
				pr_warn("compact_alloc: timeout %ds at %d/%d\n",
					timeout_s, nr_allocated, target_hp);
				break;
			}
			gfp |= __GFP_NOFAIL;
		}

		p = alloc_pages_node(node, gfp, ORDER);
		if (p) {
			pages[nr_allocated++] = p;
			consecutive_fails = 0;
		} else {
			nr_failed++;
			consecutive_fails++;
			if (consecutive_fails % 10 == 0)
				reset_compaction_state(node);
			if (consecutive_fails >= CONSECUTIVE_FAIL_LIMIT)
				break;
		}
	}

	t1 = ktime_get();
	elapsed_us = ktime_us_delta(t1, t0);

	pr_info("compact_alloc: done in %ld.%03ldms  allocated=%d/%d failed=%d\n",
		elapsed_us / 1000, elapsed_us % 1000,
		nr_allocated, target_hp, nr_failed);

	return 0;
}

static void __exit compact_alloc_exit(void)
{
	int i;

	for (i = 0; i < nr_allocated; i++)
		__free_pages(pages[i], ORDER);

	kvfree(pages);
	pr_info("compact_alloc: freed %d order-%d pages\n", nr_allocated, ORDER);
}

module_init(compact_alloc_init);
module_exit(compact_alloc_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Force compaction by allocating order-9 pages");
