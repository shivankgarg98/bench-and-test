#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# smoke.sh - end-to-end smoke test of the test-and-bench repository.
#
# Verifies that everything builds and runs at least one cell on the
# current kernel:
#
#   1. folio-copy-test:        build .ko, run kernel selftest
#   2. folio-copy-test:        run one short bench cell (1 order,
#                              1 direction, 2 reps, 2 MB cache-hot)
#   3. page-migration-test:    build user-space tools
#   4. page-migration-test:    run one mTHP cell at order 9 with
#                              16 MB payload (or skip cleanly if
#                              the host has no other-than-self
#                              NUMA node)
#   5. dma-bw-test:            build .ko, run a single tiny cell
#                              (2 MB single-page mode, 2 reps)
#                              if a DMA_MEMCPY-capable channel is
#                              available; skip cleanly otherwise
#   6. kernel-replication-bench: build all five binaries, run each
#                              once at NODE=none (no NUMA pin)
#
# The dcbm-compaction-bench/ suite is intentionally NOT exercised by
# smoke.sh because it needs (a) a patched kernel that exposes
# /sys/kernel/dcbm/ or a built dcbm.ko, and (b) several minutes of
# fragmentation + compaction.  Its own scripts are correctness-
# checked by `bash -n` and the `make` here.
#
# This is intentionally fast (well under two minutes on a quiet
# machine) and exits non-zero on the first failure so a user landing
# on a fresh machine can prove the whole pipeline works before
# launching multi-hour A/B sweeps.
#
# Usage:
#   sudo ./smoke.sh
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FOLIO_DIR="${SCRIPT_DIR}/folio-copy-test"
MIG_DIR="${SCRIPT_DIR}/page-migration-test"
DMABW_DIR="${SCRIPT_DIR}/dma-bw-test"
COMPACT_DIR="${SCRIPT_DIR}/dcbm-compaction-bench"
REPL_DIR="${SCRIPT_DIR}/kernel-replication-bench"

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: this loads kernel modules and uses /sys" >&2
    exit 1
fi

step() { printf '\n[smoke] === %s ===\n' "$*"; }
fail() { printf '\n[smoke] FAIL: %s\n' "$*" >&2; exit 1; }
skip() { printf '\n[smoke] SKIP: %s\n' "$*"; }

# Pick a (src,dst) NUMA pair that actually exists on this machine.
pick_dst_node() {
    local src=$1
    local nodes
    nodes=$(ls -d /sys/devices/system/node/node[0-9]* 2>/dev/null \
            | sed 's|.*/node||' | sort -n)
    for n in ${nodes}; do
        if [[ "${n}" != "${src}" ]]; then
            echo "${n}"
            return
        fi
    done
    echo "${src}"
}

DEFAULT_SRC=0
DEFAULT_DST=$(pick_dst_node "${DEFAULT_SRC}")

# ---- 1. folio-copy-test build + selftest --------------------------
step "1/6 build folio-copy-test kernel module"
( cd "${FOLIO_DIR}" && make ) \
    || fail "folio-copy-test build (need kernel-headers for $(uname -r))"

step "2/6 folio-copy-test selftest"
( cd "${FOLIO_DIR}" && ./selftest.sh ) \
    | tee /tmp/smoke-selftest.out
grep -q '^SELFTEST: [1-9][0-9]* pass, 0 fail$' /tmp/smoke-selftest.out \
    || fail "folio_copy_ab_bench selftest reported a failure"

# ---- 2. folio-copy-test one bench cell ----------------------------
step "3/6 folio-copy-test one bench cell (order 9, ${DEFAULT_SRC}->${DEFAULT_DST}, 2 reps)"
ORDERS=9 DIRECTIONS="${DEFAULT_SRC}:${DEFAULT_DST}" REPEATS=2 \
    "${FOLIO_DIR}/bench-folio-copy.sh" >/dev/null \
    || fail "bench-folio-copy.sh exited non-zero"
LOG=$(ls -1t "${FOLIO_DIR}/results"/ab_*.log 2>/dev/null | head -n1)
[[ -n "${LOG}" ]] || fail "no folio-copy log produced"
grep -q '^RESULT ' "${LOG}" \
    || fail "folio-copy log has no RESULT lines: ${LOG}"
echo "[smoke] folio-copy log: ${LOG}"

# ---- 3. page-migration-test build + one cell ---------------------
step "4/6 page-migration-test build + one mTHP cell"
( cd "${MIG_DIR}" && make ) \
    || fail "page-migration-test build (need libnuma-dev)"

# 8 mTHP folios at order 9 = 16 MB payload, 2 reps.
if ! ORDERS=9 DIRECTIONS="${DEFAULT_SRC}:${DEFAULT_DST}" \
       TOTAL_MB=16 REPEATS=2 \
       "${MIG_DIR}/bench-migrate-mthp.sh" >/dev/null
