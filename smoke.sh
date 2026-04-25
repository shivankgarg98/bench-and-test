#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# smoke.sh - end-to-end smoke test of the test-and-bench repository.
#
# Verifies that everything builds and runs at least one cell on the
# current kernel:
#
#   1. folio-copy-test: build .ko, run kernel selftest
#   2. folio-copy-test: run one short bench cell (1 order, 1 direction,
#      2 reps, 2 MB cache-hot)
#   3. page-migration-test: build user-space tools
#   4. page-migration-test: run one mTHP cell at order 9 with 16 MB
#      payload (or skip cleanly if the host has no other-than-self
#      NUMA node)
#
# This is intentionally fast (well under a minute on a quiet machine)
# and exits non-zero on the first failure so a user landing on a
# fresh machine can prove the whole pipeline works before launching
# multi-hour A/B sweeps.
#
# Usage:
#   sudo ./smoke.sh
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FOLIO_DIR="${SCRIPT_DIR}/folio-copy-test"
MIG_DIR="${SCRIPT_DIR}/page-migration-test"

if [[ $EUID -ne 0 ]]; then
    echo "Run as root: this loads a kernel module and uses /sys" >&2
    exit 1
fi

step() { printf '\n[smoke] === %s ===\n' "$*"; }
fail() { printf '\n[smoke] FAIL: %s\n' "$*" >&2; exit 1; }

# Pick a (src,dst) NUMA pair that actually exists on this machine.
# Default fallback: 0->0 (always valid, even on UMA).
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

step "1/4 build folio-copy-test kernel module"
( cd "${FOLIO_DIR}" && make ) \
    || fail "folio-copy-test build (need kernel-headers for $(uname -r))"

step "2/4 folio-copy-test selftest"
( cd "${FOLIO_DIR}" && ./selftest.sh ) \
    | tee /tmp/smoke-selftest.out
grep -q '^SELFTEST: [1-9][0-9]* pass, 0 fail$' /tmp/smoke-selftest.out \
    || fail "selftest reported a failure"

step "3/4 folio-copy-test one bench cell (order 9, ${DEFAULT_SRC}->${DEFAULT_DST}, 2 reps)"
ORDERS=9 DIRECTIONS="${DEFAULT_SRC}:${DEFAULT_DST}" REPEATS=2 \
    "${FOLIO_DIR}/bench-folio-copy.sh" >/dev/null \
    || fail "bench-folio-copy.sh exited non-zero"
LOG=$(ls -1t "${FOLIO_DIR}/results"/ab_*.log 2>/dev/null | head -n1)
[[ -n "${LOG}" ]] || fail "no folio-copy log produced"
grep -q '^RESULT ' "${LOG}" \
    || fail "folio-copy log has no RESULT lines: ${LOG}"
echo "[smoke] folio-copy log: ${LOG}"

step "4/4 page-migration-test build + one mTHP cell"
( cd "${MIG_DIR}" && make ) \
    || fail "page-migration-test build (need libnuma-dev)"

# 8 mTHP folios at order 9 = 16 MB payload, 2 reps.  Anything bigger
# can fail on machines with low free memory in the smoke window.
if ! ORDERS=9 DIRECTIONS="${DEFAULT_SRC}:${DEFAULT_DST}" \
       TOTAL_MB=16 REPEATS=2 \
       "${MIG_DIR}/bench-migrate-mthp.sh" >/dev/null
then
    fail "bench-migrate-mthp.sh exited non-zero (mTHP at order 9 may be unavailable; you can still run the rest of the suite)"
fi
LOG=$(ls -1t "${MIG_DIR}/results"/migrate_mthp_*.log 2>/dev/null | head -n1)
[[ -n "${LOG}" ]] || fail "no mTHP migrate log produced"
grep -q '^MIG ' "${LOG}" || fail "mTHP migrate log has no MIG lines: ${LOG}"
echo "[smoke] mTHP migrate log: ${LOG}"

echo
echo "[smoke] SUCCESS - everything built, the kernel selftest passed, and"
echo "[smoke] both benches produced at least one valid result line."
echo "[smoke] You can now run a full A/B sweep:"
echo "[smoke]   sudo tools/bench-prep.sh <cpu>"
echo "[smoke]   sudo PIN_CPU=<cpu> folio-copy-test/bench-folio-copy.sh"
echo "[smoke]   sudo PIN_CPU=<cpu> page-migration-test/bench-migrate-mthp.sh"
echo "[smoke]   sudo PIN_CPU=<cpu> page-migration-test/bench-migrate-hugetlb.sh"
