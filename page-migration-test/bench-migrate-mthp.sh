#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Driver for end-to-end move_pages(2) on anon mTHP folios across
# orders 2..9 (16 KB .. 2 MB).  This is the production tiering path
# for workloads using transparent huge pages (databases, JVM,
# Redis, ...) on kernels with CONFIG_TRANSPARENT_HUGEPAGE_MTHP=y.
#
# Per order:
#   1. set-mthp.sh enables exactly that one mTHP size in
#      /sys/kernel/mm/transparent_hugepage/hugepages-<size>kB/enabled
#      (other sizes are forced to "never");
#   2. test-page-move-mthp allocates / faults / migrates
#      page_count = TOTAL_MB / pagesize folios of that order;
#   3. each repetition first drops the page cache so it starts cold.
#
# A trap restores the original mTHP sysfs state on exit so a partial
# run does not leave the system in a non-default config.
#
# Usage:
#   sudo ./bench-migrate-mthp.sh
#
# Environment overrides:
#   ORDERS="2 3 4 5 6 7 8 9"      mTHP orders to sweep
#   DIRECTIONS="0:1 1:0 0:2 2:0"  src:dst NUMA pairs
#   TOTAL_MB=1024                 total bytes to migrate per cell
#                                 (page_count = TOTAL_MB / pagesize)
#   REPEATS=10                    reps per cell
#   PIN_CPU=auto                  "auto" -> first CPU on src node;
#                                 or a specific CPU id
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOOL="${TOOL:-${SCRIPT_DIR}/test-page-move-mthp}"
SET_MTHP="${SET_MTHP:-${SCRIPT_DIR}/set-mthp.sh}"
LOG_DIR="${SCRIPT_DIR}/results"
TS=$(date +%Y%m%d_%H%M%S)

if [[ $EUID -ne 0 ]]; then
    echo "Run as root." >&2
    exit 1
fi
[[ -x ${TOOL}     ]] || { echo "missing tool ${TOOL}; run 'make' here" >&2; exit 1; }
[[ -x ${SET_MTHP} ]] || { echo "missing set-mthp.sh ${SET_MTHP}" >&2; exit 1; }

mkdir -p "${LOG_DIR}"

REL=$(uname -r)
REL_TAG=$(printf %s "${REL}" | tr -c '[:alnum:].-' _)
LOG="${LOG_DIR}/migrate_mthp_${REL_TAG}_${TS}.log"

ORDERS=${ORDERS:-"2 3 4 5 6 7 8 9"}
DIRECTIONS=${DIRECTIONS:-"0:1 1:0 0:2 2:0"}
TOTAL_MB=${TOTAL_MB:-1024}
REPEATS=${REPEATS:-10}
PIN_CPU=${PIN_CPU:-auto}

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

