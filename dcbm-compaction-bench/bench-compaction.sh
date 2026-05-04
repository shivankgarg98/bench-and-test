#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Single-shot DMA-vs-CPU compaction benchmark.
#
# Run once per mode on a freshly booted system.  Reboot between modes
# so the buddy state is identical at the start of each run; without
# the reboot, residual fragmentation from a previous run skews the
# comparison.  When all six modes are present in OUTDIR, run the
# "result" mode to print the comparison table.
#
# Modes:
#   baseline      CPU compaction on a generic (un-patched) kernel
#   cpu           CPU-only compaction on the patched kernel, idle system
#   dma           DMA-offloaded compaction (DCBM enabled), idle system
#   busy-baseline CPU compaction + CPU hog on the same core (un-patched)
#   busy-cpu      CPU-only compaction + CPU hog on the same core (patched)
#   busy-dma      DMA-offloaded compaction + CPU hog on the same core
#   result        Print the comparison table from completed result-*.txt
#
# What it does, per benchmark mode:
#   1. Fragments NUMA node N: anonymous mmap fills (RESERVE_MB
#      headroom kept), then MADV_DONTNEED frees FREE_PCT% of the
#      sub-pages of every 2 MB region (no contiguous order-9
#      block survives).
#   2. Optionally starts ./hog on the pinned CPU (busy-* modes).
#   3. Snapshots vmstat counters and /proc/stat for the pinned CPU.
#   4. Loads compact_alloc.ko with target_hp=$TARGET_HP, which
#      allocates that many order-9 pages on node N.  Each allocation
#      enters the slow path, triggering direct compaction with real
#      page migration.
#   5. Records wall time, pages migrated, DCBM folios_migrated, and
#      CPU breakdown for the pinned CPU.
#
# Output: a key=value result-${MODE}.txt under OUTDIR.  Identical
# format to the dcbm-compaction-bench/reference-results/free*/ samples.
#
# Usage:
#   sudo ./bench-compaction.sh --mode <mode> [OPTIONS]
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
COMPACT_ALLOC_DIR="${SCRIPT_DIR}/compact_alloc"

MODE=""
NUMA_NODE=1
FREE_PCT=50
RESERVE_MB=1024
TARGET_HP=16384
OUTDIR="/tmp/dcbm-compaction-bench"
DCBM_KO=""

usage() {
    cat <<-EOF
	Usage: $0 --mode MODE [OPTIONS]

	Modes:
	  baseline      CPU compaction on un-patched kernel
	  cpu           CPU-only compaction, patched kernel, idle system
	  dma           DMA-offloaded compaction, idle system
	  busy-baseline baseline + CPU hog on same core
	  busy-cpu      cpu + CPU hog on same core
	  busy-dma      dma + CPU hog on same core
	  result        Print comparison from previously-completed runs

	Options:
	  --node N         NUMA node to fragment        (default: ${NUMA_NODE})
	  --free-pct N     Free % per 2 MB region       (default: ${FREE_PCT})
	  --reserve-mb N   Headroom on node             (default: ${RESERVE_MB} MB)
	  --target-hp N    Hugepages to allocate        (default: ${TARGET_HP})
	  --outdir DIR     Result directory             (default: ${OUTDIR})
	  --dcbm-ko PATH   Path to dcbm.ko (dma / busy-dma modes only)
	  -h, --help

	The dma / busy-dma modes need either a running kernel that
	already exposes /sys/kernel/dcbm/, or --dcbm-ko PATH so the
	driver script can insmod it.

	Drive the benchmark via tools/bench-prep.sh first for low-noise
	numbers; see ../tools/README.md.
	EOF
    exit 0
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --mode)        MODE="$2";       shift 2;;
        --node)        NUMA_NODE="$2";  shift 2;;
        --free-pct)    FREE_PCT="$2";   shift 2;;
        --reserve-mb)  RESERVE_MB="$2"; shift 2;;
        --target-hp)   TARGET_HP="$2";  shift 2;;
        --outdir)      OUTDIR="$2";     shift 2;;
        --dcbm-ko)     DCBM_KO="$2";    shift 2;;
        -h|--help)     usage;;
        *)             echo "Unknown: $1" >&2; usage;;
    esac
