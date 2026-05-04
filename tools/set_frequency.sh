#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# set_frequency.sh - pin every online CPU to the "performance" governor.
#
# A small, idempotent helper for benchmark prep.  bench-prep.sh in this
# directory does the same thing as one of its many steps; use this
# script when you only want the governor change and none of the IRQ /
# cstate / THP fiddling that bench-prep.sh also does.
#
# What it does (and only what it does):
#   * for every CPU N currently online (per /sys/devices/system/cpu/online),
#     write "performance" to /sys/devices/system/cpu/cpuN/cpufreq/scaling_governor
#
# It does NOT touch:
#   * cpufreq boost / amd_pstate mode (use bench-prep.sh)
#   * cstate floor                    (use bench-prep.sh)
#   * IRQ affinity, watchdogs, NUMA balancing
#
# AMD-specific power-tuning helpers (commented out at the bottom) are
# kept here as a reference for the AVT-tool incantation that
# additionally pins core / L3 clocks; only useful on systems with
# /opt/AMD/AVT/AVTCMD installed.
#
# Usage:
#   sudo ./set_frequency.sh
#

set -euo pipefail

if [[ ${EUID} -ne 0 ]]; then
    echo "Run as root: writing scaling_governor needs CAP_SYS_ADMIN." >&2
    exit 1
fi

count=0
skipped=0
for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_governor; do
    [[ -w "${f}" ]] || { skipped=$((skipped + 1)); continue; }
    if echo performance > "${f}"; then
        count=$((count + 1))
    else
        skipped=$((skipped + 1))
    fi
done

echo "set_frequency: governor=performance on ${count} CPUs (${skipped} skipped)"

# Optional, AMD-internal AVTCMD knobs.  Left commented because the tool
# is not in $PATH on a stock distro install; uncomment if you have it.
#
# sudo /opt/AMD/AVT/AVTCMD -module pmm "cclk_control_force(2500)"
# sudo /opt/AMD/AVT/AVTCMD -module pmm "set_fdd_scalar(core_cks=10,l3_cks=10)"
# sudo /opt/AMD/AVT/AVTCMD -module pmm "set_cac_threshold(255:255:65535)"
# sudo /opt/AMD/AVT/AVTCMD -module pmm "set_psm_margin(10)"
