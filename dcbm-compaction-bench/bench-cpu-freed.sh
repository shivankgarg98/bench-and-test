#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Quantify CPU cycles freed by DMA-offloaded compaction.
#
# Idea: pin a hugepage-allocating task (which triggers direct
# compaction) and a CPU-hog workload to the same CPU.  When
# compaction copies pages via DMA instead of memcpy, the CPU is
# (mostly) idle during the transfer and the hog gets more iterations.
# Comparing hog throughput between cpu-only and dma modes directly
# quantifies how much CPU time DMA freed for the competing workload.
#
# What this script does, ROUNDS times for cpu mode, then ROUNDS times
# for dma mode:
#   1. Fragment NUMA node N (frag).
#   2. Start ./hog on the pinned CPU (tight loop counting iterations).
#   3. Pin a hugepage allocation request to the same CPU via
#      compact_alloc.ko (direct compaction runs in that process
#      context, sharing the CPU with hog).
#   4. Kill hog, record its iteration count + /proc/stat for the
#      pinned CPU + DCBM folios_migrated.
#
# Results: per-round CSV under OUTDIR plus a summary that prints the
# average wall_ms, pages migrated, hog iterations, and the
# percentage of additional CPU returned to the competing workload
# when DMA was on.
#
# Usage:
#   sudo ./bench-cpu-freed.sh [OPTIONS]
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
COMPACT_ALLOC_DIR="${SCRIPT_DIR}/compact_alloc"
DCBM_SYSFS="/sys/kernel/dcbm"

NUMA_NODE=1
FREE_PCT=50
RESERVE_MB=4096
TARGET_HP=10000
ROUNDS=5
DCBM_KO=""
OUTDIR=""

usage() {
    cat <<-EOF
	Usage: $0 [OPTIONS]
	  --node N         NUMA node to fragment        (default: ${NUMA_NODE})
	  --free-pct N     Free % per 2 MB region       (default: ${FREE_PCT})
	  --reserve-mb N   Headroom on node             (default: ${RESERVE_MB} MB)
	  --target-hp N    Hugepages to request/round   (default: ${TARGET_HP})
	  --rounds N       Rounds per mode              (default: ${ROUNDS})
	  --dcbm-ko PATH   Path to dcbm.ko (insmod if /sys/kernel/dcbm absent)
	  --outdir DIR     Result directory             (default: /tmp/dcbm-cpufreed-<ts>)
	  -h, --help
	EOF
    exit 0
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --node)        NUMA_NODE="$2";  shift 2;;
        --free-pct)    FREE_PCT="$2";   shift 2;;
        --reserve-mb)  RESERVE_MB="$2"; shift 2;;
        --target-hp)   TARGET_HP="$2";  shift 2;;
        --rounds)      ROUNDS="$2";     shift 2;;
        --dcbm-ko)     DCBM_KO="$2";    shift 2;;
        --outdir)      OUTDIR="$2";     shift 2;;
        -h|--help)     usage;;
        *)             echo "Unknown: $1" >&2; usage;;
    esac
done

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*"; }
die() { printf '[FATAL] %s\n' "$*" >&2; exit 1; }

[[ ${EUID} -eq 0 ]]                || die "Run as root."
command -v numactl >/dev/null      || die "numactl required"
(( FREE_PCT >= 1 && FREE_PCT <= 99 )) || die "free-pct must be 1..99"
[[ -x "${SCRIPT_DIR}/frag" ]]      || die "Run 'make' in ${SCRIPT_DIR} first (frag/hog)"
[[ -x "${SCRIPT_DIR}/hog"  ]]      || die "Run 'make' in ${SCRIPT_DIR} first (frag/hog)"

if [[ ! -f "${COMPACT_ALLOC_DIR}/compact_alloc.ko" ]]; then
    log "Building compact_alloc.ko..."
    make -C "${COMPACT_ALLOC_DIR}" >/dev/null \
        || die "compact_alloc build failed (need linux-headers-$(uname -r))"
fi

[[ -z "${OUTDIR}" ]] && OUTDIR="/tmp/dcbm-cpufreed-$(date +%Y%m%d-%H%M%S)"
mkdir -p "${OUTDIR}"
CSV="${OUTDIR}/results.csv"

