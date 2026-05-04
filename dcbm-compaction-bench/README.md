# dcbm-compaction-bench

Measures the effect of DMA-offloaded page migration on direct
compaction.  The DMA Core Batch Migrator (DCBM) replaces
`folio_mc_copy()` in the migration data path with a `dmaengine`
memcpy submission, freeing the CPU during the actual byte copy.  The
benchmarks here quantify two things:

1. **Wall time / pages migrated** for `nr_hugepages` allocations on a
   fragmented node, with and without DMA offload.
2. **CPU cycles freed** for a competing workload pinned to the same
   CPU as the compaction task, with and without DMA offload.

Both use the same fragmenter / hog pair in this directory and the
same `compact_alloc.ko` to deterministically trigger compaction; the
only thing that varies is whether `/sys/kernel/dcbm/offloading` is on.

## Files

| File | What it is |
|---|---|
| [`frag.c`](frag.c) | NUMA-aware fragmenter: anonymous mmap + per-2 MB MADV_DONTNEED so no order-9 free block survives.  Holds pinned pages until SIGTERM. |
| [`hog.c`](hog.c) | Tight-loop CPU hog used by busy-mode benchmarks.  Writes its iteration count to a file on SIGTERM, used as the comparison metric. |
| [`Makefile`](Makefile) | Builds `frag` and `hog` with `-O2 -Wall -Wextra`. |
| [`compact_alloc/`](compact_alloc/) | Out-of-tree kernel module.  Allocates `target_hp` order-9 pages on `node` (with optional `pin_cpu`).  Each allocation enters the slow path and triggers direct compaction with real page migration.  Exposes `nr_allocated`, `nr_failed`, `elapsed_us` via module sysfs. |
| [`bench-compaction.sh`](bench-compaction.sh) | Single-shot, six-mode A/B (`baseline`, `cpu`, `dma`, `busy-baseline`, `busy-cpu`, `busy-dma`).  Each mode runs once on a freshly booted system; reboot between modes for a clean buddy state.  Saves `result-${MODE}.txt` per run; with `--mode result` prints the comparison table. |
| [`bench-cpu-freed.sh`](bench-cpu-freed.sh) | Multi-round CPU-freed measurement.  Pin compaction + hog to the same CPU; compare hog iteration counts with DCBM off vs on. |
| [`kernel-src-snapshots/`](kernel-src-snapshots/) | Pinned copies of out-of-tree kernel sources the benches depend on (`dcbm_sg.c`).  Snapshot only; if your tree has the live source, that takes precedence. |
| [`reference-results/`](reference-results/) | Captured `result-*.txt` files from previous runs at 50 % and 95 % per-2 MB fragmentation.  Use as a sanity-check baseline when porting to a new machine. |

## Building

```sh
sudo apt install linux-headers-$(uname -r)   # Debian / Ubuntu
sudo dnf install kernel-devel-$(uname -r)    # Fedora / RHEL

make                              # builds frag, hog
make -C compact_alloc             # builds compact_alloc.ko
```

The `dma` / `busy-dma` modes also need `dcbm.ko`.  Either boot a
kernel with DCBM compiled in (so `/sys/kernel/dcbm/` is present), or
build the module out-of-tree and pass `--dcbm-ko /path/to/dcbm.ko`.

## Running

### Single-shot A/B (recommended)

Each mode wants a fresh boot; that prevents residual fragmentation
from a previous run skewing the comparison.

```sh
# Boot generic / un-patched kernel:
sudo ./bench-compaction.sh --mode baseline      [--node 1 --target-hp 16384 ...]
# Reboot:
sudo ./bench-compaction.sh --mode busy-baseline

# Boot patched kernel:
sudo ./bench-compaction.sh --mode cpu           # patched, DMA off
sudo ./bench-compaction.sh --mode dma --dcbm-ko /path/to/dcbm.ko
sudo ./bench-compaction.sh --mode busy-cpu
sudo ./bench-compaction.sh --mode busy-dma --dcbm-ko /path/to/dcbm.ko
```

Each run saves `result-${MODE}.txt` under `--outdir` (default
`/tmp/dcbm-compaction-bench`).  When the modes you want are all
present, print the comparison:

```sh
sudo ./bench-compaction.sh --mode result \
        --outdir /tmp/dcbm-compaction-bench
```

### CPU-freed measurement

Pins compaction and a CPU-hog workload to the same CPU and reports
how much extra hog throughput DCBM delivered:

```sh
sudo ./bench-cpu-freed.sh --rounds 5 \
        --dcbm-ko /path/to/dcbm.ko \
        --target-hp 10000
```

Output: a per-round CSV plus a "DMA freed N% additional CPU"
summary line.  See
[`reference-results/free50/result-busy-cpu.txt`](reference-results/free50/result-busy-cpu.txt)
and
[`reference-results/free50/result-busy-dma.txt`](reference-results/free50/result-busy-dma.txt)
for the kind of numbers a successful run produces.

