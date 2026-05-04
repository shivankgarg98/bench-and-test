# pagetable-tools

Inspection helpers for `/proc/<pid>/pagemap`, `/proc/kpageflags` and
the kernel's `ptdump_walk_pgd_level_*` output.  Useful when
investigating mTHP / hugetlb fallback, NUMA placement of individual
folios, or comparing two kernels' page-table layouts for the same
workload.

These tools were collected from earlier mm investigations and ship
here so the workflow is reproducible after the original notes are
gone.  Three are buildable C programs; two are larger C++ utilities
kept as source-only references because they need external headers
(see "Source-only references" below).

## Files

| File | What it is |
|---|---|
| [`dump-page-table.c`](dump-page-table.c) | Walks `/proc/<pid>/maps`, reads each VMA's pagemap entry plus the corresponding `/proc/kpageflags` bits, and writes a binary `ptdump-<pid>.bin` (one record per page: vaddr, paddr, pflags).  With `-v`, also prints a CSV-style decoded table on stdout.  Recipe adapted from a well-known StackOverflow answer ([45500208](https://stackoverflow.com/a/45500208)). |
| [`dump-pagetable-pte.c`](dump-pagetable-pte.c) | Smaller single-VA pagemap dumper: given a pid (or `self`) and a hex virtual address, prints the raw 8-byte pagemap entry, its bits, and the resolved PFN / present / swapped flags. |
| [`fragmentor.c`](fragmentor.c) | Allocates N x 2 MB chunks, faults every 4 KB page in each, then `munmap()`s all but two pages per chunk.  Useful for producing a controlled "1 chunk = 2 unfreed pages" fragmentation pattern that defeats THP coalescing without using the more invasive [`dcbm-compaction-bench/frag.c`](../dcbm-compaction-bench/frag.c).  Holds the result until killed. |
| [`address-range-sum.sh`](address-range-sum.sh) | Generic post-processor: reads any text on stdin, finds every `0xHEX-0xHEX` range, prints each range's size, and totals them in bytes / KB / MB / GB.  Handy for summing `/proc/<pid>/maps` chunks, `dmesg` ranges, ptdump output, or anything else that emits address ranges. |
| [`parse-page-table.cpp`](parse-page-table.cpp) | C++ helper: loads a `dump-page-table.c`-produced `.bin` file into a `virt -> {paddr, pflags}` hash map, and exposes `getPhyaddrForVirtaddr()` with explicit handling of THP/HUGE pages (lookups for unmapped 4 KB pages within a 2 MB folio fall through to the folio's head). |
| [`ptdump_to_page_tables.cpp`](ptdump_to_page_tables.cpp) | C++ helper: parses the human-readable kernel `ptdump` text format (`Documentation/x86/x86_64/mm.txt`-style hierarchical dump) and reconstructs an in-memory page-table representation.  Larger tool (~1100 LOC) used to cross-check that a process's user-space page tables match what the kernel reports for that process. |

## Building

```sh
make           # builds dump-page-table, dump-pagetable-pte, fragmentor
```

Three C binaries are produced; no special headers required beyond
`<linux/kernel-page-flags.h>` (provided by `linux-libc-dev` on
Debian/Ubuntu, `kernel-headers` on Fedora/RHEL).

## Source-only references

`parse-page-table.cpp` and `ptdump_to_page_tables.cpp` `#include`
two helper headers (`parse-page-table.h`, `ptdump_to_page_tables.h`)
that originated in a separate, larger project and are NOT shipped
here.  The Makefile therefore does not build them; they are kept as
reference source so the algorithm and data layout are not lost.

If you want to use them, you'll need to either:

* recover the matching headers from the original project tree, or
* extract just the parsing / lookup functions you need into new
  standalone files (the public surface is small: `parsePTbindump()`,
  `getPhyaddrForVirtaddr()`, `addPhyaddrForVirtaddr()`, and the
  `phyAddr` / `processPtdump` types).

The C tools above (`dump-page-table.c` etc.) cover the most common
"give me a per-page dump for this pid" case without needing the C++
helpers.

## Usage

Generate a binary pagemap dump for an arbitrary pid:

```sh
sudo ./dump-page-table -p /tmp -v 12345 > /tmp/dump-12345.csv
# produces /tmp/ptdump-12345.bin (binary) plus a CSV on stdout when -v is given
```

The CSV columns are:

```
addr,pfn,soft-dirty,file/shared,swapped,present,library,flags
```

where `flags` is the hex value of the matching `/proc/kpageflags`
entry, followed by 27 comma-separated symbolic names (KPF_THP,
KPF_HUGE, KPF_COMPOUND_HEAD/TAIL, ...).  THP and HUGE pages are
detected and the walk advances by 2 MB to avoid printing 511
duplicate KPF_COMPOUND_TAIL entries.

Inspect a single virtual address:

```sh
sudo ./dump-pagetable-pte 12345 0x7f3fe10ad000
sudo ./dump-pagetable-pte self 0x55a000000000
```

Sum any address-range listing piped in:

```sh
grep -E '^[0-9a-f]+-[0-9a-f]+' /proc/$$/maps \
    | sed 's/^/0x/' | sed 's/-/ - 0x/' \
    | ./address-range-sum.sh

# or feed dmesg ranges, ptdump output, etc.:
sudo dmesg | grep 'reserved' | ./address-range-sum.sh
```

Generate a controlled fragmentation pattern:

```sh
./fragmentor 1024            # 1024 * 2 MB regions = 2 GB working set
                             # then frees all but pages 1 & 256 of each
                             # holds the result until SIGTERM
```

## Common gotchas

* **Reading `/proc/<pid>/pagemap` requires `CAP_SYS_ADMIN`** since
  Linux 4.0 (otherwise the PFN field is zeroed, making the dump
  useless).  Run as root.

* **`dump-page-table.c` advances by 2 MB on THP/HUGE.**  This is a
  shortcut: a hugepage that straddles two adjacent VMAs (rare but
  possible) will end up with one entry per 4 KB page in each VMA's
  range, not one entry per folio.  See the inline comment in `main`
  for the example.

* **`fragmentor.c` blocks on stdin after fault-in.**  It calls
  `scanf("pause %d\n", ...)` after the demand-paging phase so you
  can attach a debugger, snapshot the dump, etc., before the
  munmap pass starts.  Provide `pause 0` (or just press Enter, in
  which case the fixed version here proceeds immediately) to skip
  the wait.

## License

GPL-2.0-only.  See [`../LICENSE`](../LICENSE).