done

[[ -z "${MODE}" ]] && { echo "ERROR: --mode required" >&2; usage; }
case "${MODE}" in
    baseline|cpu|dma|busy-cpu|busy-dma|busy-baseline|result) ;;
    *) echo "ERROR: invalid mode '${MODE}'" >&2; usage;;
esac

mkdir -p "${OUTDIR}"

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*"; }
die() { printf '[FATAL] %s\n' "$*" >&2; exit 1; }

fmt_pct() { printf '%d.%02d%%' "$(($1 / 100))" "$(($1 % 100))"; }

# --- result mode: print comparison table from completed runs --------
if [[ "${MODE}" == "result" ]]; then
    print_detail() {
        local f="${OUTDIR}/result-${1}.txt" label="$2"
        if [[ ! -f "${f}" ]]; then
            printf '  %-14s (not yet run)\n' "${label}"
            return
        fi
        # shellcheck disable=SC1090
        source "${f}"
        local dma_str="-"; [[ "${dma_copied:-0}" != "0" ]] && dma_str="${dma_copied}"
        local hog_str="-"; [[ "${hog_iters:-0}"  != "0" ]] && hog_str="${hog_iters}"
        local us_per_pg="${us_per_page:-0}"
        printf '  %-14s %8s %6s %10s %10s %10s %16s %8s %8s %8s\n' \
            "${label}" "${wall_ms}" "${hp_got}" "${migrated}" "${dma_str}" \
            "${us_per_pg}" "${hog_str}" \
            "$(fmt_pct "${cpu_user_bp}")" \
            "$(fmt_pct "${cpu_sys_bp}")" \
            "$(fmt_pct "${cpu_idle_bp}")"
    }

    echo
    echo "=== Compaction benchmark — comparison (${OUTDIR}) ==="
    echo
    printf '  %-14s %8s %6s %10s %10s %10s %16s %8s %8s %8s\n' \
        "mode" "wall_ms" "hp_got" "migrated" "dma_copy" "us/page" \
        "hog_iters" "user%" "sys%" "idle%"
    printf '  %-14s %8s %6s %10s %10s %10s %16s %8s %8s %8s\n' \
        "--------------" "--------" "------" "----------" "----------" \
        "----------" "----------------" "--------" "--------" "--------"
    for m in baseline cpu dma busy-baseline busy-cpu busy-dma; do
        print_detail "${m}" "${m}"
    done
    echo
    echo "Result files: ${OUTDIR}/result-*.txt"
    exit 0
fi

# --- benchmark modes -------------------------------------------------
[[ ${EUID} -eq 0 ]] || die "Run as root."
command -v numactl >/dev/null || die "numactl required"

[[ -x "${SCRIPT_DIR}/frag" ]] || die "Run 'make' in ${SCRIPT_DIR} first (frag/hog)"
[[ -x "${SCRIPT_DIR}/hog"  ]] || die "Run 'make' in ${SCRIPT_DIR} first (frag/hog)"

# Build compact_alloc.ko if it isn't already there.
if [[ ! -f "${COMPACT_ALLOC_DIR}/compact_alloc.ko" ]]; then
    log "Building compact_alloc.ko..."
    make -C "${COMPACT_ALLOC_DIR}" >/dev/null \
        || die "compact_alloc build failed (need linux-headers-$(uname -r))"
fi

PIN_CPU=$(cat /sys/devices/system/node/node${NUMA_NODE}/cpulist \
          | tr ',' '\n' | head -1 | sed 's/-.*//')

USE_DMA=0; USE_HOG=0
case "${MODE}" in dma|busy-dma) USE_DMA=1;; esac
case "${MODE}" in busy-*)       USE_HOG=1;; esac