## What gets measured

`bench-compaction.sh` writes one line per metric, key=value style,
to `result-${MODE}.txt`:

| key                | meaning |
|--------------------|---------|
| `mode`             | one of baseline/cpu/dma/busy-baseline/busy-cpu/busy-dma |
| `kernel`           | `uname -r` |
| `node`, `pin_cpu`  | NUMA node fragmented and CPU compaction was pinned to |
| `free_pct`         | per-2 MB fragmentation (the higher, the easier to compact) |
| `target_hp`, `hp_got` | hugepages requested and actually allocated |
| `wall_ms`          | wall-clock time of the `insmod compact_alloc.ko` |
| `module_us`        | the module's own `elapsed_us` (allocation loop only) |
| `migrated`         | delta of `pgmigrate_success` from `/proc/vmstat` |
| `mig_failed`       | delta of `pgmigrate_fail` |
| `dma_copied`       | DCBM `folios_migrated` (zero in non-`dma` modes) |
| `stalls`           | delta of `compact_stall` |
| `migrate_scanned`, `free_scanned` | delta of the matching vmstat counters |
| `us_per_page`      | `wall_ms × 1000 / migrated` |
| `hog_iters`        | competing-workload iteration count (busy-* modes) |
| `cpu_user_bp`, `cpu_sys_bp`, `cpu_idle_bp` | basis-points of `pin_cpu`'s time, summed across `/proc/stat` deltas |

The format is intentionally `bash`-sourceable: `--mode result` simply
sources every `result-*.txt` in `--outdir`.

## Common gotchas

* **Reboot between modes.**  After a successful compaction run the
  buddy free-list looks different from a freshly booted state
  (stable physical-page ordering), and a follow-up fragmentation
  takes longer / produces a different distribution.  The single-shot
  design exists precisely to side-step this; if you're tight on
  reboot budget, document which results came from the same boot
  session and treat the rest as A/B-only-relative-to-each-other.

* **`free_pct` matters a lot.**  The reference results in
  `reference-results/free50/` and `reference-results/free95/` show
  the same `cpu` / `dma` / busy modes at very different fragmentation
  levels: `free_pct=50` means the fragmenter holds half of every
  2 MB region pinned (light fragmentation, compaction is short),
  while `free_pct=95` is the worst case the script will configure
  (compaction has to migrate almost everything).  The `dma` win is
  larger at `free_pct=95` because the *amount of byte-copy work* is
  larger; for picking a single test point, `free_pct=50` is the
  realistic / boring case.

* **`numa_balancing=0` is enforced.**  The bench script writes
  `vm.compaction_proactiveness=0` and `kernel.numa_balancing=0` on
  every run.  This makes the only kernel-level page mover during the
  timed window the explicit compaction we triggered, which is the
  variable under test; otherwise NUMA-balancing migrations get
  mixed into `pgmigrate_success` and skew the result.

* **`compact_alloc.ko` uses `__GFP_NOFAIL`.**  The module retries
  until it has all `target_hp` pages or `timeout_s` elapses.
  This is intentional: we want every comparison run to migrate the
  same number of pages.  If your machine cannot allocate
  `target_hp` order-9 pages even with full compaction, lower
  `--target-hp` rather than raise `--free-pct`.

## Reference numbers

Captured on a Zen 5 + CXL.mem system, kernel 7.0.0-rc2(+) with the
DCBM patch series, `target_hp=16384` (32 GiB of 2 MB pages),
`pin_cpu=32`:

| mode            | wall_ms (free_pct=50) | wall_ms (free_pct=95) | DCBM `folios_migrated` |
|-----------------|----------------------:|----------------------:|-----------------------:|
| `baseline`      |               16708   |                 -     |                      0 |
| `cpu` (patched) |               16451   |                 -     |                      0 |
| `dma`           |               18887   |                 -     |              4,623,181 |
| `busy-baseline` |               33256   |                 -     |                      0 |
| `busy-cpu`      |                  -    |                 -     |                      0 |
| `busy-dma`      |                  -    |                 -     |                  > 0 |

The interesting metric in the `busy-*` rows isn't wall time but
the `hog_iters` delta (CPU returned to the competing workload); see
the captured files in `reference-results/`.

## Reproducing the upstream-submission numbers

```sh
sudo ../tools/bench-prep.sh 4
sudo ./bench-compaction.sh --mode <each mode in turn>  # reboot between modes
sudo ./bench-cpu-freed.sh --dcbm-ko /path/to/dcbm.ko --rounds 5
```

on a Zen 5 system booted with the
[`tools/kernel-cmdline-quiet.txt`](../tools/kernel-cmdline-quiet.txt)
cmdline.

## License

GPL-2.0-only.  See [`../LICENSE`](../LICENSE).
