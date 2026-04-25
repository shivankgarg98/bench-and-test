#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# bench-prep.sh - quiesce the system for low-variance benchmarking.
#
# Tunes runtime knobs that the kernel config alone cannot fix:
#   * CPU frequency / turbo / P-state driver mode
#   * deep cstate floor (via /dev/cpu_dma_latency)
#   * stops daemons that move IRQs (irqbalance) or wake the CPU often
#   * IRQ affinity: steer migratable IRQs off the bench CPU
#   * THP / mTHP sysfs knobs (frozen to a deterministic state)
#   * sysctl: numa_balancing, watchdogs, RT throttling
#
# It does NOT change kernel config or boot cmdline.  For best results,
# pair this with a kernel built with FTRACE/UBSAN/KFENCE/lockup
# detectors disabled, and boot with:
#
#   isolcpus=domain,managed_irq,<CPU>  nohz_full=<CPU>  rcu_nocbs=<CPU>
#   mitigations=off  nosmt=force  preempt=none
#   amd_pstate=passive  init_on_alloc=0 init_on_free=0
#   numa_balancing=disable  transparent_hugepage=madvise
#
# Usage:
#   sudo ./bench-prep.sh                 # prep CPU 4 (default)
#   sudo ./bench-prep.sh <bench-cpu>     # prep an arbitrary CPU
#   sudo ./bench-prep.sh <bench-cpu> <sibling-cpu>
#                                        # also offline the SMT sibling
#
# After running, drive your benches with:
#
#   PIN_CPU=<bench-cpu> sudo ./bench-foo.sh
#
set -euo pipefail

BENCH_CPU=${1:-4}
SIBLING_CPU=${2:-}

if [[ $EUID -ne 0 ]]; then
    echo "ERROR: must run as root (uses /sys, /proc, sysctl)" >&2
    exit 1
fi

log() { printf '[prep] %s\n' "$*"; }

# 1. Stop daemons that move IRQs around or burn CPU.
for svc in irqbalance tuned rsyslog systemd-journald cron anacron crond; do
    if systemctl is-active --quiet "$svc" 2>/dev/null; then
        log "stop $svc"
        systemctl stop "$svc" || true
    fi
done

# 2. Freeze CPU frequency.  AMD systems: disable boost, force passive
# amd-pstate (governor-controlled), then pin every CPU to performance.
if [[ -w /sys/devices/system/cpu/cpufreq/boost ]]; then
    echo 0 > /sys/devices/system/cpu/cpufreq/boost
    log "cpu boost: disabled"
fi
if [[ -w /sys/devices/system/cpu/amd_pstate/status ]]; then
    cur=$(cat /sys/devices/system/cpu/amd_pstate/status)
    if [[ "$cur" != "passive" ]]; then
        echo passive > /sys/devices/system/cpu/amd_pstate/status || true
        log "amd_pstate: $cur -> passive"
    else
        log "amd_pstate: passive (already)"
    fi
fi
for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo performance > "$g" 2>/dev/null || true
done
log "governor: performance on all CPUs"

# 3. Lock the deepest cstate to C0/C1 by holding /dev/cpu_dma_latency
# open with target=0 us.  Any previous holder is killed first.
CSTATE_PID_FILE=/run/bench-cstate-lock.pid
if [[ -f $CSTATE_PID_FILE ]] && kill -0 "$(cat $CSTATE_PID_FILE)" 2>/dev/null; then
    kill "$(cat $CSTATE_PID_FILE)" || true
    rm -f $CSTATE_PID_FILE
fi
setsid bash -c '
    exec 3<>/dev/cpu_dma_latency
    printf "\0\0\0\0" >&3
    echo $$ > '"$CSTATE_PID_FILE"'
    sleep infinity
' </dev/null >/dev/null 2>&1 &
sleep 0.1
log "cstate floor: locked via /dev/cpu_dma_latency (pid=$(cat $CSTATE_PID_FILE 2>/dev/null || echo '?'))"