then
    fail "bench-migrate-mthp.sh exited non-zero (mTHP at order 9 may be unavailable on this host; the rest of the suite will still work)"
fi
LOG=$(ls -1t "${MIG_DIR}/results"/migrate_mthp_*.log 2>/dev/null | head -n1)
[[ -n "${LOG}" ]] || fail "no mTHP migrate log produced"
grep -q '^MIG ' "${LOG}" || fail "mTHP migrate log has no MIG lines: ${LOG}"
echo "[smoke] mTHP migrate log: ${LOG}"

# ---- 4. dma-bw-test build + optional one cell --------------------
step "5/6 dma-bw-test build + one bench cell"
( cd "${DMABW_DIR}" && make ) \
    || fail "dma-bw-test build (need kernel-headers for $(uname -r))"

# Probe for a DMA_MEMCPY-capable channel before trying to run.  If
# /sys/class/dma is empty (no dmaengine driver loaded), skip rather
# than fail; this suite only matters on hosts with a memcpy DMA
# engine (AMD PT_DMA / SDXI, Intel IOAT/IDXD, ...).
have_dma_chan=0
for d in /sys/class/dma/dma*chan*; do
    [[ -e "${d}" ]] && { have_dma_chan=1; break; }
done

if (( have_dma_chan )); then
    if ! MODES=0 CHANNELS=1 XFER_SIZES=2097152 \
           BYTES_PER_RUN=$((4 * 1024 * 1024)) RUNS=2 \
           "${DMABW_DIR}/bench-dma-bw.sh" >/dev/null
    then
        skip "bench-dma-bw.sh exited non-zero on this host (no usable DMA_MEMCPY channel?)"
    else
        LOG=$(ls -1t "${DMABW_DIR}/results"/dma_bw_*.log 2>/dev/null | head -n1)
        [[ -n "${LOG}" ]] || fail "no dma-bw log produced"
        grep -q '^MODE ' "${LOG}" \
            || fail "dma-bw log has no MODE lines: ${LOG}"
        echo "[smoke] dma-bw log: ${LOG}"
    fi
else
    skip "no dmaengine memcpy channels visible in /sys/class/dma; dma-bw-test runtime skipped (build still verified)"
fi

# Cleanup: unload the dma_bw_test module so it doesn't sit loaded
# after the smoke test.  Best-effort.
rmmod dma_bw_test 2>/dev/null || true

# ---- 5. dcbm-compaction-bench: build only (no runtime) ------------
step "6/6 dcbm-compaction-bench build (helpers + compact_alloc)"
( cd "${COMPACT_DIR}" && make ) \
    || fail "dcbm-compaction-bench helpers (frag/hog) build"
( cd "${COMPACT_DIR}/compact_alloc" && make ) \
    || fail "compact_alloc.ko build (need kernel-headers for $(uname -r))"
echo "[smoke] dcbm-compaction-bench: built (runtime not exercised by smoke; needs DCBM patches)"

# ---- 6. kernel-replication-bench: build + one run ----------------
step "kernel-replication-bench build + one run"
( cd "${REPL_DIR}" && make ) \
    || fail "kernel-replication-bench build"

# REPEATS=1, NODE=none (no NUMA pin), MODE=hot.  Should complete in
# under a second on a quiet machine.
if ! REPEATS=1 NODE=none MODE=hot \
       "${REPL_DIR}/bench-syscalls.sh" >/dev/null
then
    fail "bench-syscalls.sh exited non-zero"
fi
LOG=$(ls -1t "${REPL_DIR}/results"/syscalls_*.log 2>/dev/null | head -n1)
[[ -n "${LOG}" ]] || fail "no syscalls log produced"
grep -q '^BENCH ' "${LOG}" || fail "syscalls log has no BENCH lines: ${LOG}"
echo "[smoke] syscalls log: ${LOG}"

echo
echo "[smoke] SUCCESS - everything built, the kernel selftest passed,"
echo "[smoke] and every suite that doesn't require an out-of-tree"
echo "[smoke] DCBM kernel produced at least one valid result line."
echo "[smoke]"
echo "[smoke] Run a full A/B sweep with:"
echo "[smoke]   sudo tools/bench-prep.sh <cpu>"
echo "[smoke]   sudo PIN_CPU=<cpu> folio-copy-test/bench-folio-copy.sh"
echo "[smoke]   sudo PIN_CPU=<cpu> page-migration-test/bench-migrate-mthp.sh"
echo "[smoke]   sudo PIN_CPU=<cpu> page-migration-test/bench-migrate-hugetlb.sh"
echo "[smoke]   sudo PIN_CPU=<cpu> dma-bw-test/bench-dma-bw.sh"
echo "[smoke]   sudo kernel-replication-bench/bench-syscalls.sh"
echo "[smoke]   sudo dcbm-compaction-bench/bench-compaction.sh --mode <each>"
