#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Driver for the dma_bw_test kernel module.  Sweeps three submission
# paths (sg_mode = 0/1/2) across a configurable set of channel counts
# and per-folio xfer_size values, and writes one self-describing log
# under results/ tagged with the running kernel.
#
# Submission paths:
#   sg_mode=0  single-page    reuse one mapped folio per channel
#   sg_mode=1  memcpy-loop    DCBM-style per-segment prep_dma_memcpy
#   sg_mode=2  memcpy_sg      one prep_dma_memcpy_sg per batch
#
# For every (mode, channels, xfer_size) cell the script triggers RUNS
# benchmark runs and parses the kernel's "AGGREGATE: N GB/s" report
# from dmesg.  Results are written as one MODE record per run with
# the cell parameters inline so parse-dma-bw.py can fold them into a
# A/B/C grid.
#
# Usage:
#   sudo ./bench-dma-bw.sh
#
# Environment overrides:
#   MODES="0 1 2"                   sg_mode subset to run
#   CHANNELS="1 4 8 16"             dmaengine channels per cell
#   XFER_SIZES="4096 1048576 2097152"
#                                   bytes per SG entry (4 KB / 1 MB / 2 MB)
#   RUNS=10                         repetitions per cell
#   BYTES_PER_RUN=$((1<<30))        target bytes per run per channel
#   SG_ENTRIES=512                  pages per SG list (mode 1/2)
#   WARMUP=3                        untimed warmup iterations
#   VERIFY=1                        0/1/2 module verify level
#   FLUSH_MASK=0                    bit0=flush src, bit1=flush dst
#   SRC_NODE=0  DST_NODE=0          NUMA nodes for src / dst pages
#   PIN_CPU=auto                    "auto" -> first CPU on src node
#   MAX_WAIT_S=240                  per-run dmesg timeout
#
# Mode 1 (memcpy-loop) is bounded internally to SG_MAX_DESCS_PER_BATCH
# descriptors per submission; the script keeps SG_ENTRIES well below
# that limit so the cell choice cannot exceed it.
#

set -u
# Note: do NOT set -e.  One failing cell must not abort the whole
# sweep; we simply skip that cell and move on.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SYSFS=/sys/kernel/dma_bw_test
LOG_DIR="${SCRIPT_DIR}/results"
TS=$(date +%Y%m%d_%H%M%S)

if [[ $EUID -ne 0 ]]; then
    echo "Run as root." >&2
    exit 1
fi

mkdir -p "${LOG_DIR}"

# Try to make sure the bench module is loaded.  modprobe first, then
# fall back to a local out-of-tree build, then a sibling location used
# by some workflows.
if [[ ! -d ${SYSFS} ]]; then
    candidates=(
        "${SCRIPT_DIR}/dma_bw_test.ko"
        "${SCRIPT_DIR}/../dma-bw-build/dma_bw_test.ko"
    )
    if ! modprobe dma_bw_test 2>/dev/null; then
        loaded=0
        for ko in "${candidates[@]}"; do
            if [[ -f ${ko} ]] && insmod "${ko}" 2>/dev/null; then
                loaded=1
                break
            fi
        done
        if [[ ${loaded} -eq 0 ]]; then
            cat >&2 <<ERR
Cannot load dma_bw_test.  Build it against the booted kernel first:

    cd ${SCRIPT_DIR}
    make             # produces dma_bw_test.ko for $(uname -r)

Then re-run this script.
ERR
            exit 1
        fi
    fi
fi
[[ -d ${SYSFS} ]] || { echo "${SYSFS} still missing" >&2; exit 1; }

REL=$(uname -r)
REL_TAG=$(printf %s "${REL}" | tr -c '[:alnum:].-' _)
LOG="${LOG_DIR}/dma_bw_${REL_TAG}_${TS}.log"

MODES=${MODES:-"0 1 2"}
CHANNELS=${CHANNELS:-"1 4 8 16"}
XFER_SIZES=${XFER_SIZES:-"4096 1048576 2097152"}
RUNS=${RUNS:-10}
BYTES_PER_RUN=${BYTES_PER_RUN:-$((1 << 30))}
SG_ENTRIES=${SG_ENTRIES:-512}
WARMUP=${WARMUP:-3}
VERIFY=${VERIFY:-1}
FLUSH_MASK=${FLUSH_MASK:-0}
SRC_NODE=${SRC_NODE:-0}
DST_NODE=${DST_NODE:-0}
PIN_CPU=${PIN_CPU:-auto}
MAX_WAIT_S=${MAX_WAIT_S:-240}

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

if [[ "${PIN_CPU}" == "auto" ]]; then
    PIN_CPU_RESOLVED=$(src_cpu_for_node "${SRC_NODE}")
else
    PIN_CPU_RESOLVED=${PIN_CPU}
fi

write_sysfs() {
    local f="$1" v="$2"
    if [[ ! -w "$f" ]]; then
        echo "ERR: cannot write ${f}" >&2
        return 1
    fi
    printf '%s\n' "$v" > "$f"
}

