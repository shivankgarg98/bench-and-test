# page-migration-test

End-to-end `move_pages(2)` benchmarks measured from userspace.  Two
folio types are supported:

* **hugetlb 2 MB pages** — explicit `MAP_HUGETLB | MAP_HUGE_2MB`.
  Always order 9.  Migrates as compound folios through
  `migrate_pages()`.
* **anon mTHP folios, orders 2..9 (16 KB .. 2 MB)** — anonymous
  memory advised with `MADV_HUGEPAGE` and the per-order mTHP sysfs
  knob set so the fault-in path actually allocates folios at the
  requested order.  Verified per-page via `/proc/self/pagemap` +
  `/proc/kpageflags`.

## Files

| File | What it is |
|---|---|
| [`test-move-measure-hugetlb.c`](test-move-measure-hugetlb.c) | Userspace tool: allocate N hugetlb pages on `src`, migrate them to `dst` with `move_pages(2)`, print wall time. |
| [`test-page-move-mthp.c`](test-page-move-mthp.c) | Same idea for anon mTHP at any order. |
| [`Makefile`](Makefile) | Builds both binaries with `-O2 -Wall -Wextra` against `libnuma`. |
| [`bench-migrate-hugetlb.sh`](bench-migrate-hugetlb.sh) | Driver: reserves hugepages, sweeps directions x reps, writes one log to `results/`. |
| [`bench-migrate-mthp.sh`](bench-migrate-mthp.sh) | Driver: per order, configures mTHP sysfs, sweeps directions x reps; restores the original sysfs state on exit. |
| [`set-mthp.sh`](set-mthp.sh) | Helper used by `bench-migrate-mthp.sh`: enables exactly one mTHP order, "never" everywhere else. |
| [`parse-migrate-hugetlb.py`](parse-migrate-hugetlb.py) | Single-log table or A/B comparison for hugetlb logs. |
| [`parse-migrate-mthp.py`](parse-migrate-mthp.py) | Same for mTHP logs.  Flags noisy cells (stdev >= 5% of mean) with `!`. |

## Building

```sh
sudo apt install libnuma-dev          # Debian / Ubuntu
sudo dnf install numactl-devel        # Fedora / RHEL
make
```

Produces `test-move-measure-hugetlb` and `test-page-move-mthp` in
this directory.

## Running

```sh
# Hugetlb 2 MB
sudo ./bench-migrate-hugetlb.sh
# Anon mTHP (orders 2..9)
sudo ./bench-migrate-mthp.sh
```

Each driver writes one log per run to `results/`, tagged with
`uname -r` so A/B logs are obvious.  After running on two kernels
(e.g. baseline and patched), pair them up:

```sh
python3 ./parse-migrate-hugetlb.py \
        results/migrate_<baseline>.log \
        results/migrate_<patched>.log

python3 ./parse-migrate-mthp.py \
        results/migrate_mthp_<baseline>.log \
        results/migrate_mthp_<patched>.log
```

## Driver tunables (env vars)

| Variable | Default | Used by | Meaning |
|---|---|---|---|
| `PIN_CPU` | `auto` (first CPU on src node) | both | CPU id for `taskset -c`.  Pin the bench thread close to where the source folios live; set to a specific isolcpu for the lowest-noise runs. |
| `DIRECTIONS` | `0:1 1:0 0:2 2:0` | both | Space-separated `src:dst` NUMA pairs.  Override with your machine's topology. |
| `REPEATS` | `10` | both | Reps per cell.  Mean / stdev / `!` noise-flag come from this. |
| `NUM_PAGES` | `512` | hugetlb | Number of 2 MB hugetlb pages migrated per run.  Default is 1 GiB of payload. |
| `RESERVE_PER_NODE` | `4 * NUM_PAGES` | hugetlb | Hugepages reserved per node before the run.  Larger than `NUM_PAGES` to absorb fragmentation. |
| `ORDERS` | `2 3 4 5 6 7 8 9` | mTHP | mTHP orders to sweep.  Order N == 4 KB << N (16 KB .. 2 MB on a 4 KB-base-page kernel). |
| `TOTAL_MB` | `1024` | mTHP | Total bytes to migrate per cell.  `page_count = TOTAL_MB / pagesize`. |
| `TOOL` / `SET_MTHP` | (in this directory) | both | Override the location of the userspace tool / set-mthp.sh helper. |

## Common gotchas

* **Hugetlb pages must be reserved before mmap.**
  `bench-migrate-hugetlb.sh` writes
  `/sys/devices/system/node/nodeN/hugepages/hugepages-2048kB/nr_hugepages`
  before each run.  If a node refuses to reserve them (no contiguous
  memory, or hugetlb support disabled on that node), the script
  prints a `WARN:` and skips it.

* **`MPOL_BIND` policy must stay active until every hugetlb page
  has been touched.**  `mmap(MAP_HUGETLB)` is lazy: physical pages
  are allocated at first-touch, not at mmap time.  If the policy is
  reset to `MPOL_DEFAULT` before every page is faulted, some pages
  may end up on the wrong NUMA node and the test silently measures
  the wrong direction.  `test-move-measure-hugetlb.c` follows the
  correct order: faulted-then-reset.

* **mTHP at high orders may not be allocatable.**  When physical
  memory is fragmented the kernel falls back to a smaller order.
  `test-page-move-mthp.c` checks every faulted page via
  `/proc/self/pagemap` + `/proc/kpageflags`; if the actual order
  doesn't match the requested one, it bails out instead of
  silently reporting a base-page migration number.

* **`drop_caches` between repetitions is intentional.**  Without it,
  some warm-up structures (slab, page table buffers) leak into the
  timed call and inflate the throughput number on later reps.

## Reproducing the upstream-submission numbers

The numbers cited in the patch and cover letter were produced with:

```sh
sudo ../tools/bench-prep.sh 4
sudo PIN_CPU=4 ./bench-migrate-mthp.sh
sudo PIN_CPU=4 ./bench-migrate-hugetlb.sh
```

on a Zen 5 system booted with the
[`tools/kernel-cmdline-quiet.txt`](../tools/kernel-cmdline-quiet.txt)
boot cmdline; ten reps per cell.

## License

GPL-2.0.  See [`../LICENSE`](../LICENSE).