PIN_CPU=$(cat /sys/devices/system/node/node${NUMA_NODE}/cpulist \
          | tr ',' '\n' | head -1 | sed 's/-.*//')
HP_NODE="/sys/devices/system/node/node${NUMA_NODE}/hugepages/hugepages-2048kB/nr_hugepages"

fmt_pct() { printf '%d.%02d%%' "$(($1 / 100))" "$(($1 % 100))"; }

# --- helpers --------------------------------------------------------
get_free_mb() {
    awk '/MemFree/{printf "%d", $4/1024}' \
        "/sys/devices/system/node/node${NUMA_NODE}/meminfo"
}
vmstat_get() { awk -v k="$1" '$1==k{print $2}' /proc/vmstat; }
snap_cpu()   {
    awk -v c="cpu${1}" '$1==c {print $2,$3,$4,$5,$6,$7,$8,$9+0}' /proc/stat
}

dcbm_on() {
    if [[ ! -d "${DCBM_SYSFS}" ]]; then
        if [[ -z "${DCBM_KO}" ]]; then
            die "${DCBM_SYSFS} missing.  Pass --dcbm-ko PATH or boot a kernel with DCBM compiled in."
        fi
        log "insmod ${DCBM_KO}"
        insmod "${DCBM_KO}" || die "insmod ${DCBM_KO} failed"
        sleep 1
    fi
    [[ -d "${DCBM_SYSFS}" ]] || die "DCBM module loaded but ${DCBM_SYSFS} missing"
    echo 0 > "${DCBM_SYSFS}/folios_migrated"
    echo 0 > "${DCBM_SYSFS}/folios_failures"
    echo 1 > "${DCBM_SYSFS}/offloading"
}
dcbm_off() {
    [[ -d "${DCBM_SYSFS}" ]] && \
        echo 0 > "${DCBM_SYSFS}/offloading" 2>/dev/null || true
}

# --- cleanup --------------------------------------------------------
FRAG_PID=""; HOG_PID=""
cleanup() {
    rmmod compact_alloc 2>/dev/null || true
    [[ -n "${FRAG_PID}" ]] && kill "${FRAG_PID}" 2>/dev/null || true
    [[ -n "${HOG_PID}"  ]] && kill "${HOG_PID}"  2>/dev/null || true
    dcbm_off 2>/dev/null || true
    echo 0 > "${HP_NODE}" 2>/dev/null || true
}
trap cleanup EXIT

# --- environment ----------------------------------------------------
swapoff -a 2>/dev/null || true
sysctl -qw vm.overcommit_memory=0 vm.panic_on_oom=0
sysctl -qw vm.compaction_proactiveness=0
sysctl -qw kernel.numa_balancing=0
echo madvise > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || true
echo 0 > "${HP_NODE}" 2>/dev/null || true
dcbm_off 2>/dev/null || true

