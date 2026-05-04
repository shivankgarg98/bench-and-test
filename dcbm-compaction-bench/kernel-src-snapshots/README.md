# kernel-src-snapshots

Pinned copies of out-of-tree kernel sources that the benchmarks in
this directory depend on.  They are kept here so the bench is
reproducible even after the patches that introduced them have been
reworked or merged differently upstream; the in-archive copies are
**not** the source-of-truth, only a snapshot.

The corresponding live sources, when present in your kernel tree,
take precedence: `compact_alloc/Makefile` builds against `KDIR` (your
booted kernel's build tree), and the bench drivers either look up
`/sys/kernel/dcbm/` first or fall back to a path passed via
`--dcbm-ko PATH`.

## Files

| File | Upstream / patch series location | Notes |
|---|---|---|
| `dcbm_sg.c` | `drivers/migrate_offload/dcbm/dcbm_sg.c` (patch series) | DMA Core Batch Migrator using `dmaengine_prep_dma_memcpy_sg()` to issue one async TX per folio batch (instead of the per-segment `dmaengine_prep_dma_memcpy` loop in the original `dcbm.c`).  Required to A/B "loop" vs "memcpy_sg" via `bench-compaction.sh` / `bench-cpu-freed.sh` with `--dcbm-ko`. |

## Reproducing the patched kernel

The benchmarks here measure the effect of:

* the **DCBM** (DMA Core Batch Migrator) page-migration offload
  framework: `drivers/migrate_offload/` and the `move_pages(2)` /
  compaction call-site hooks in `mm/migrate.c`;
* its memcpy_sg variant `dcbm_sg.c` archived above.

To build a kernel with these in place, apply the corresponding
patch series to a recent `mm-stable` tree (or whichever base the
series was sent against), enable the relevant `CONFIG_MIGRATE_OFFLOAD`
symbols, and rebuild.  The drivers are loadable as `dcbm.ko` /
`dcbm_sg.ko`; their sysfs interface lives at `/sys/kernel/dcbm/`.

Once you have such a kernel installed, running the in-tree version of
each driver is preferred — the snapshots in this folder are a
fall-back for users who only have `test-and-bench` on hand.

## License

GPL-2.0-only.  Same as the rest of this repository.
