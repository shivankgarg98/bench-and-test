#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Driver for the kernel-replication syscall microbenchmarks.
#
# For each of {fork --single, fork --bulk, mmap_bench --plain,
# mmap_bench --locked, open_close, mount_bench, kill_bench} runs
# REPEATS reps with the page cache hot, then drops the cache (`echo 3
# > /proc/sys/vm/drop_caches`) and runs the same battery cold.  All
# output is written to a single log under results/ tagged with the
# running kernel.
#
# This is the harness originally used to evaluate kernel page
# replication (https://lwn.net/Articles/975403/) on tiered NUMA
# systems: when the kernel text/RO-data is replicated to every NUMA
# node, the cold-cache numbers stay close to hot-cache because
# off-node fetches no longer dominate the syscall path.  With a
# vanilla kernel the cold numbers degrade significantly on a multi-
# node system.
#
# Usage:
#   sudo ./bench-syscalls.sh
#
# Environment overrides:
#   REPEATS=5             reps of each test in each (hot/cold) block
#   NODE=1                NUMA node for `numactl --cpunodebind`; pass
#                         "none" to skip NUMA pinning
#   MODE=both             both | hot | cold
#   PIN_CPU=auto          "auto" -> first CPU on $NODE; or a CPU id
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LOG_DIR="${SCRIPT_DIR}/results"
TS=$(date +%Y%m%d_%H%M%S)

if [[ $EUID -ne 0 ]]; then
    echo "Run as root (drop_caches needs CAP_SYS_ADMIN)." >&2
    exit 1
fi

REPEATS=${REPEATS:-5}
NODE=${NODE:-1}
MODE=${MODE:-both}
PIN_CPU=${PIN_CPU:-auto}

case "${MODE}" in
    hot|cold|both) ;;
    *) echo "MODE must be hot, cold, or both" >&2; exit 1;;
esac

# Verify the binaries exist; build automatically if not.
need_build=0
for bin in fork mmap_bench open_close mount_bench kill_bench; do
    [[ -x "${SCRIPT_DIR}/${bin}" ]] || need_build=1
done
if (( need_build )); then
    echo "[build] make"
    make -C "${SCRIPT_DIR}" all >/dev/null \
        || { echo "build failed; install gcc / build-essential" >&2; exit 1; }
fi

mkdir -p "${LOG_DIR}"

REL=$(uname -r)
REL_TAG=$(printf %s "${REL}" | tr -c '[:alnum:].-' _)
LOG="${LOG_DIR}/syscalls_${REL_TAG}_${TS}.log"

src_cpu_for_node() {
    local node=$1
    local cpulist
    cpulist=$(cat "/sys/devices/system/node/node${node}/cpulist" 2>/dev/null || true)
    if [[ -z "${cpulist}" ]]; then
        cpulist=$(cat /sys/devices/system/node/node0/cpulist 2>/dev/null || echo 0)
    fi
    local first=${cpulist%%[,-]*}
    echo "${first:-0}"
}

if [[ "${NODE}" == "none" ]]; then
    NUMA_PREFIX=()
else
    NUMA_PREFIX=(numactl "--cpunodebind=${NODE}" "--membind=${NODE}")
fi

if [[ "${PIN_CPU}" == "auto" && "${NODE}" != "none" ]]; then
    PIN_CPU_RESOLVED=$(src_cpu_for_node "${NODE}")
    NUMA_PREFIX=(taskset -c "${PIN_CPU_RESOLVED}" "${NUMA_PREFIX[@]}")
elif [[ "${PIN_CPU}" != "auto" ]]; then
    PIN_CPU_RESOLVED=${PIN_CPU}
    NUMA_PREFIX=(taskset -c "${PIN_CPU_RESOLVED}" "${NUMA_PREFIX[@]}")
else
    PIN_CPU_RESOLVED=""
fi

# Each test is: <bin> [<args...>].  The args are passed through verbatim.
TESTS=(
    "fork --single"
    "fork --bulk"
    "mmap_bench --plain"
    "mmap_bench --locked"
    "open_close"
    "mount_bench"
    "kill_bench"
)

{
    echo "# kernel-replication syscall bench log"
    echo "# timestamp: ${TS}"
    echo "# host uname -a: $(uname -a)"
    echo "# release=${REL}"
    echo "# version=$(uname -v)"
    echo "# machine=$(uname -m)"
    echo "# --- cmdline ---"
    sed 's/^/# /' /proc/cmdline
    echo "# --- topology (best-effort) ---"
    if command -v numactl >/dev/null 2>&1; then
        numactl -H 2>/dev/null | sed 's/^/# /'
    else
        for nd in /sys/devices/system/node/node[0-9]*; do
            n=${nd##*/node}
            echo "# node${n} cpus: $(cat "${nd}/cpulist" 2>/dev/null || echo '?')"
        done
    fi
    echo "# --- parameters ---"
    echo "# repeats: ${REPEATS}"
    echo "# node: ${NODE}"
    echo "# mode: ${MODE}"
    echo "# pin_cpu: ${PIN_CPU} (resolved=${PIN_CPU_RESOLVED:-'(unpinned)'})"
} | tee "${LOG}"

run_block() {
    local block=$1   # "hot" or "cold"
    local rep test bin args

    echo "# === ${block} cache ===" | tee -a "${LOG}"
    for rep in $(seq 1 "${REPEATS}"); do
        for test in "${TESTS[@]}"; do
            bin=${test%% *}
            args=${test#* }
            [[ "${args}" == "${bin}" ]] && args=""

            # For cold runs, drop caches before EACH test.  For hot
            # runs, drop caches only once at the start of the block.
            if [[ "${block}" == "cold" ]]; then
                sync
                echo 3 > /proc/sys/vm/drop_caches
            fi

            local out
            if ! out=$("${NUMA_PREFIX[@]}" \
                       "${SCRIPT_DIR}/${bin}" ${args} 2>&1); then
                echo "ERR ${block} rep=${rep} test=${test} raw=${out}" \
                    | tee -a "${LOG}"
                continue
            fi
            # Module's stdout is one parser-friendly line; prefix with
            # the block (hot/cold) and rep.
            printf 'BENCH cache=%s rep=%d %s\n' \
                "${block}" "${rep}" "${out}" | tee -a "${LOG}"
        done
    done
}

case "${MODE}" in
    hot|both)
        sync
        echo 3 > /proc/sys/vm/drop_caches
        run_block hot
        ;;
esac
case "${MODE}" in
    cold|both)
        run_block cold
        ;;
esac

echo
echo "=== log: ${LOG} ==="
python3 "${SCRIPT_DIR}/parse-syscalls.py" "${LOG}" 2>/dev/null || true
