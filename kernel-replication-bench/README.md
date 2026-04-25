# kernel-replication-bench

Tiny syscall microbenchmarks used to evaluate **per-NUMA-node kernel
text/RO-data replication** on multi-socket systems.  When the kernel
text and read-only data are replicated to every NUMA node, syscalls
no longer pay an off-node fetch on cold-cache code paths, and the
"cold" numbers should approach the "hot" numbers; with a vanilla
kernel the cold numbers degrade significantly on a multi-node
system.  See the LWN article on per-NUMA kernel text replication
([Article 975403](https://lwn.net/Articles/975403/)) for the
upstream design discussion.

The same benchmarks are useful as a generic "did this syscall path
get faster / slower?" smoke test for any change that touches the
syscall entry/exit path.

## Files

| File | What it is |
|---|---|
| [`fork.c`](fork.c) | `SYS_fork` latency: `--single` (fork + wait) and `--bulk` (1024 forks, no wait). |
| [`mmap_bench.c`](mmap_bench.c) | `SYS_mmap` + `SYS_munmap` loop, 1024 iters: `--plain` (anon shared) and `--locked` (anon shared + `MAP_LOCKED`). |
| [`open_close.c`](open_close.c) | `SYS_open("/dev/null") + SYS_close` loop, 1024 iters. |
| [`mount_bench.c`](mount_bench.c) | One `SYS_mount("proc", /tmp/...)`, then unmount + rmdir. |
| [`kill_bench.c`](kill_bench.c) | Round-trip `SIGUSR1` + child exit + parent reap. |
| [`Makefile`](Makefile) | Builds all five binaries with `-O2 -Wall -Wextra`. |
| [`bench-syscalls.sh`](bench-syscalls.sh) | Driver: runs each test under `numactl --cpunodebind=$NODE`, REPEATS times in hot-cache and cold-cache phases, writes one log per run to `results/`. |
| [`parse-syscalls.py`](parse-syscalls.py) | Renders one log as a per-(test, cache) table; two logs as a baseline-vs-replicated speedup table. |
| [`reference-results/`](reference-results/) | Original captured outputs from a 2024 evaluation: `base-kernel1.txt` (vanilla) and `patched-kernel1.txt` (with kernel page replication patches). |

The userspace tools deliberately call `syscall(SYS_*)` rather than the
libc wrappers (e.g. `glibc`'s `fork()` does atfork-list bookkeeping
on top of the kernel call).  The reported numbers are therefore as
close to the kernel-only cost as the rest of glibc lets us get.

## Building

```sh
make           # builds fork mmap_bench open_close mount_bench kill_bench
```

No special headers needed; just a working C toolchain.

## Running

```sh
sudo ./bench-syscalls.sh                  # default: hot+cold, NODE=1, 5 reps
sudo MODE=cold NODE=1 ./bench-syscalls.sh # cold only
sudo NODE=none ./bench-syscalls.sh        # no NUMA pinning
```

Each run writes `results/syscalls_<rel>_<ts>.log`.  Pair two logs to
get an A/B:

```sh
python3 ./parse-syscalls.py \
    results/syscalls_<vanilla>_*.log \
    results/syscalls_<replicated>_*.log
```

## Output format

Each binary prints a single, parser-friendly stdout line.  The bench
driver prefixes every line with the cache state and rep number, so
the on-disk log entries look like:

```
BENCH cache=hot  rep=1 fork:single us=232.0 n=1
BENCH cache=hot  rep=1 fork:bulk   us=66976.0 n=1024
BENCH cache=hot  rep=1 mmap:plain  us=3073.0 n=1024
BENCH cache=hot  rep=1 mmap:locked us=4912.0 n=1024
BENCH cache=hot  rep=1 open_close  us=1265.0 n=1024
BENCH cache=hot  rep=1 mount       us=112.0 n=1
BENCH cache=hot  rep=1 kill        us=165.0 n=1
BENCH cache=cold rep=1 ...
```

Hot/cold treatment in the driver:

* **Hot block**: `echo 3 > /proc/sys/vm/drop_caches` is issued **once**
  at the start of the block, then five reps of every test run back-
  to-back.  By rep 2 onwards everything is genuinely hot in the page
  / dcache / inode cache.
* **Cold block**: `echo 3 > /proc/sys/vm/drop_caches` is issued
  **before each test**.  This is harsh — it also evicts unrelated
  caches the test depends on — but it's what made the original
  evaluation see the off-node-fetch story clearly.

## Driver tunables (env vars)

| Variable | Default | Meaning |
|---|---|---|
| `REPEATS` | `5`         | repetitions of each test in each (hot/cold) block |
| `NODE`    | `1`         | NUMA node passed to `numactl --cpunodebind` / `--membind`.  Set `none` to disable NUMA pinning |
| `MODE`    | `both`      | `hot`, `cold`, or `both` |
| `PIN_CPU` | `auto`      | `auto` resolves to the first CPU on `NODE`; otherwise a CPU id (passed to `taskset -c`) |

## Reference numbers

`reference-results/base-kernel1.txt` and `patched-kernel1.txt` are
captured outputs from the original `tst.sh` driver (the predecessor
of `bench-syscalls.sh`) on a multi-socket system, January 2024.  The
format there is one stanza per `(hot|cold)` x rep block; the
new `bench-syscalls.sh` log format is parser-friendly and structured
identically per record but should produce numerically comparable
numbers on the same host.

## License

GPL-2.0-only.  See [`../LICENSE`](../LICENSE).
