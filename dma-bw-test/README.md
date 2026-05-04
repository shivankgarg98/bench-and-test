# dma-bw-test

In-kernel A/B/C benchmark for the three submission paths a dmaengine
provider can drive a memcpy through:

| `sg_mode` | What runs                                                         | Maps to                       |
|-----------|-------------------------------------------------------------------|-------------------------------|
| 0         | One mapped folio per channel; resubmit `prep_dma_memcpy` per iter | Peak engine throughput        |
| 1         | Per-channel SG list; one `prep_dma_memcpy` per segment, per iter  | DCBM-style page migration     |
| 2         | Per-channel SG list; one `prep_dma_memcpy_sg` per batch, per iter | Batched memcpy_sg DCBM variant |

The module exposes `/sys/kernel/dma_bw_test/` and is driven from
userspace by `bench-dma-bw.sh`.  Modes 1 and 2 share the same SG
allocation and DMA mapping path so the only thing that differs between
the two is the number of descriptors submitted; that's what makes the
A/B comparison meaningful for a "should we adopt `prep_dma_memcpy_sg`?"
discussion.

## Files

| File | What it is |
|---|---|
| [`dma_bw_test.c`](dma_bw_test.c) | Out-of-tree kernel module.  Allocates src/dst pages on configurable NUMA nodes, fans out to N kthread workers, times the timed loop with `ktime_get_ns()`, and reports per-channel + AGGREGATE GB/s plus a per-phase (prep / submit / issue / wait) breakdown. |
| [`Makefile`](Makefile) | Builds `dma_bw_test.ko` against `/lib/modules/$(uname -r)/build` (or whatever you pass as `KDIR=`). |
| [`bench-dma-bw.sh`](bench-dma-bw.sh) | Driver: sweeps `(sg_mode, channels, xfer_size)`, RUNS reps each, writes one log per run to `results/`. |
| [`parse-dma-bw.py`](parse-dma-bw.py) | Renders one log as a per-`xfer_size` table, or two logs as an A/B speedup table per cell. |

## Building

```sh
make                         # uses /lib/modules/$(uname -r)/build
make KDIR=/path/to/linux     # build against a specific source tree
```

If `make` complains the headers are missing, install them:

```sh
# Debian / Ubuntu
sudo apt install linux-headers-$(uname -r)

# Fedora / RHEL
sudo dnf install kernel-devel-$(uname -r)
```

### Feature autodetect: `sg_mode=2` (memcpy_sg)

`sg_mode=2` calls `dmaengine_prep_dma_memcpy_sg()`, which is part of
Vinod Koul's batched-memcpy series and is not yet upstream as of this
writing.  The Makefile probes
`$(KDIR)/include/linux/dmaengine.h` for the `DMA_MEMCPY_SG`
capability enum and only enables the mode 2 code path
(`-DDMA_BW_HAVE_MEMCPY_SG`) when present.

* Building against a kernel **with** the series: `sg_mode=2` is
  fully functional.
* Building against a kernel **without** the series: the module still
  builds and `sg_mode={0,1}` work normally; writing `2 >
  /sys/kernel/dma_bw_test/sg_mode` and triggering `run` returns
  `-EOPNOTSUPP` with an explanatory dmesg line, and
  `bench-dma-bw.sh` skips that cell.  No code change to the bench
  script or the kernel module is needed when moving between kernel
  versions.

## Running

```sh
sudo ./bench-dma-bw.sh        # full sweep, writes results/dma_bw_<rel>_<ts>.log
```

To compare two kernels (typical use case for the patch reviewer):