mode_name() {
    case $1 in
        0) echo "single-page";;
        1) echo "memcpy-loop";;
        2) echo "memcpy_sg";;
        *) echo "mode$1";;
    esac
}

{
    echo "# dma_bw_test sweep log"
    echo "# timestamp: ${TS}"
    echo "# host uname -a: $(uname -a)"
    echo "# release=${REL}"
    echo "# version=$(uname -v)"
    echo "# machine=$(uname -m)"
    echo "# --- cmdline ---"
    sed 's/^/# /' /proc/cmdline
    echo "# --- config (best-effort) ---"
    for k in CONFIG_DMA_ENGINE CONFIG_AMD_PTDMA CONFIG_INTEL_IOATDMA \
             CONFIG_PREEMPT CONFIG_NUMA; do
        v=$(grep -E "^${k}=|^# ${k} is not set" "/boot/config-${REL}" 2>/dev/null \
             || echo "${k}=?")
        echo "# ${v}"
    done
    echo "# --- dmaengine channels (best-effort) ---"
    for d in /sys/class/dma/*; do
        [[ -e "${d}/device" ]] || continue
        echo "# $(basename "${d}"): $(readlink -f "${d}/device" 2>/dev/null)"
    done | head -n 16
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
    echo "# modes: ${MODES}"
    echo "# channels: ${CHANNELS}"
    echo "# xfer_sizes: ${XFER_SIZES}"
    echo "# runs: ${RUNS}"
    echo "# bytes_per_run: ${BYTES_PER_RUN}"
    echo "# sg_entries: ${SG_ENTRIES}"
    echo "# warmup: ${WARMUP}"
    echo "# verify: ${VERIFY}"
    echo "# flush_mask: ${FLUSH_MASK}"
    echo "# src_node: ${SRC_NODE}"
    echo "# dst_node: ${DST_NODE}"
    echo "# pin_cpu: ${PIN_CPU} (resolved=${PIN_CPU_RESOLVED})"
} | tee "${LOG}"

# Static sysfs knobs.
write_sysfs "${SYSFS}/src_node"    "${SRC_NODE}"     || exit 1
write_sysfs "${SYSFS}/dst_node"    "${DST_NODE}"     || exit 1
write_sysfs "${SYSFS}/sg_entries"  "${SG_ENTRIES}"   || exit 1
write_sysfs "${SYSFS}/warmup"      "${WARMUP}"       || exit 1
write_sysfs "${SYSFS}/verify"      "${VERIFY}"       || exit 1
write_sysfs "${SYSFS}/flush_mask"  "${FLUSH_MASK}"   || exit 1
write_sysfs "${SYSFS}/inject_err"  "0"               || exit 1

# Trigger one run and parse the kernel's "AGGREGATE: ... = N.NN GB/s"
# line plus the per-channel "totals(us)" line so a single TSV row
# captures both throughput and the per-phase breakdown.
#
# Uses a unique marker written to /dev/kmsg so concurrent dmesg readers
# (or older logs) do not mix with this run's output.  Prints a single
# tab-separated record on stdout: agg_GB_s\trun_us\tprep_us\tsubmit_us\tissue_us\twait_us\tprep_calls
trigger_run() {
    local tag="dma_bw_test_${BASHPID}_${SECONDS}_${RANDOM}"
    local nch
    nch=$(cat "${SYSFS}/channels" 2>/dev/null || echo 1)

    if ! printf '<6>%s\n' "${tag}" > /dev/kmsg 2>/dev/null; then
        echo "ERR: cannot write /dev/kmsg" >&2
        return 1
    fi
    if ! taskset -c "${PIN_CPU_RESOLVED}" \
            sh -c "echo 1 > ${SYSFS}/run" 2>/dev/null; then
        echo "ERR: writing ${SYSFS}/run failed" >&2
        return 1
    fi

    local deadline=$((SECONDS + MAX_WAIT_S))
    local out fatal agg totals
    while ((SECONDS <= deadline)); do
        out=$(dmesg --color=never 2>/dev/null \
               | awk -v tag="${tag}" '
                    index($0, tag) { seen=1; next }
                    seen { print }
                  ')
        if [[ -n "${out}" ]]; then
            fatal=$(echo "${out}" | grep -E 'dma_bw_test:.*(cannot run mode=|FAILED|invalid|EOPNOTSUPP|not supported on this kernel|setup failed)' | head -n1)
            if [[ -n "${fatal}" ]]; then
                echo "ERR: ${fatal}" >&2
                return 1
            fi
            agg=$(echo "${out}" | grep 'dma_bw_test: AGGREGATE:' | head -n1 \
                   | sed -n 's/.* = \([0-9.]*\) GB.*/\1/p')
            if [[ -n "${agg}" ]]; then
                # Aggregate the totals(us) lines (one per channel).
                local seen_totals
                seen_totals=$(echo "${out}" | grep -c 'dma_bw_test:.*totals(us):')
                if (( seen_totals >= nch )); then
                    totals=$(echo "${out}" | grep 'dma_bw_test:.*totals(us):' \
                              | head -n "${nch}" | awk '
                        BEGIN { run_max=0; prep=0; sub=0; iss=0; wai=0; calls=0 }
                        {
                            if (match($0, /run=[0-9]+/))
                                run = substr($0, RSTART+4, RLENGTH-4) + 0
                            if (match($0, /prep=[0-9]+/))
                                p = substr($0, RSTART+5, RLENGTH-5) + 0
                            if (match($0, /[0-9]+ calls/))
                                c = substr($0, RSTART, RLENGTH-6) + 0
                            if (match($0, /submit=[0-9]+/))
                                s = substr($0, RSTART+7, RLENGTH-7) + 0
                            if (match($0, /issue=[0-9]+/))
                                i = substr($0, RSTART+6, RLENGTH-6) + 0
                            if (match($0, /wait=[0-9]+/))
                                w = substr($0, RSTART+5, RLENGTH-5) + 0
                            if (run > run_max) run_max = run
                            prep += p; sub += s; iss += i; wai += w; calls += c
                        }
                        END { printf "%d\t%d\t%d\t%d\t%d\t%d", run_max, prep, sub, iss, wai, calls }
                    ')
                    if [[ -n "${totals}" ]]; then
                        printf '%s\t%s\n' "${agg}" "${totals}"
                        return 0
                    fi
                fi
                # Mode 0 single-page does not emit totals(us); fabricate
                # zeros so downstream parsing is uniform.
                if [[ "$(cat "${SYSFS}/sg_mode" 2>/dev/null)" == "0" ]]; then
                    printf '%s\t0\t0\t0\t0\t0\t0\n' "${agg}"
                    return 0
                fi
            fi
        fi
        sleep 0.1
    done

    echo "ERR: timeout (>${MAX_WAIT_S}s) waiting for AGGREGATE (tag=${tag})" >&2
    dmesg --color=never 2>/dev/null | grep 'dma_bw_test:' | tail -n 8 >&2
    return 1
}

errors=0
for chans in ${CHANNELS}; do
    if ! write_sysfs "${SYSFS}/channels" "${chans}"; then
        echo "skip chans=${chans}: write failed" | tee -a "${LOG}"
        errors=$((errors + 1))
        continue
    fi

    for xfer in ${XFER_SIZES}; do
        # Choose iters so each run moves ~BYTES_PER_RUN bytes per channel.
        # In SG modes the unit is sg_entries * xfer; in single-page mode
        # it's just xfer.
        if ! write_sysfs "${SYSFS}/xfer_size" "${xfer}"; then
            echo "skip xfer=${xfer}: write failed" | tee -a "${LOG}"
            continue
        fi

        for mode in ${MODES}; do
            local_iters=0
            if [[ "${mode}" == "0" ]]; then
                local_iters=$(( BYTES_PER_RUN / xfer ))
            else
                local_iters=$(( BYTES_PER_RUN / (SG_ENTRIES * xfer) ))
            fi
            (( local_iters < 1 )) && local_iters=1

            write_sysfs "${SYSFS}/iterations" "${local_iters}" || continue
            write_sysfs "${SYSFS}/sg_mode"    "${mode}"        || continue

            cell="mode=${mode}($(mode_name "${mode}")) chans=${chans} xfer=${xfer} sg_entries=${SG_ENTRIES} iters=${local_iters}"
            echo "# cell ${cell}" | tee -a "${LOG}"

            for ((rep = 1; rep <= RUNS; rep++)); do
                if ! out=$(trigger_run 2>>"${LOG}"); then
                    echo "ERR ${cell} rep=${rep}" | tee -a "${LOG}"
                    errors=$((errors + 1))
                    continue
                fi
                IFS=$'\t' read -r agg run_us prep_us sub_us iss_us wai_us calls <<<"${out}"
                printf 'MODE mode=%s mode_name=%s channels=%s xfer_size=%s sg_entries=%s iterations=%s rep=%s agg_GBps=%s run_us=%s prep_us=%s submit_us=%s issue_us=%s wait_us=%s prep_calls=%s\n' \
                    "${mode}" "$(mode_name "${mode}")" "${chans}" "${xfer}" \
                    "${SG_ENTRIES}" "${local_iters}" "${rep}" \
                    "${agg}" "${run_us}" "${prep_us}" "${sub_us}" \
                    "${iss_us}" "${wai_us}" "${calls}" \
                    | tee -a "${LOG}"
            done
        done
    done
done

if (( errors > 0 )); then
    echo "Encountered ${errors} failed cells. See ${LOG}." >&2
fi

echo
echo "=== log: ${LOG} ==="
python3 "${SCRIPT_DIR}/parse-dma-bw.py" "${LOG}"
