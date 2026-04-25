#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Force exactly one mTHP page size to be enabled and all others to
# "never", so the test that follows allocates folios at a known
# order regardless of the per-size sysfs defaults.
#
# Usage:
#   sudo ./set-mthp.sh <order>      # order is 2..9 (16 KB .. 2 MB)
#
# Mapping:
#   order=2  -> 16 KB    (4 base pages)
#   order=3  -> 32 KB
#   order=4  -> 64 KB
#   order=5  -> 128 KB
#   order=6  -> 256 KB
#   order=7  -> 512 KB
#   order=8  -> 1 MB
#   order=9  -> 2 MB
#
# Requires CONFIG_TRANSPARENT_HUGEPAGE_MTHP=y kernel.  Not all sizes
# are present on every kernel/arch; missing sysfs files are skipped.
#

set -euo pipefail

if [[ $EUID -ne 0 ]]; then
    echo "Run as root." >&2
    exit 1
fi

set_mthp() {
    local order=$1

    # Sizes (in KB) that map to orders 2..9 on a 4 KB base page system.
    local sizes=(16 32 64 128 256 512 1024 2048)

    if [[ ! "${order}" =~ ^[2-9]$ ]]; then
        echo "usage: set-mthp.sh <order 2..9>" >&2
        return 1
    fi

    local idx=$((order - 2))
    if (( idx >= ${#sizes[@]} )); then
        echo "order ${order} out of range" >&2
        return 1
    fi
    local target_size=${sizes[$idx]}

    # Disable everything else.
    for size in "${sizes[@]}"; do
        local f="/sys/kernel/mm/transparent_hugepage/hugepages-${size}kB/enabled"
        [[ -w ${f} ]] && echo "never" > "${f}" || true
    done

    # Enable just the requested size; "inherit" means "follow the
    # top-level transparent_hugepage/enabled setting", which the
    # bench driver flips to madvise.
    local f="/sys/kernel/mm/transparent_hugepage/hugepages-${target_size}kB/enabled"
    if [[ ! -w ${f} ]]; then
        echo "${f} is not writable; CONFIG_TRANSPARENT_HUGEPAGE_MTHP missing?" >&2
        return 1
    fi
    echo "inherit" > "${f}"
    echo "Enabled hugepage size: ${target_size}kB"
}

set_mthp "${1:-}"
