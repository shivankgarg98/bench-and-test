# mm folio-copy + page-migration test artefacts

Reproducible test suite used to evaluate the `folio_copy()` /
`folio_mc_copy()` batching optimisation
(`mm: batch folio_copy() and folio_mc_copy() via copy_highpages()`).

## Why this exists

`folio_copy()` / `folio_mc_copy()` are the bytes-on-the-wire of every
large-folio path in mm: page migration (`migrate_folio_extra()` and
its move_pages(2) / NUMA-balancing / mTHP / hugetlb / CXL-tiering
callers), KSM, copy-on-write, and migration-driven hot/cold
demotion-promotion in tiered memory.  Their per-page overhead (kmap,
cond_resched, per-page invocation of the architecture copy primitive)
is not visible in microbenchmarks that only copy 4 KB pages, but it
shows up as soon as the workload is touching mTHP- or hugetlb-backed
folios — which is the common case on Zen 5 / SPR / GNR machines with
CXL.mem tiers.

The harness here is built around two complementary measurements:

* an **in-kernel A/B microbench** that times `folio_copy()` /
  `folio_mc_copy()` directly via `ktime_get_ns()`, isolating the
  copy primitive itself; and
* an **end-to-end `move_pages(2)` benchmark** at the user/kernel
  boundary on both 2 MB hugetlb pages and anon mTHP folios across
  orders 2..9, exercising the full migration call site
  (`migrate_pages()` -> `__migrate_folio()` -> `folio_mc_copy()`).

Both produce per-cell mean ± stdev on tagged logs; the parsers
emit speedup tables that flag noisy rows so a reviewer can see the
quality of the underlying measurement, not just the headline number.

The same harness can be reused for any `move_pages(2)` / migration
performance work and is built so that a fresh user on a different
machine can clone, build, run, and parse without any project-specific
patches.

## Repository layout

| Directory | Contents |
|---|---|
| [`folio-copy-test/`](folio-copy-test/) | Out-of-tree kernel module that times `folio_copy()` and `folio_mc_copy()` end-to-end via debugfs.  Includes driver script, parser, and a self-test. |
| [`page-migration-test/`](page-migration-test/) | Userspace `move_pages(2)` benchmarks for 2 MB hugetlb folios and anon mTHP folios across orders 2..9.  Includes drivers, parsers, and an mTHP sysfs configurator. |
| [`tools/`](tools/) | Optional system-tuning helpers used to obtain low-variance numbers (CPU isolation, P-state, IRQ steering). |

Each directory has its own `README.md` with the exact commands.

## Quick start

```sh
# 1. Quiesce the system (optional but strongly recommended)
sudo tools/bench-prep.sh 4

# 2. Microbenchmark folio_copy() / folio_mc_copy() across NUMA pairs
cd folio-copy-test
make
sudo ./selftest.sh                        # correctness check
sudo ./bench-folio-copy.sh                # full run

# 3. End-to-end move_pages(2) on anon mTHP and 2 MB hugetlb pages
cd ../page-migration-test
make
sudo ./bench-migrate-mthp.sh
sudo ./bench-migrate-hugetlb.sh
```

To compare a baseline kernel against an optimised kernel, run each
script on each kernel (the logs are tagged with `uname -r`) and feed
both logs to the matching parser.  Logs are written under each
suite's own `results/` subdirectory (not at the repository root):

```sh
python3 folio-copy-test/parse-folio-copy.py \
        folio-copy-test/results/ab_<baseline>_*.log \
        folio-copy-test/results/ab_<patched>_*.log

python3 page-migration-test/parse-migrate-mthp.py \
        page-migration-test/results/migrate_mthp_<baseline>_*.log \
        page-migration-test/results/migrate_mthp_<patched>_*.log
```

## Common tunables (env vars)

The bench drivers are intentionally short shell scripts that read
their settings from environment variables.  Defaults match the
reference Zen 5 + CXL.mem topology used to generate the cover-letter
numbers; override per-machine.

| Variable | Default | Used by | Meaning |
|---|---|---|---|
| `PIN_CPU` | `auto` (first CPU on src node) | all drivers | CPU id passed to `taskset -c`; pin the bench thread close to the source folio |
| `ORDERS` | `0 2 4 6 7 8 9` (folio-copy) / `2 3 4 5 6 7 8 9` (mTHP) | folio-copy, mTHP | folio orders to sweep |
| `DIRECTIONS` | `0:0 0:1 0:2 2:0` (folio-copy) / `0:1 1:0 0:2 2:0` (migrate) | all drivers | space-separated `src:dst` NUMA pairs; nodes must exist on the host |
| `REPEATS` | `10` | all drivers | reps per cell, used to derive mean/stdev |
| `NUM_PAGES` | `512` | hugetlb | hugetlb 2 MB pages migrated per run |
| `RESERVE_PER_NODE` | `4 * NUM_PAGES` | hugetlb | hugepages reserved per node before the run |
| `TOTAL_MB` | `1024` | mTHP | total bytes migrated per cell; `page_count = TOTAL_MB / pagesize` |
| `KDIR` | `/lib/modules/$(uname -r)/build` | folio-copy `make` | kernel source/headers tree to build the module against |

Per-script details and additional knobs (e.g. the four scenarios in
`bench-folio-copy.sh`, debugfs interface of the kernel module) are
documented in each suite's README.

## What gets logged

Every run writes a single self-describing log under
`<suite>/results/` tagged with `uname -r`.  The header records the
running kernel, `/proc/cmdline`, the parameters the driver actually
used, and (where available) a topology snapshot from `numactl -H` and
the per-order mTHP `enabled` files.  A reviewer only needs the log
file to reproduce, diff, or audit a result.

## Smoke test

Before running a full sweep — especially on a new machine — run the
top-level smoke test to confirm everything builds and at least one
cell produces a result on each suite:

```sh
sudo ./smoke.sh
```

This runs in well under a minute on a quiet machine and exits
non-zero if any step fails.

## Requirements

- Linux kernel built with `CONFIG_DEBUG_FS`, `CONFIG_TRANSPARENT_HUGEPAGE`,
  `CONFIG_HUGETLBFS`, `CONFIG_NUMA`, kernel headers installed under
  `/lib/modules/$(uname -r)/build` (or pass `KDIR=...` to make).
- Userspace: `gcc`, `make`, `python3`, `libnuma-dev` (for the migration tools).
- Root privileges (loads a kernel module, reserves hugepages, etc.).

## License

GPL-2.0-only.  See [`LICENSE`](LICENSE).
