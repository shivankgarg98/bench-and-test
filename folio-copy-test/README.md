# folio-copy-test

In-kernel A/B benchmark for `folio_copy()` and `folio_mc_copy()`.

The kernel module times the two helpers via `ktime_get_ns()` between
freshly-allocated `(src, dst)` folio pairs of a chosen order on a
chosen `(src_node, dst_node)` NUMA pair.  Per-iteration cache flush
and warm-up behaviour are configurable through debugfs.

## Files

| File | What it is |
|---|---|
| [`folio_copy_ab_bench.c`](folio_copy_ab_bench.c) | Out-of-tree kernel module.  Exposes `/sys/kernel/debug/folio_copy_ab/`. |
| [`Makefile`](Makefile) | Builds `folio_copy_ab_bench.ko` against `/lib/modules/$(uname -r)/build` (or whatever you pass as `KDIR=`). |
| [`bench-folio-copy.sh`](bench-folio-copy.sh) | Sweeps orders × NUMA pairs × scenarios × reps; writes one log to `results/`. |
| [`parse-folio-copy.py`](parse-folio-copy.py) | Renders one log as a single-kernel table or two logs as an A/B speedup table. |
| [`selftest.sh`](selftest.sh) | Quick correctness check (`cat /sys/kernel/debug/folio_copy_ab/selftest`). |

## Building

```sh
make                         # uses /lib/modules/$(uname -r)/build
make KDIR=/path/to/linux     # build against a specific source tree
```

If `make` complains that the headers are missing, install them:

```sh
# Debian/Ubuntu
sudo apt install linux-headers-$(uname -r)

# Fedora/RHEL
sudo dnf install kernel-devel-$(uname -r)
```

## Running

```sh
sudo ./selftest.sh           # correctness; expect "PASS"
sudo ./bench-folio-copy.sh   # full bench, writes results/ab_<rel>_<ts>.log
```

To compare two kernels:

1. Boot kernel A.  Build the module here (`make`).  Run the bench.
2. Reboot into kernel B (e.g. patched).  Build the module again
   (the `vermagic` must match — that's why we ship sources, not
   binaries).  Run the bench again.
3. Run the parser with both logs:

   ```sh
   python3 ./parse-folio-copy.py results/ab_<A>.log results/ab_<B>.log
   ```

## debugfs interface

After loading, the module creates `/sys/kernel/debug/folio_copy_ab/`
with the following knobs:

| File | r/w | Meaning |
|---|---|---|
| `order` | rw | Folio order (0..MAX_PAGE_ORDER, where 0 = single 4 KB page, 9 = 2 MB folio). |
| `src_node` | rw | NUMA node to allocate the source folio on. |
| `dst_node` | rw | NUMA node to allocate the destination folio on. |
| `bytes_total` | rw | Total bytes to copy per `cat run`.  Iters = `bytes_total / folio_bytes`. |
| `flush` | rw | `1` = stream a 128 MB victim buffer between iterations to evict caches; `0` = leave caches hot. |
| `warmup` | rw | Minimum number of untimed warm-up copies before timing.  The module may auto-scale this up for cache-hot, small-total scenarios so L2/L3 is fully seeded before the first timed iteration. |
| `max_iters` | rw | Cap derived `iters` at this value (`0` = unlimited).  Useful with `flush=1` at small orders to keep run-time bounded. |
| `copy_fn` | rw | `0` = `folio_mc_copy` only; `1` = `folio_copy` only; `2` = both (default). |
| `run` | r | Reading triggers the bench and emits a `RESULT` line per selected `copy_fn`. |
| `kernel` | r | Reads the running kernel's `UTS_RELEASE` + `UTS_VERSION`. The bench driver tags every log file with this string. |
| `selftest` | r | Reading triggers a quick correctness pass and prints PASS/FAIL per (fn, order). |

### `RESULT` line format

```
RESULT fn=<folio_mc_copy|folio_copy>
       order=N src=A dst=B pages=P bytes=B iters=I
       bytes_total=T flush=F warmup=W warmup_eff=E
       total_ns=...  avg_ns=...
       min_ns=...    max_ns=...
       throughput_GBps=<bytes/iters/total_ns>
```

`warmup_eff` is the warm-up count actually executed (may be larger
than `warmup` because the module auto-bumps it for cache-hot,
small-total scenarios — see "scenarios" below).

## Bench driver scenarios

`bench-folio-copy.sh` runs four scenarios per (order, direction) cell:

| ID | bytes_total | flush | min_order | What it measures |
|---|---|---|---|---|
| A | 2 MB | 0 | 0 | Cache-hot, single-folio working set |
| B | 2 MB | 1 | 0 | Cache-cold, single-folio working set |
| C | 1 GB | 0 | 0 | Cache-hot, amortised over 1 GB total |
| D | 1 GB | 1 | 6 | Cache-cold, amortised over 1 GB total.  Skipped for orders < 6 because the per-iter cache flush would dominate (e.g. ~262144 iters at order 0). |

The defaults sweep orders `{0, 2, 4, 6, 7, 8, 9}` over directions
`{0->0, 0->1, 0->2, 2->0}` (`2` is a CXL.mem node on the test
system; replace with the topology of your machine via
`DIRECTIONS="..."`).

## Driver tunables (env vars)

`bench-folio-copy.sh` reads its parameters from environment variables
so an A/B comparison only differs by which kernel is booted:

| Variable | Default | Meaning |
|---|---|---|
| `ORDERS` | `0 2 4 6 7 8 9` | Folio orders to sweep.  `0` = base 4 KB page, `9` = 2 MB folio. |
| `DIRECTIONS` | `0:0 0:1 0:2 2:0` | Space-separated `src:dst` NUMA pairs.  Replace `2:` with whichever node id is your CXL.mem (or another DRAM node) on this machine. |
| `REPEATS` | `10` | Repetitions per cell.  Mean / stdev / `!` noise-flag in the parser tables come from this. |
| `PIN_CPU` | `auto` | CPU id for `taskset -c`.  `auto` resolves to the first CPU on the source node — closest possible bench thread to where the source folio lives.  Set to a specific CPU (e.g. an isolcpu) for the lowest-noise configuration. |
| `KDIR` | `/lib/modules/$(uname -r)/build` | (`make` only) Kernel source tree to build the module against. |

## Module debugfs knobs (advanced)

For one-off probing without using the driver script, the module
exposes `/sys/kernel/debug/folio_copy_ab/` directly.  See the table in
the "debugfs interface" section above for `bytes_total`, `flush`,
`warmup`, `max_iters`, `copy_fn`, etc., and pipe `cat run` to a file.

## Reproducing the upstream-submission numbers

The numbers cited in the patch and cover letter were produced with:

```sh
sudo ../tools/bench-prep.sh 4
sudo PIN_CPU=4 ./bench-folio-copy.sh
```

on a Zen 5 system booted with the
[`tools/kernel-cmdline-quiet.txt`](../tools/kernel-cmdline-quiet.txt)
boot cmdline; ten reps per cell; the resulting log was diffed against
a baseline-kernel log with `parse-folio-copy.py`.

## License

GPL-2.0.  See [`../LICENSE`](../LICENSE).