DCBM_SYSFS="/sys/kernel/dcbm"

# --- cleanup --------------------------------------------------------
FRAG_PID=""; HOG_PID=""
cleanup() {
    rmmod compact_alloc 2>/dev/null || true
    [[ -n "${FRAG_PID}" ]] && kill "${FRAG_PID}" 2>/dev/null || true
    [[ -n "${HOG_PID}"  ]] && kill "${HOG_PID}"  2>/dev/null || true
    [[ -d "${DCBM_SYSFS}" ]] && \
        echo 0 > "${DCBM_SYSFS}/offloading" 2>/dev/null || true
}
trap cleanup EXIT

# --- environment quiescing -----------------------------------------
swapoff -a 2>/dev/null || true
sysctl -qw vm.overcommit_memory=0 vm.panic_on_oom=0
sysctl -qw vm.compaction_proactiveness=0
sysctl -qw kernel.numa_balancing=0
echo madvise > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || true
echo 0 > /sys/kernel/mm/transparent_hugepage/khugepaged/pages_to_scan 2>/dev/null || true

# --- DCBM module load (dma / busy-dma modes) -----------------------
if (( USE_DMA )); then
    if [[ ! -d "${DCBM_SYSFS}" ]]; then
        if [[ -z "${DCBM_KO}" ]]; then
            cat >&2 <<EOF
${DCBM_SYSFS} not present and --dcbm-ko was not specified.

You need a kernel with the DMA Core Batch Migrator (DCBM) compiled in
or available as a module to run dma / busy-dma modes.  Either:

  - boot a kernel that loads dcbm.ko at init, or
  - rebuild dcbm.ko out-of-tree and pass --dcbm-ko /path/to/dcbm.ko

DCBM lives at drivers/migrate_offload/dcbm/ in the patched kernel.
EOF
            exit 1
        fi
        log "insmod ${DCBM_KO}"
        insmod "${DCBM_KO}" || die "insmod ${DCBM_KO} failed"
        sleep 1
    fi
    [[ -d "${DCBM_SYSFS}" ]] || die "DCBM module loaded but ${DCBM_SYSFS} missing"
    echo 0 > "${DCBM_SYSFS}/folios_migrated"
    echo 0 > "${DCBM_SYSFS}/folios_failures"
    echo 1 > "${DCBM_SYSFS}/offloading"
fi

# --- helpers --------------------------------------------------------
get_free_mb() {
    awk '/MemFree/{printf "%d", $4/1024}' \
        "/sys/devices/system/node/node${NUMA_NODE}/meminfo"
}
vmstat_get() { awk -v k="$1" '$1==k{print $2}' /proc/vmstat; }
snap_cpu()   {
    awk -v c="cpu${1}" '$1==c {print $2,$3,$4,$5,$6,$7,$8,$9+0}' /proc/stat
}

# --- print configuration -------------------------------------------
log
log "=========================================================="
log " Compaction benchmark  --  mode: ${MODE}"
log "=========================================================="
printf "  %-22s %s\n" "Kernel:"            "$(uname -r)"
printf "  %-22s %s\n" "Mode:"              "${MODE}"
printf "  %-22s %d\n" "NUMA node:"         "${NUMA_NODE}"
printf "  %-22s %d\n" "Pinned CPU:"        "${PIN_CPU}"
printf "  %-22s %d%% per 2 MB\n" "Fragmentation:" "${FREE_PCT}"
printf "  %-22s %d (%d GB)\n"  "Target hugepages:" "${TARGET_HP}" "$((TARGET_HP * 2 / 1024))"
printf "  %-22s %d MB\n"       "Headroom:"        "${RESERVE_MB}"
printf "  %-22s %s MB\n"       "Node free:"       "$(get_free_mb)"
printf "  %-22s %s\n" "DMA offload:"       "$( ((USE_DMA)) && echo on || echo off )"
printf "  %-22s %s\n" "CPU hog:"           "$( ((USE_HOG)) && echo "on (cpu ${PIN_CPU})" || echo off )"

