#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Driver for end-to-end move_pages(2) on 2 MB hugetlb folios.
#
# Reserves 2MB hugepages on each node used, then invokes
# test-move-measure-hugetlb for each (src, dst) direction REPEATS
# times.  Every iteration drops the page cache so each migration
# starts from a known cold state.  Each log self-identifies the
# kernel via uname -r so A/B logs are trivially paired up by
# parse-migrate-hugetlb.py.
#
# Usage:
#   sudo ./bench-migrate-hugetlb.sh
#
# Environment overrides:
#   NUM_PAGES=512                 number of 2 MB hugetlb pages per run
#                                 (512 * 2 MB = 1 GiB of payload)
#   REPEATS=10                    reps per direction
#   DIRECTIONS="0:1 1:0 0:2 2:0"  src:dst NUMA pairs to test
#   RESERVE_PER_NODE=2048         hugepages reserved per node used
#   PIN_CPU=auto                  "auto" -> first CPU on the source
#                                 node; or a specific CPU id
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TOOL="${TOOL:-${SCRIPT_DIR}/test-move-measure-hugetlb}"
LOG_DIR="${SCRIPT_DIR}/results"
TS=$(date +%Y%m%d_%H%M%S)

if [[ $EUID -ne 0 ]]; then
    echo "Run as root." >&2
    exit 1
fi
if [[ ! -x ${TOOL} ]]; then
    cat >&2 <<EOF
Tool ${TOOL} not found or not executable.  Build it first:

    cd ${SCRIPT_DIR}
    make
EOF
    exit 1
fi

mkdir -p "${LOG_DIR}"

REL=$(uname -r)
REL_TAG=$(printf %s "${REL}" | tr -c '[:alnum:].-' _)
LOG="${LOG_DIR}/migrate_${REL_TAG}_${TS}.log"

NUM_PAGES=${NUM_PAGES:-512}
REPEATS=${REPEATS:-10}
DIRECTIONS=${DIRECTIONS:-"0:1 1:0 0:2 2:0"}
RESERVE_PER_NODE=${RESERVE_PER_NODE:-$((NUM_PAGES * 4))}
PIN_CPU=${PIN_CPU:-auto}

reserve_hugepages() {
    local node=$1 want=$2
    local path=/sys/devices/system/node/node${node}/hugepages/hugepages-2048kB/nr_hugepages

    if [[ ! -e ${path} ]]; then
        echo "WARN: ${path} missing; hugepages unsupported on node ${node}" >&2
        return 1
    fi
    local cur
    cur=$(cat "${path}")
    if (( cur < want )); then
        echo "  reserving ${want} 2MB hugepages on node ${node} (had ${cur})" >&2
        echo "${want}" > "${path}"
        local new
        new=$(cat "${path}")
        if (( new < want )); then
            echo "WARN: only got ${new}/${want} on node ${node}" >&2
        fi
    fi
}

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

nodes_used=$(for d in ${DIRECTIONS}; do
                 echo "${d%:*}"; echo "${d#*:}"
             done | sort -u)

{
    echo "# move_pages end-to-end A/B log"
    echo "# timestamp: ${TS}"
    echo "# host uname -a: $(uname -a)"
    echo "# --- kernel release ---"
    echo "# release=${REL}"
    echo "# version=$(uname -v)"
    echo "# machine=$(uname -m)"
    echo "# --- cmdline ---"
    sed 's/^/# /' /proc/cmdline
    echo "# --- config flags (best-effort) ---"
    for k in CONFIG_PREEMPT_DYNAMIC CONFIG_PREEMPT \
             CONFIG_INIT_ON_ALLOC_DEFAULT_ON \
             CONFIG_HAVE_GIGANTIC_FOLIOS CONFIG_SPARSEMEM_VMEMMAP \
             CONFIG_TRANSPARENT_HUGEPAGE CONFIG_NUMA_BALANCING; do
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
    echo "# --- parameters ---"
    echo "# num_pages: ${NUM_PAGES} (2MB hugetlb; total $((NUM_PAGES * 2)) MB)"
    echo "# repeats: ${REPEATS}"
    echo "# directions: ${DIRECTIONS}"
    echo "# reserve_per_node: ${RESERVE_PER_NODE}"
    echo "# pin_cpu: ${PIN_CPU}"
    echo "# tool: ${TOOL}"
} | tee "${LOG}"

echo "# reserving ${RESERVE_PER_NODE} hugepages per node on: $(echo ${nodes_used} | tr '\n' ' ')" \
    | tee -a "${LOG}"
for n in ${nodes_used}; do
    reserve_hugepages "${n}" "${RESERVE_PER_NODE}" || true
done

run_one() {
    local src=$1 dst=$2 rep=$3
    local pin_cpu

    if [[ "${PIN_CPU}" == "auto" ]]; then
        pin_cpu=$(src_cpu_for_node "${src}")
    else
        pin_cpu=${PIN_CPU}
    fi

    # Drop page cache + reclaimable slabs so each run starts cold.
    echo 3 > /proc/sys/vm/drop_caches

    local out time_s tput
    if ! out=$(taskset -c "${pin_cpu}" "${TOOL}" \
                       "${NUM_PAGES}" "${src}" "${dst}" 2>&1); then
        echo "ERR src=${src} dst=${dst} rep=${rep} raw=${out}" | tee -a "${LOG}"
        return 1
    fi
    time_s=$(echo "${out}" | awk '/time_spent:/ {for (i=1;i<=NF;i++) if ($i=="time_spent:") print $(i+1)}')
    tput=$(echo "${out}"   | awk '/time_spent:/ {for (i=1;i<=NF;i++) if ($i=="throughput") print $(i+1)}')

    if [[ -z ${time_s} || -z ${tput} ]]; then
        echo "ERR src=${src} dst=${dst} rep=${rep} raw=${out}" | tee -a "${LOG}"
        return 1
    fi

    echo "MIG src=${src} dst=${dst} rep=${rep}" \
         "num_pages=${NUM_PAGES} time_s=${time_s} tput_GBps=${tput}" \
         | tee -a "${LOG}"
}

errors=0
for dir_pair in ${DIRECTIONS}; do
    src=${dir_pair%:*}
    dst=${dir_pair#*:}
    for rep in $(seq 1 "${REPEATS}"); do
        if ! run_one "${src}" "${dst}" "${rep}"; then
            errors=$((errors + 1))
        fi
    done
done

if (( errors > 0 )); then
    echo "Encountered ${errors} failed migrate cells. See ${LOG}." >&2
    exit 1
fi

echo
echo "=== log: ${LOG} ==="
python3 "${SCRIPT_DIR}/parse-migrate-hugetlb.py" "${LOG}"