# 4. Disable watchdogs, NUMA balancing, RT throttling.
for k in kernel/watchdog kernel/nmi_watchdog kernel/numa_balancing \
         kernel/sched_rt_runtime_us; do
    f=/proc/sys/$k
    case $k in
        kernel/watchdog|kernel/nmi_watchdog|kernel/numa_balancing)
            [[ -w $f ]] && echo 0 > "$f" && log "sysctl $k=0" ;;
        kernel/sched_rt_runtime_us)
            [[ -w $f ]] && echo -1 > "$f" && log "sysctl $k=-1 (no RT throttling)" ;;
    esac
done

# 5. Transparent huge pages: deterministic state.  The mTHP migrate
# script toggles per-order enabled flags itself; we only set the
# top-level knobs here.
if [[ -d /sys/kernel/mm/transparent_hugepage ]]; then
    echo madvise > /sys/kernel/mm/transparent_hugepage/enabled || true
    echo never   > /sys/kernel/mm/transparent_hugepage/defrag  || true
    log "THP: enabled=madvise defrag=never"
fi

# 6. IRQ steering: route migratable IRQs off the bench CPU.
NR_CPUS=$(nproc --all)
MASK_LIST="0-$((BENCH_CPU-1)),$((BENCH_CPU+1))-$((NR_CPUS-1))"
MASK_LIST=$(echo "$MASK_LIST" | sed 's/^-[0-9]*,//; s/,[0-9]*-$//')

moved=0; failed=0
for i in /proc/irq/[0-9]*; do
    if echo "$MASK_LIST" > "$i/smp_affinity_list" 2>/dev/null; then
        moved=$((moved + 1))
    else
        failed=$((failed + 1))
    fi
done
log "IRQ steering: $moved reassigned off cpu$BENCH_CPU, $failed pinned (managed/per-cpu - expected)"

# 7. Optional: offline the SMT sibling so the bench CPU has the core
# fully to itself.  If you boot with nosmt=force, this is unnecessary.
if [[ -n $SIBLING_CPU ]]; then
    if [[ -w /sys/devices/system/cpu/cpu$SIBLING_CPU/online ]]; then
        echo 0 > /sys/devices/system/cpu/cpu$SIBLING_CPU/online
        log "cpu$SIBLING_CPU: offlined (SMT sibling of cpu$BENCH_CPU)"
    fi
fi

# 8. Print verification summary.
echo
echo "=== verification ==="
printf "  kernel:    %s\n" "$(uname -r)"
printf "  bench cpu: %s\n" "$BENCH_CPU"
printf "  freq:      cpu%s = %s kHz (max=%s kHz)\n" "$BENCH_CPU" \
    "$(cat /sys/devices/system/cpu/cpu$BENCH_CPU/cpufreq/scaling_cur_freq 2>/dev/null || echo '?')" \
    "$(cat /sys/devices/system/cpu/cpu$BENCH_CPU/cpufreq/scaling_max_freq 2>/dev/null || echo '?')"
printf "  governor:  %s\n" \
    "$(cat /sys/devices/system/cpu/cpu$BENCH_CPU/cpufreq/scaling_governor 2>/dev/null || echo '?')"
printf "  boost:     %s\n" \
    "$(cat /sys/devices/system/cpu/cpufreq/boost 2>/dev/null || echo 'n/a')"
printf "  nohz_full: %s\n" \
    "$(cat /sys/devices/system/cpu/nohz_full 2>/dev/null || echo '?')"
printf "  isolated:  %s\n" \
    "$(cat /sys/devices/system/cpu/isolated 2>/dev/null || echo '?')"
printf "  watchdog:  %s\n" "$(cat /proc/sys/kernel/watchdog)"
printf "  numa_bal:  %s\n" "$(cat /proc/sys/kernel/numa_balancing)"
if [[ -d /sys/kernel/mm/transparent_hugepage ]]; then
    printf "  THP:       enabled=%s defrag=%s\n" \
        "$(awk 'match($0,/\[.*\]/){print substr($0,RSTART+1,RLENGTH-2)}' /sys/kernel/mm/transparent_hugepage/enabled)" \
        "$(awk 'match($0,/\[.*\]/){print substr($0,RSTART+1,RLENGTH-2)}' /sys/kernel/mm/transparent_hugepage/defrag)"
fi
echo
log "ready. drive your benches with: PIN_CPU=$BENCH_CPU sudo ./bench-foo.sh"