# --- step 1: fragment ----------------------------------------------
FREE_MB=$(get_free_mb)
FRAG_MB=$(( (FREE_MB - RESERVE_MB) / 2 * 2 ))
(( FRAG_MB < 1024 )) && die "Not enough free memory on node ${NUMA_NODE} (${FREE_MB} MB)"

log "Fragmenting node ${NUMA_NODE} (${FRAG_MB} MB, ${FREE_PCT}% free)..."
numactl --membind="${NUMA_NODE}" --cpunodebind="${NUMA_NODE}" \
    "${SCRIPT_DIR}/frag" "${FRAG_MB}" "${FREE_PCT}" \
    2>"${OUTDIR}/frag.log" &
FRAG_PID=$!
echo -1000 > "/proc/${FRAG_PID}/oom_score_adj" 2>/dev/null || true
while ! grep -q "READY" "${OUTDIR}/frag.log" 2>/dev/null; do
    sleep 2
    kill -0 "${FRAG_PID}" 2>/dev/null \
        || { cat "${OUTDIR}/frag.log" >&2; die "Fragmenter died"; }
done
log "Fragmentation ready"

# --- step 2: optional CPU hog --------------------------------------
HOG_FILE="${OUTDIR}/hog_count.txt"
if (( USE_HOG )); then
    : > "${HOG_FILE}"
    taskset -c "${PIN_CPU}" "${SCRIPT_DIR}/hog" "${HOG_FILE}" &
    HOG_PID=$!
    sleep 0.3
    log "CPU hog running (pid=${HOG_PID}) on cpu ${PIN_CPU}"
fi

# --- step 3: snapshot counters before compaction -------------------
MIG_B=$(vmstat_get pgmigrate_success)
MIGF_B=$(vmstat_get pgmigrate_fail)
STALL_B=$(vmstat_get compact_stall)
MSCAN_B=$(vmstat_get compact_migrate_scanned)
FSCAN_B=$(vmstat_get compact_free_scanned)
CPU_B=$(snap_cpu "${PIN_CPU}")
(( USE_DMA )) && {
    echo 0 > "${DCBM_SYSFS}/folios_migrated"
    echo 0 > "${DCBM_SYSFS}/folios_failures"
}

# --- step 4: trigger compaction via compact_alloc.ko ---------------
log "Allocating ${TARGET_HP} hugepages via compact_alloc.ko..."
rmmod compact_alloc 2>/dev/null || true
T0=$(date +%s%N)
insmod "${COMPACT_ALLOC_DIR}/compact_alloc.ko" \
    target_hp="${TARGET_HP}" node="${NUMA_NODE}" pin_cpu="${PIN_CPU}" \
    nofail=1 timeout_s=300
T1=$(date +%s%N)

# --- step 5: collect counters --------------------------------------
HP=$(cat /sys/module/compact_alloc/parameters/nr_allocated 2>/dev/null || echo 0)
MOD_US=$(cat /sys/module/compact_alloc/parameters/elapsed_us 2>/dev/null || echo 0)

HOG_ITERS=0
if (( USE_HOG )); then
    kill -TERM "${HOG_PID}" 2>/dev/null
    wait "${HOG_PID}" 2>/dev/null || true
    HOG_ITERS=$(cat "${HOG_FILE}" 2>/dev/null || echo 0)
    [[ -z "${HOG_ITERS}" ]] && HOG_ITERS=0
    HOG_PID=""
fi

MIG_A=$(vmstat_get pgmigrate_success)
MIGF_A=$(vmstat_get pgmigrate_fail)
STALL_A=$(vmstat_get compact_stall)
MSCAN_A=$(vmstat_get compact_migrate_scanned)
FSCAN_A=$(vmstat_get compact_free_scanned)
CPU_A=$(snap_cpu "${PIN_CPU}")
DMA_MIG=$( (( USE_DMA )) && cat "${DCBM_SYSFS}/folios_migrated" || echo 0 )