1. Boot kernel A.  Build the module here (`make`).  Run the bench.
2. Reboot into kernel B (e.g. patched).  Build again (the `vermagic`
   must match, that's why the source ships, not a binary).  Run again.
3. Pair the logs:

```sh
python3 ./parse-dma-bw.py \
    results/dma_bw_<A>_*.log results/dma_bw_<B>_*.log
```

## sysfs interface

After loading, the module creates `/sys/kernel/dma_bw_test/` with the
following knobs (all writable before triggering a run):

| File            | r/w | Meaning |
|-----------------|-----|---------|
| `src_node`      | rw  | NUMA node for source page allocation (default 0). |
| `dst_node`      | rw  | NUMA node for destination page allocation (default 0). |
| `channels`      | rw  | Number of dmaengine memcpy channels to drive in parallel; clamped to `[1, MAX_BW_CHANNELS=16]`. |
| `xfer_size`     | rw  | Bytes per descriptor / per SG entry (default `2 MiB`).  Must be a positive multiple of 8 and fit under `MAX_PAGE_ORDER`. |
| `iterations`    | rw  | Number of timed iterations per channel (default 50). |
| `verify`        | rw  | 0 = no verify, 1 = sparse verify before/after the timed loop, 2 = full verify every iteration (default 1). |
| `inject_err`    | rw  | Test-only: XOR a single byte of chan[0]'s dst after warmup to prove the verifier flags mismatches.  Must be 0 for measurement runs. |
| `warmup`        | rw  | Untimed warmup iterations before timing (default 3).  Set 0 for a cold single-shot measurement. |
| `sg_mode`       | rw  | Submission path selector (see table at top). |
| `sg_entries`    | rw  | Pages per per-channel SG list in modes 1 and 2 (default 256).  Mode 1 is bounded by `SG_MAX_DESCS_PER_BATCH = 8192`. |
| `no_coalesce`   | rw  | When set, force `dma_set_max_seg_size` so the IOMMU cannot merge adjacent SG entries.  Use to measure per-prep cost at large N. |
| `flush_mask`    | rw  | bit0 (=1): `clflush_cache_range` src before each iter; bit1 (=2): same for dst.  Forces the engine to pull from DRAM/CXL rather than from L3. |
| `run`           | wo  | Write `1` to trigger one benchmark with the currently configured knobs.  The `run_store` handler holds `bw_mutex` so a concurrent run is serialized; the call returns when the run has emitted its results to dmesg. |

### `dmesg` output schema

Each run prints (one line per channel, then one AGGREGATE):

```
dma_bw_test: chan[N] = <name>  <bytes> B in <ms> ms = <GB/s>  [verify OK]
dma_bw_test: chan[N] = <name>  totals(us): run=R prep=P (C calls) submit=S issue=I wait=W iterations=K
dma_bw_test: AGGREGATE: <bytes> B in <ms> ms = <GB/s> (max-time wall)
```

`bench-dma-bw.sh` writes a unique marker via `/dev/kmsg` immediately
before triggering the run and reads only the dmesg output that follows
the marker, so concurrent dmesg readers and previous logs cannot
contaminate parsing.

## Driver tunables (env vars)

`bench-dma-bw.sh` reads its parameters from the environment so an A/B
comparison only differs by which kernel is booted:

| Variable        | Default                          | Meaning |
|-----------------|----------------------------------|---------|
| `MODES`         | `0 1 2`                          | sg_mode subset to sweep. |
| `CHANNELS`      | `1 4 8 16`                       | channel counts to sweep. |
| `XFER_SIZES`    | `4096 1048576 2097152`           | bytes per SG entry / per descriptor (4 KB, 1 MB, 2 MB). |
| `RUNS`          | `10`                             | reps per cell.  Mean / stdev / `!` noise-flag in the parser come from this. |
| `BYTES_PER_RUN` | `1 GiB`                          | target bytes per run, per channel.  `iterations` is auto-derived from this and the per-cell sg_entries × xfer_size. |
| `SG_ENTRIES`    | `512`                            | Pages per per-channel SG list in modes 1 and 2. |
| `WARMUP`        | `3`                              | untimed warmup iters. |
| `VERIFY`        | `1`                              | module verify level. |
| `FLUSH_MASK`    | `0`                              | as for the sysfs file. |
| `SRC_NODE` / `DST_NODE` | `0`                      | NUMA nodes for src / dst pages.  Override for cross-node measurements. |
| `PIN_CPU`       | `auto`                           | CPU id passed to `taskset -c` for the userspace driver thread.  `auto` resolves to the first CPU on `SRC_NODE`. |
| `MAX_WAIT_S`    | `240`                            | per-run dmesg timeout. |
| `KDIR`          | `/lib/modules/$(uname -r)/build` | (`make` only) source tree to build the module against. |

## Common gotchas

* **Large `sg_entries` in mode 1 can exhaust a driver's descriptor
  ring.**  Many platform DMA engines (AMD SDXI / PT_DMA, Intel IOAT) have
  fixed-size internal rings (typically 1024 entries).  Mode 1 issues
  `sg_entries` back-to-back `prep_dma_memcpy` descriptors per
  iteration, all chained behind one `dma_async_issue_pending()`.
  Overrunning the ring silently wedges teardown because the driver's
  `device_synchronize()` callback blocks forever on the un-issued
  tail.  The module enforces `SG_MAX_DESCS_PER_BATCH = 8192` and the
  driver script clamps `SG_ENTRIES` to `512` by default.

* **`sg_mode=2` requires `DMA_MEMCPY_SG` capability.**  The module
  refuses with `-EOPNOTSUPP` on channels whose provider does not
  advertise `DMA_MEMCPY_SG` *and* implement
  `device_prep_dma_memcpy_sg`.  As of writing, that is AMD PT_DMA's
  SDXI revision and Intel IDXD; check `/sys/class/dma/<chan>/device`
  / `dmaengine_info` if mode 2 keeps failing setup.

* **`flush_mask=0` measures cache-hot bandwidth.**  Coherent DMA
  engines snoop CPU caches: if the previous iteration's dst is still
  in L3, the engine pulls from L3 rather than DRAM/CXL and reports
  unrealistically high bandwidth.  For migration-style measurements,
  set `FLUSH_MASK=1` (flush src) or `FLUSH_MASK=3` (flush both).

* **`iterations` is derived per-cell from `BYTES_PER_RUN`.**  The
  driver script picks `iterations = BYTES_PER_RUN / (sg_entries × xfer_size)`
  in modes 1/2 and `BYTES_PER_RUN / xfer_size` in mode 0, clamped to
  at least 1.  Override either knob if you want a fixed iteration
  count or a smaller-than-1 GiB working set.

## Reproducing the upstream-submission numbers

```sh
sudo ../tools/bench-prep.sh 4
sudo PIN_CPU=4 ./bench-dma-bw.sh
```

on a Zen 5 system booted with the
[`tools/kernel-cmdline-quiet.txt`](../tools/kernel-cmdline-quiet.txt)
cmdline; ten reps per cell.

## License

GPL-2.0-only.  See [`../LICENSE`](../LICENSE).