# --- one round ------------------------------------------------------
run_round() {
    local label="$1"

    rmmod compact_alloc 2>/dev/null || true
    [[ -n "${FRAG_PID}" ]] && {
        kill "${FRAG_PID}" 2>/dev/null
        wait "${FRAG_PID}" 2>/dev/null || true
        FRAG_PID=""
    }
    echo 3 > /proc/sys/vm/drop_caches
    sleep 1
    echo 0 > "${HP_NODE}" 2>/dev/null || true

    local free_mb frag_mb
    free_mb=$(get_free_mb)
    frag_mb=$(( (free_mb - RESERVE_MB) / 2 * 2 ))
    (( frag_mb < 1024 )) && die "Not enough memory on node ${NUMA_NODE}"

    : > "${OUTDIR}/frag.log"
    numactl --membind="${NUMA_NODE}" --cpunodebind="${NUMA_NODE}" \
        "${SCRIPT_DIR}/frag" "${frag_mb}" "${FREE_PCT}" \
        2>>"${OUTDIR}/frag.log" &
    FRAG_PID=$!
    echo -1000 > "/proc/${FRAG_PID}/oom_score_adj" 2>/dev/null || true
    while ! grep -q "READY" "${OUTDIR}/frag.log" 2>/dev/null; do
        sleep 2
        kill -0 "${FRAG_PID}" 2>/dev/null \
            || { cat "${OUTDIR}/frag.log" >&2; die "[${label}] fragmenter died"; }
    done

    [[ -d "${DCBM_SYSFS}" ]] && {
        echo 0 > "${DCBM_SYSFS}/folios_migrated"
        echo 0 > "${DCBM_SYSFS}/folios_failures"
    }

    local mig_b mig_a stall_b stall_a cpu_before cpu_after
    mig_b=$(vmstat_get pgmigrate_success)
    stall_b=$(vmstat_get compact_stall)
    cpu_before=$(snap_cpu "${PIN_CPU}")

    # CPU hog on the pinned CPU.
    local hogfile="${OUTDIR}/hog_count.txt"
    : > "${hogfile}"
    taskset -c "${PIN_CPU}" "${SCRIPT_DIR}/hog" "${hogfile}" &
    HOG_PID=$!
    sleep 0.2

    # Hugepage alloc pinned to the same CPU -> direct compaction shares
    # the cycles with hog.
    local t0 t1
    t0=$(date +%s%N)
    rmmod compact_alloc 2>/dev/null || true
    insmod "${COMPACT_ALLOC_DIR}/compact_alloc.ko" \
        target_hp="${TARGET_HP}" node="${NUMA_NODE}" pin_cpu="${PIN_CPU}" \
        nofail=1 timeout_s=300
    t1=$(date +%s%N)

    local hp_got mod_us
    hp_got=$(cat /sys/module/compact_alloc/parameters/nr_allocated 2>/dev/null || echo 0)
    mod_us=$(cat /sys/module/compact_alloc/parameters/elapsed_us  2>/dev/null || echo 0)

    kill -TERM "${HOG_PID}" 2>/dev/null
    wait "${HOG_PID}" 2>/dev/null || true
    local hog_iters
    hog_iters=$(cat "${hogfile}" 2>/dev/null || echo 0)
    [[ -z "${hog_iters}" ]] && hog_iters=0
    HOG_PID=""

    mig_a=$(vmstat_get pgmigrate_success)
    stall_a=$(vmstat_get compact_stall)
    cpu_after=$(snap_cpu "${PIN_CPU}")

    local wall_ms mig stalls dma_mig
    wall_ms=$(( (t1 - t0) / 1000000 ))
    mig=$(( mig_a - mig_b ))
    stalls=$(( stall_a - stall_b ))
    dma_mig=$( [[ -d "${DCBM_SYSFS}" ]] && cat "${DCBM_SYSFS}/folios_migrated" || echo 0 )

    # Per-CPU breakdown for the pinned CPU.
    local b a d_user d_sys d_idle d_total user_bp sys_bp idle_bp
    b=(${cpu_before}); a=(${cpu_after})
    d_user=$(( a[0] - b[0] ))
    d_sys=$(( a[2] - b[2] ))
    d_idle=$(( a[3] - b[3] ))
    d_total=$(( (a[0]-b[0]) + (a[1]-b[1]) + (a[2]-b[2]) + (a[3]-b[3]) +
                (a[4]-b[4]) + (a[5]-b[5]) + (a[6]-b[6]) + (a[7]-b[7]) ))
    user_bp=0; sys_bp=0; idle_bp=0
    if (( d_total > 0 )); then
        user_bp=$(( d_user * 10000 / d_total ))
        sys_bp=$(( d_sys  * 10000 / d_total ))
        idle_bp=$(( d_idle * 10000 / d_total ))
    fi

    rmmod compact_alloc 2>/dev/null || true
    echo 0 > "${HP_NODE}" 2>/dev/null || true

    log "  [${label}] wall=${wall_ms} ms hp=${hp_got}/${TARGET_HP} mig=${mig} dma=${dma_mig} hog=${hog_iters}"
    log "             cpu${PIN_CPU}: user=$(fmt_pct ${user_bp}) sys=$(fmt_pct ${sys_bp}) idle=$(fmt_pct ${idle_bp})"

    echo "${label},${wall_ms},${hp_got},${mig},${dma_mig},${stalls},${hog_iters},${user_bp},${sys_bp},${idle_bp}" \
        >> "${CSV}"
}

