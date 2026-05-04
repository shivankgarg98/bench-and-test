# test-and-bench

Reproducible benchmark harnesses for Linux MM and DMA-engine work.
Five self-contained suites plus a small page-table inspection
toolbox, each with its own kernel module / user binaries, driver
scripts, parsers, and README:

| Suite | Measures |
|---|---|
| [`folio-copy-test/`](folio-copy-test/) | `folio_copy()` / `folio_mc_copy()` per-folio copy primitives via an in-kernel A/B microbench |
| [`page-migration-test/`](page-migration-test/) | End-to-end `move_pages(2)` on hugetlb 2 MB and anon mTHP folios at orders 2..9 |
| [`dma-bw-test/`](dma-bw-test/) | dmaengine memcpy bandwidth with three submission paths: single-descriptor, per-segment loop, and `dmaengine_prep_dma_memcpy_sg` batch |
| [`dcbm-compaction-bench/`](dcbm-compaction-bench/) | Direct-compaction wall time and CPU cycles freed for a competing workload, with and without the DMA Core Batch Migrator (DCBM) page-migration offload |
| [`kernel-replication-bench/`](kernel-replication-bench/) | Tiny syscall microbenchmarks (fork / mmap / open-close / mount / kill) used to evaluate per-NUMA-node kernel text/RO-data replication |
| [`pagetable-tools/`](pagetable-tools/) | Inspection helpers for `/proc/<pid>/pagemap`, `/proc/kpageflags`, and the kernel `ptdump` output.  Not a benchmark suite — these are debug utilities for "where did the kernel actually allocate this folio?" investigations |

The suites share a common style:

* every driver script is a thin shell wrapper that reads its
  parameters from environment variables, writes one self-describing
  log per run under `<suite>/results/`, and is reproducible cross-
  machine without per-machine patches;
* every parser accepts one log (single-table summary) or two logs
  (baseline-vs-patched A/B with mean ± stdev and a `!` flag for
  noisy rows);
* every kernel module ships as out-of-tree source with a one-line
  `make` against `/lib/modules/$(uname -r)/build`;
* every suite has a per-directory `README.md` documenting the sysfs
  / debugfs interface, the env-var tunables, and the common gotchas.

Optional system-tuning helpers for low-noise runs live under
[`tools/`](tools/).

## Why these suites exist together

The five suites are independent — you can clone and run any one of
them without touching the others — but they share infrastructure and
together they cover the full mm-tiering A/B story:

* `folio-copy-test/` isolates the **copy primitive** that page
  migration ultimately calls.  It's the smallest possible unit under
  test.
* `page-migration-test/` measures the **end-to-end `move_pages(2)`
  path** that the kernel exposes to userspace, which is what
  realistic tiering policies (move_pages, NUMA balancing, demotion)
  actually exercise.
* `dma-bw-test/` measures the **dmaengine layer** that DCBM sits on
  top of, so a regression in either DMA throughput or DMA
  per-descriptor cost is visible without DCBM in the picture.
* `dcbm-compaction-bench/` measures **direct compaction** wall time
  and the CPU cycles DCBM frees for a co-running workload.  This is
  where the "DMA-offloaded migration" pitch lands or doesn't.
* `kernel-replication-bench/` is the orthogonal piece: **syscall path
  cost** when the kernel is or isn't replicated per-node.  Useful as
  a generic syscall-path regression test even outside the
  replication context.

## Quick start

```sh
# 1. Quiesce the system (optional but strongly recommended).
sudo tools/bench-prep.sh 4

# 2. Microbenchmark folio_copy() / folio_mc_copy() across NUMA pairs.
cd folio-copy-test
make
sudo ./selftest.sh
sudo ./bench-folio-copy.sh

# 3. End-to-end move_pages(2) on anon mTHP and 2 MB hugetlb pages.
cd ../page-migration-test
make
sudo ./bench-migrate-mthp.sh
sudo ./bench-migrate-hugetlb.sh

# 4. dmaengine memcpy A/B/C across modes / channels / xfer sizes.
cd ../dma-bw-test
make
sudo ./bench-dma-bw.sh

# 5. DCBM compaction A/B (run modes one-per-boot; reboot between modes).
cd ../dcbm-compaction-bench
make                  # builds frag, hog
make -C compact_alloc # builds compact_alloc.ko
sudo ./bench-compaction.sh --mode baseline
# reboot...
sudo ./bench-compaction.sh --mode dma --dcbm-ko /path/to/dcbm.ko
sudo ./bench-compaction.sh --mode result    # print comparison

# 6. Syscall microbenches (kernel-replication evaluation).
cd ../kernel-replication-bench
make
sudo ./bench-syscalls.sh
```