WALL=$(( (T1 - T0) / 1000000 ))
MIG=$(( MIG_A   - MIG_B ))
MIGF=$(( MIGF_A - MIGF_B ))
STALLS=$(( STALL_A - STALL_B ))
MSCAN=$(( MSCAN_A - MSCAN_B ))
FSCAN=$(( FSCAN_A - FSCAN_B ))
USPG=0
(( MIG > 0 )) && USPG=$(( WALL * 1000 / MIG ))

b=(${CPU_B}); a=(${CPU_A})
d_user=$(( a[0] - b[0] ))
d_sys=$((  a[2] - b[2] ))
d_idle=$(( a[3] - b[3] ))
d_total=$(( (a[0]-b[0]) + (a[1]-b[1]) + (a[2]-b[2]) + (a[3]-b[3]) +
            (a[4]-b[4]) + (a[5]-b[5]) + (a[6]-b[6]) + (a[7]-b[7]) ))
USR_BP=0; SYS_BP=0; IDLE_BP=0
if (( d_total > 0 )); then
    USR_BP=$(( d_user * 10000 / d_total ))
    SYS_BP=$(( d_sys  * 10000 / d_total ))
    IDLE_BP=$(( d_idle * 10000 / d_total ))
fi

rmmod compact_alloc 2>/dev/null || true

# --- print results --------------------------------------------------
log
log "=== results --- mode: ${MODE} ==="
printf "  %-26s %s\n" "Wall time:"          "${WALL} ms (module: $((MOD_US / 1000)) ms)"
printf "  %-26s %s\n" "Hugepages:"          "${HP} / ${TARGET_HP}"
printf "  %-26s %s\n" "Pages migrated:"     "${MIG}"
printf "  %-26s %s\n" "Migration failures:" "${MIGF}"
printf "  %-26s %s\n" "DMA copies:"         "${DMA_MIG}"
printf "  %-26s %s\n" "Compact stalls:"     "${STALLS}"
printf "  %-26s %s\n" "Migrate scanned:"    "${MSCAN}"
printf "  %-26s %s\n" "Free scanned:"       "${FSCAN}"
printf "  %-26s %d us\n" "Cost per page:"   "${USPG}"
printf "  %-26s %s\n" "Hog iterations:"     "${HOG_ITERS}"
printf "  %-26s user=%s  sys=%s  idle=%s\n" "CPU ${PIN_CPU}:" \
    "$(fmt_pct ${USR_BP})" "$(fmt_pct ${SYS_BP})" "$(fmt_pct ${IDLE_BP})"

# --- save key=value result -----------------------------------------
RFILE="${OUTDIR}/result-${MODE}.txt"
cat > "${RFILE}" <<EOF
mode=${MODE}
kernel=$(uname -r)
node=${NUMA_NODE}
pin_cpu=${PIN_CPU}
free_pct=${FREE_PCT}
target_hp=${TARGET_HP}
wall_ms=${WALL}
module_us=${MOD_US}
hp_got=${HP}
migrated=${MIG}
mig_failed=${MIGF}
dma_copied=${DMA_MIG}
stalls=${STALLS}
migrate_scanned=${MSCAN}
free_scanned=${FSCAN}
us_per_page=${USPG}
hog_iters=${HOG_ITERS}
cpu_user_bp=${USR_BP}
cpu_sys_bp=${SYS_BP}
cpu_idle_bp=${IDLE_BP}
EOF
log "Saved: ${RFILE}"

# --- progress summary ----------------------------------------------
log
log "Completed result files in ${OUTDIR}:"
for m in baseline cpu dma busy-baseline busy-cpu busy-dma; do
    if [[ -f "${OUTDIR}/result-${m}.txt" ]]; then
        log "  [x] ${m}"
    else
        log "  [ ] ${m}"
    fi
done
log
log "When all desired modes are present, run:"
log "    ${0} --mode result --outdir ${OUTDIR}"
