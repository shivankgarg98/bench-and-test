#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# topo.sh - print die_id -> CPU-id mapping for AMD systems.
#
# Reads /sys/kernel/debug/x86/topo/cpus/<N> (the CPU-topology debug
# files exposed when CONFIG_DEBUG_FS=y on x86) and groups every online
# CPU by its die_id.  Useful on multi-CCX / multi-CCD AMD systems
# (Zen 2/3/4/5) when picking a PIN_CPU for the bench drivers in this
# repo: the per-die mapping is what numactl -H does NOT show — numactl
# only knows NUMA nodes, not the LLC / die boundaries inside them.
#
# x86-only.  On other arches /sys/kernel/debug/x86/topo/ does not
# exist; this script prints a clear error and exits non-zero.
#
# Usage:
#   sudo ./topo.sh
#
# Output:
#   die_id 0: 0 1 2 3 4 5 6 7 ...
#   die_id 1: 8 9 10 11 ...
#   ...
#

set -euo pipefail

TOPO_DIR=/sys/kernel/debug/x86/topo/cpus

if [[ ! -d ${TOPO_DIR} ]]; then
    cat >&2 <<EOF
${TOPO_DIR} not present.  This script needs:

  - x86 architecture
  - kernel built with CONFIG_DEBUG_FS=y
  - debugfs mounted (it usually is, on /sys/kernel/debug)

If you're on ARM / RISC-V, use 'lscpu --extended' instead; the kernel
does not expose a per-die view there.
EOF
    exit 1
fi

if [[ ${EUID} -ne 0 ]]; then
    # The topo files are root-readable on most distros; warn but try
    # anyway (a debugfs with relaxed permissions is rare but exists).
    echo "topo.sh: warning: not running as root, ${TOPO_DIR}/* may be unreadable" >&2
fi

declare -A die_cpus

while IFS= read -r cpu; do
    f="${TOPO_DIR}/${cpu}"
    [[ -r ${f} ]] || continue
    die_id=$(awk '/die_id/ {print $NF; exit}' "${f}")
    [[ -z ${die_id} ]] && continue
    die_cpus[${die_id}]+=" ${cpu}"
done < <(awk -F: '/^processor/ {gsub(/[[:space:]]/, "", $2); print $2}' /proc/cpuinfo)

if [[ ${#die_cpus[@]} -eq 0 ]]; then
    echo "topo.sh: no die_id rows readable in ${TOPO_DIR}/*" >&2
    exit 1
fi

echo "die_id -> CPU IDs"
echo "-----------------"
for die_id in $(printf '%s\n' "${!die_cpus[@]}" | sort -n); do
    cpus=$(printf '%s\n' ${die_cpus[$die_id]} | sort -n | tr '\n' ' ')
    printf "die_id %-3s: %s\n" "${die_id}" "${cpus% }"
done