To compare a baseline kernel against an optimised kernel, run each
script on each kernel (the logs are tagged with `uname -r`) and feed
both logs to the matching parser.  Logs are written under each
suite's own `results/` subdirectory:

```sh
python3 folio-copy-test/parse-folio-copy.py \
        folio-copy-test/results/ab_<baseline>_*.log \
        folio-copy-test/results/ab_<patched>_*.log

python3 page-migration-test/parse-migrate-mthp.py \
        page-migration-test/results/migrate_mthp_<baseline>_*.log \
        page-migration-test/results/migrate_mthp_<patched>_*.log

python3 dma-bw-test/parse-dma-bw.py \
        dma-bw-test/results/dma_bw_<baseline>_*.log \
        dma-bw-test/results/dma_bw_<patched>_*.log

python3 kernel-replication-bench/parse-syscalls.py \
        kernel-replication-bench/results/syscalls_<baseline>_*.log \
        kernel-replication-bench/results/syscalls_<patched>_*.log
```

For `dcbm-compaction-bench/` the comparison is between key=value
result files rather than logs:

```sh
sudo dcbm-compaction-bench/bench-compaction.sh --mode result \
        --outdir /tmp/dcbm-compaction-bench
```

## Common tunables (env vars)

The bench drivers are intentionally short shell scripts that read
their settings from environment variables.  Defaults match the
reference Zen 5 + CXL.mem topology used to generate the cover-letter
numbers; override per-machine.

| Variable | Default | Used by | Meaning |
|---|---|---|---|
| `PIN_CPU` | `auto` (first CPU on src node) | every script | CPU id passed to `taskset -c`; pin the bench thread close to the source folio. |
| `ORDERS` | `0 2 4 6 7 8 9` (folio-copy) / `2 3 4 5 6 7 8 9` (mTHP) | folio-copy, mTHP | folio orders to sweep. |
| `DIRECTIONS` | `0:0 0:1 0:2 2:0` (folio-copy) / `0:1 1:0 0:2 2:0` (migrate) | folio-copy, migrate | space-separated `src:dst` NUMA pairs; nodes must exist on the host. |
| `REPEATS` | `10` | most drivers | reps per cell, used to derive mean/stdev. |
| `NUM_PAGES` | `512` | hugetlb | hugetlb 2 MB pages migrated per run. |
| `RESERVE_PER_NODE` | `4 * NUM_PAGES` | hugetlb | hugepages reserved per node before the run. |
| `TOTAL_MB` | `1024` | mTHP | total bytes migrated per cell; `page_count = TOTAL_MB / pagesize`. |
| `MODES` / `CHANNELS` / `XFER_SIZES` | see `dma-bw-test/README.md` | dma-bw-test | submission paths, channel counts, per-folio sizes. |
| `NODE` | `1` (compaction) / `1` (replication) | compaction, replication | NUMA node to fragment / pin the test on. |
| `KDIR` | `/lib/modules/$(uname -r)/build` | every kernel-module `make` | source / headers tree to build the module against. |

Per-suite tunables (e.g. the four scenarios in
`bench-folio-copy.sh`, the six modes in `bench-compaction.sh`, the
debugfs / sysfs interface of each kernel module) are documented in
that suite's `README.md`.

## What gets logged

Every run writes a single self-describing log under
`<suite>/results/` tagged with `uname -r`.  The header records the
running kernel, `/proc/cmdline`, the parameters the driver actually
used, and (where available) a topology snapshot from `numactl -H`.
A reviewer only needs the log file to reproduce, diff, or audit a
result.

The exception is `dcbm-compaction-bench/`, which writes one
`result-${MODE}.txt` key=value file per mode (single-shot per boot)
under `--outdir`; running `--mode result` produces the comparison.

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
  `CONFIG_HUGETLBFS`, `CONFIG_NUMA`, `CONFIG_DMA_ENGINE`, kernel headers
  installed under `/lib/modules/$(uname -r)/build` (or pass `KDIR=...`
  to make).
- For `dcbm-compaction-bench/`'s `dma` modes: a kernel that exposes
  `/sys/kernel/dcbm/`, or pass `--dcbm-ko PATH` to a built `dcbm.ko`.
  See `dcbm-compaction-bench/kernel-src-snapshots/README.md` for the
  patch series this refers to.
- Userspace: `gcc`, `make`, `python3`, `numactl`, `libnuma-dev` (for
  `page-migration-test`).
- Root privileges (loads kernel modules, reserves hugepages, drops
  caches, mounts procfs).

## License

GPL-2.0-only.  See [`LICENSE`](LICENSE).