run_mode() {
    local mode="$1"
    log
    log "=== ${mode}: ${ROUNDS} rounds, cpu ${PIN_CPU}, target=${TARGET_HP} hp ==="
    for r in $(seq 1 "${ROUNDS}"); do
        run_round "${mode}-r${r}"
    done
    [[ -n "${FRAG_PID}" ]] && {
        kill "${FRAG_PID}" 2>/dev/null
        wait "${FRAG_PID}" 2>/dev/null || true
        FRAG_PID=""
    }
}

# --- header / config ------------------------------------------------
log "=== DMA compaction: CPU-freed measurement ==="
log "Output: ${OUTDIR}"
printf "  %-22s %s\n" "Kernel:"          "$(uname -r)"
printf "  %-22s %d\n" "NUMA node:"       "${NUMA_NODE}"
printf "  %-22s %d\n" "Pinned CPU:"      "${PIN_CPU}"
printf "  %-22s %d%% per 2 MB\n" "Free:" "${FREE_PCT}"
printf "  %-22s %d (%d GB)\n" "Target hugepages:" "${TARGET_HP}" "$((TARGET_HP * 2 / 1024))"
printf "  %-22s %d\n"  "Rounds:"         "${ROUNDS}"

echo "mode,wall_ms,hp_got,migrated,dma_copied,stalls,hog_iters,user_bp,sys_bp,idle_bp" \
    > "${CSV}"

# --- experiment 1: cpu-only -----------------------------------------
run_mode "cpu"

# --- experiment 2: dma-offloaded ------------------------------------
dcbm_on
log "DCBM enabled: offloading=$(cat "${DCBM_SYSFS}/offloading" 2>/dev/null)"
run_mode "dma"
dcbm_off

# --- summary --------------------------------------------------------
log
log "=== summary ==="

awk_summary='
function fmt_pct(bp,    a, b) { a = bp / 100; b = bp % 100; return sprintf("%d.%02d%%", a, b) }
BEGIN { FS = "," }
NR == 1 { next }
{
    mode = $1; gsub(/-r[0-9]+$/, "", mode)
    n[mode]++
    wall[mode] += $2; hp[mode] += $3; mig[mode] += $4
    dma[mode] += $5; stall[mode] += $6; hog[mode] += $7
    usr[mode] += $8; sys[mode] += $9; idle[mode] += $10
}
END {
    printf "  %-6s %8s %6s %12s %10s %16s %8s %8s %8s\n",
        "mode", "wall_ms", "hp_got", "migrated", "dma_copy", "hog_iters",
        "user%", "sys%", "idle%"
    printf "  %-6s %8s %6s %12s %10s %16s %8s %8s %8s\n",
        "------", "--------", "------", "------------", "----------",
        "----------------", "--------", "--------", "--------"
    for (m in n) {
        nn = n[m]
        printf "  %-6s %8d %6d %12d %10d %16d %8s %8s %8s\n",
            m, wall[m]/nn, hp[m]/nn, mig[m]/nn, dma[m]/nn, hog[m]/nn,
            fmt_pct(usr[m]/nn), fmt_pct(sys[m]/nn), fmt_pct(idle[m]/nn)
    }

    if ("cpu" in n && "dma" in n) {
        cpu_hog = hog["cpu"] / n["cpu"]
        dma_hog = hog["dma"] / n["dma"]
        cpu_wall = wall["cpu"] / n["cpu"]
        dma_wall = wall["dma"] / n["dma"]

        printf "\n  hog iters (avg):  cpu=%d  dma=%d\n", cpu_hog, dma_hog
        if (cpu_hog > 0) {
            gain = (dma_hog - cpu_hog) * 100 / cpu_hog
            if (gain > 0)
                printf "  -> DMA freed %.1f%% additional CPU for the competing workload\n", gain
            else if (gain < 0)
                printf "  -> DMA used %.1f%% more CPU than baseline\n", -gain
            else
                printf "  -> No measurable difference in CPU freed\n"
        }
        printf "  wall time (avg):  cpu=%d ms  dma=%d ms", cpu_wall, dma_wall
        if (cpu_wall > 0) {
            d = (cpu_wall - dma_wall) * 100 / cpu_wall
            if (d > 0)        printf "  (DMA %.1f%% faster)\n", d
            else if (d < 0)   printf "  (DMA %.1f%% slower)\n", -d
            else              printf "\n"
        } else printf "\n"
    }
}'

awk "${awk_summary}" "${CSV}"

log
log "CSV: ${CSV}"
log "Done."