{
    echo "# move_pages mTHP A/B log"
    echo "# timestamp: ${TS}"
    echo "# host uname -a: $(uname -a)"
    echo "# release=${REL}"
    echo "# version=$(uname -v)"
    echo "# machine=$(uname -m)"
    echo "# --- cmdline ---"
    sed 's/^/# /' /proc/cmdline
    echo "# --- config ---"
    for k in CONFIG_PREEMPT_DYNAMIC CONFIG_PREEMPT \
             CONFIG_TRANSPARENT_HUGEPAGE \
             CONFIG_HAVE_GIGANTIC_FOLIOS CONFIG_SPARSEMEM_VMEMMAP; do
        v=$(grep -E "^${k}=|^# ${k} is not set" "/boot/config-${REL}" 2>/dev/null \
             || echo "${k}=?")
        echo "# ${v}"
    done
    echo "# --- topology (best-effort) ---"
    if command -v numactl >/dev/null 2>&1; then
        numactl -H 2>/dev/null | sed 's/^/# /'
    else
        echo "# numactl not available; recording per-node cpulist instead"
        for nd in /sys/devices/system/node/node[0-9]*; do
            n=${nd##*/node}
            echo "# node${n} cpus: $(cat "${nd}/cpulist" 2>/dev/null || echo '?')"
        done
    fi
    echo "# --- mTHP per-order enabled state (pre-run) ---"
    for d in /sys/kernel/mm/transparent_hugepage/hugepages-*kB; do
        if [[ -r "${d}/enabled" ]]; then
            echo "# $(basename "${d}"): $(cat "${d}/enabled")"
        fi
    done
    echo "# --- parameters ---"
    echo "# orders: ${ORDERS}"
    echo "# directions: ${DIRECTIONS}"
    echo "# total_mb: ${TOTAL_MB}"
    echo "# repeats: ${REPEATS}"
    echo "# pin_cpu: ${PIN_CPU}"
} | tee "${LOG}"

# Save current mTHP state so we can restore it on exit.
declare -A ORIG_ENABLED
for d in /sys/kernel/mm/transparent_hugepage/hugepages-*kB; do
    if [[ -r ${d}/enabled ]]; then
        ORIG_ENABLED[${d}]=$(cat "${d}/enabled" | grep -oE '\[[^]]+\]' | tr -d '[]')
    fi
done
ORIG_TOP=$(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null \
           | grep -oE '\[[^]]+\]' | tr -d '[]')

restore_mthp() {
    echo "# restoring mTHP state (top: ${ORIG_TOP})" | tee -a "${LOG}" >&2 || true
    [[ -n "${ORIG_TOP}" ]] && \
        echo "${ORIG_TOP}" > /sys/kernel/mm/transparent_hugepage/enabled || true
    for k in "${!ORIG_ENABLED[@]}"; do
        echo "${ORIG_ENABLED[$k]}" > "${k}/enabled" 2>/dev/null || true
    done
}
trap restore_mthp EXIT

run_one() {
    local order=$1 src=$2 dst=$3 rep=$4 page_count=$5
    local pin_cpu

    if [[ "${PIN_CPU}" == "auto" ]]; then
        pin_cpu=$(src_cpu_for_node "${src}")
    else
        pin_cpu=${PIN_CPU}
    fi

    echo 3 > /proc/sys/vm/drop_caches

    local out time_s tput pagesize
    if ! out=$(taskset -c "${pin_cpu}" "${TOOL}" "${page_count}" "${order}" \
                       "${src}" "${dst}" 2>&1); then
        echo "ERR order=${order} src=${src} dst=${dst} rep=${rep} raw=${out//$'\n'/ | }" \
            | tee -a "${LOG}"
        return 1
    fi
    time_s=$(echo "${out}"   | awk '/time_spent:/ {for (i=1;i<=NF;i++) if ($i=="time_spent:") print $(i+1)}')
    pagesize=$(echo "${out}" | awk '/time_spent:/ {for (i=1;i<=NF;i++) if ($i=="pagesize:")   print $(i+1)}' | tr -d ,)
    tput=$(echo "${out}"     | awk '/time_spent:/ {for (i=1;i<=NF;i++) if ($i=="throughput:") print $(i+1)}')

    if [[ -z "${time_s}" || -z "${pagesize}" || -z "${tput}" ]]; then
        echo "ERR order=${order} src=${src} dst=${dst} rep=${rep} raw=${out//$'\n'/ | }" \
            | tee -a "${LOG}"
        return 1
    fi

    echo "MIG order=${order} pagesize=${pagesize} src=${src} dst=${dst}" \
         "rep=${rep} page_count=${page_count} time_s=${time_s} tput_GBps=${tput}" \
         | tee -a "${LOG}"
}

errors=0
for order in ${ORDERS}; do
    "${SET_MTHP}" "${order}" 2>&1 | sed 's/^/# set-mthp: /' | tee -a "${LOG}" || true
    echo madvise > /sys/kernel/mm/transparent_hugepage/enabled

    pagesize_kb=$((4 << order))
    page_count=$(( (TOTAL_MB * 1024 + pagesize_kb / 2) / pagesize_kb ))
    (( page_count < 1 )) && page_count=1

    echo "# order=${order} pagesize=${pagesize_kb}K page_count=${page_count}" \
        | tee -a "${LOG}"

    for dir_pair in ${DIRECTIONS}; do
        src=${dir_pair%:*}
        dst=${dir_pair#*:}
        for rep in $(seq 1 "${REPEATS}"); do
            if ! run_one "${order}" "${src}" "${dst}" "${rep}" "${page_count}"; then
                errors=$((errors + 1))
            fi
        done
    done
done

if (( errors > 0 )); then
    echo "Encountered ${errors} failed mTHP migrate cells. See ${LOG}." >&2
    exit 1
fi

echo
echo "=== log: ${LOG} ==="
python3 "${SCRIPT_DIR}/parse-migrate-mthp.py" "${LOG}"
