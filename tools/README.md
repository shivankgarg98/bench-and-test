# tools — system-tuning helpers

Optional helpers that reduce per-iteration variance in the kernel
microbench and userspace migration benchmarks.  They are not required
to *correctness*-test; only to get the publication-quality (sub-1%
stdev) numbers.

| File | Purpose |
|---|---|
| `bench-prep.sh` | Runtime-only quiescing.  Stops `irqbalance`, freezes CPU frequency, locks the deepest cstate, steers IRQs off the bench CPU, freezes THP sysfs.  Idempotent — safe to re-run. |
| `kernel-cmdline-quiet.txt` | Recommended grub `GRUB_CMDLINE_LINUX` additions.  CPU isolation, `nohz_full`, `rcu_nocbs`, `mitigations=off`, `nosmt=force`, `preempt=none`, `amd_pstate=passive`. |
| `set_frequency.sh` | Minimal "governor=performance on every online CPU" helper.  Use when you only want the governor change and not the full bench-prep.sh quiescing. |
| `topo.sh` | x86-only: print `die_id -> CPU IDs` mapping from `/sys/kernel/debug/x86/topo/cpus/`.  Useful on multi-CCX / multi-CCD AMD systems for picking a `PIN_CPU` that's actually on the LLC you want, since `numactl -H` only knows NUMA nodes. |

## Quick start

```sh
sudo ./bench-prep.sh 4         # use CPU 4 as the bench CPU
```

The script prints a verification summary at the end (frequency,
governor, watchdog state, etc.) so you can confirm it worked.

`bench-prep.sh` is purely a runtime configuration: nothing it does
survives a reboot.  Re-run it on every boot before benchmarking.

If you also want to apply the boot-cmdline tunings, follow the
instructions in `kernel-cmdline-quiet.txt`, reboot, and then run
`bench-prep.sh` after every reboot.

## Tunables

`bench-prep.sh` is a positional-argument script:

| Argument | Default | Meaning |
|---|---|---|
| `bench-cpu` | `4` | The CPU id the bench thread will be pinned to.  IRQs are steered off this CPU, frequency-pinned to performance, etc. Pass the same value as `PIN_CPU=` to the bench drivers. |
| `sibling-cpu` | _unset_ | Optional second positional argument.  When set, that CPU is offlined (its SMT sibling, in practice) so `bench-cpu` has the physical core to itself.  If you boot with `nosmt=force` (recommended) you don't need this. |

Examples:

```sh
sudo ./bench-prep.sh 4              # bench on cpu4
sudo ./bench-prep.sh 4 100          # bench on cpu4, offline sibling cpu100
```

The matching boot-cmdline `isolcpus=...,nohz_full=...,rcu_nocbs=...`
fields in `kernel-cmdline-quiet.txt` should reference the same CPU id
or all the runtime quiescing is wasted.

## Effect on benchmark variance

On a Zen 5 system the differences we measured between an unprepared
default-distro kernel and one with both the boot cmdline and
`bench-prep.sh` applied:

- **Frequency jitter:** boost-on (~3.7-4.5 GHz) -> locked at 2.6 GHz
  base.  This removes per-rep frequency variance (the dominant noise
  source) at the cost of absolute throughput numbers being lower.
- **Per-cell stdev** in the folio_copy microbench: 1-13 GB/s ->
  0.02-0.5 GB/s, i.e. 5x-30x reduction.
- **End-to-end `move_pages(2)` stdev:** 0.10-0.40 GB/s ->
  0.01-0.05 GB/s.

The relative speedups between two kernels (the actual measurement
target) are unchanged — only the noise floor moves.

## set_frequency.sh and topo.sh

```sh
sudo ./set_frequency.sh                # governor=performance on every CPU
sudo ./topo.sh                         # x86: print die_id -> CPU mapping
```

`set_frequency.sh` is the smallest possible "make this CPU benchmark-
ready" helper: for every online CPU it writes `performance` to
`scaling_governor` and prints how many it changed.  No IRQ steering,
no cstate floor, no THP fiddling — pair with `bench-prep.sh` if you
want the full treatment, or use this alone for a quiet correctness
run where you don't need sub-1% stdev.

`topo.sh` is for AMD multi-CCX / multi-CCD systems.  `numactl -H`
shows you the NUMA layout; this script shows the *die* layout inside
each NUMA node, which is what determines L3 cache locality.  Pick
PIN_CPU on the same die as the source folio's allocator thread for
the most cache-friendly micro-bench numbers.

## Not running these

The bench scripts work without `bench-prep.sh`; you'll just see
larger error bars.  For an A/B comparison between two kernels the
relative numbers are still informative as long as both runs use the
same setup.
