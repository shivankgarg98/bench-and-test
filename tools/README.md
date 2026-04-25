# tools — system-tuning helpers

Optional helpers that reduce per-iteration variance in the kernel
microbench and userspace migration benchmarks.  They are not required
to *correctness*-test; only to get the publication-quality (sub-1%
stdev) numbers.

| File | Purpose |
|---|---|
| `bench-prep.sh` | Runtime-only quiescing.  Stops `irqbalance`, freezes CPU frequency, locks the deepest cstate, steers IRQs off the bench CPU, freezes THP sysfs.  Idempotent — safe to re-run. |
| `kernel-cmdline-quiet.txt` | Recommended grub `GRUB_CMDLINE_LINUX` additions.  CPU isolation, `nohz_full`, `rcu_nocbs`, `mitigations=off`, `nosmt=force`, `preempt=none`, `amd_pstate=passive`. |

## Quick start

```sh
sudo ./bench-prep.sh 4         # use CPU 4 as the bench CPU
```

The script prints a verification summary at the end (frequency,
governor, watchdog state, etc.) so you can confirm it worked.

If you also want to apply the boot-cmdline tunings, follow the
instructions in `kernel-cmdline-quiet.txt`, reboot, and then run
`bench-prep.sh` after every reboot.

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

## Not running these

The bench scripts work without `bench-prep.sh`; you'll just see
larger error bars.  For an A/B comparison between two kernels the
relative numbers are still informative as long as both runs use the
same setup.
