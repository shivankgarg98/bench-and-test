# mm folio-copy + page-migration test artefacts

Reproducible test suite used to evaluate the `folio_copy()` /
`folio_mc_copy()` batching optimisation
(`mm: batch folio_copy() and folio_mc_copy() via copy_highpages()`).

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
both logs to the matching parser:

```sh
python3 folio-copy-test/parse-folio-copy.py \
        results/ab_baseline_*.log \
        results/ab_optimised_*.log
```

## Requirements

- Linux kernel built with `CONFIG_DEBUG_FS`, `CONFIG_TRANSPARENT_HUGEPAGE`,
  `CONFIG_HUGETLBFS`, `CONFIG_NUMA`, kernel headers installed under
  `/lib/modules/$(uname -r)/build` (or pass `KDIR=...` to make).
- Userspace: `gcc`, `make`, `python3`, `libnuma-dev` (for the migration tools).
- Root privileges (loads a kernel module, reserves hugepages, etc.).

## License

GPL-2.0-only.  See [`LICENSE`](LICENSE).
