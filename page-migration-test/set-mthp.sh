#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# Force exactly one mTHP page size to be enabled and all others to
# "never", so the test that follows allocates folios at a known
# order regardless of the per-size sysfs defaults.
#
# Usage:
#   sudo ./set-mthp.sh <order>      # 0 = disable all mTHP, 2..9 = enable just that size
#
# Mapping:
#   order=0  -> disable every configurable mTHP size (mTHP off)
#   order=2  -> 16 KB    (4 base pages)
#   order=3  -> 32 KB
#   order=4  -> 64 KB
#   order=5  -> 128 KB
#   order=6  -> 256 KB
#   order=7  -> 512 KB
#   order=8  -> 1 MB
#   order=9  -> 2 MB
#
# Order 1 (8 KB) is rejected because on configurations where 8 KB is
# always-on it cannot be toggled via sysfs.
#
# Requires CONFIG_TRANSPARENT_HUGEPAGE_MTHP=y kernel.  Not all sizes
# are present on every kernel/arch; missing sysfs files are skipped.
#

set -euo pipefail

THP_DIR=/sys/kernel/mm/transparent_hugepage
PAGE_SIZES=(16 32 64 128 256 512 1024 2048)

set_mthp() {
    local page_order=$1

    if [[ ${EUID} -ne 0 ]]; then
        echo "Run as root (try: sudo $0 ${page_order})" >&2
        return 1
    fi

    if [[ -z "${page_order}" || ! "${page_order}" =~ ^[0-9]$ ]]; then
        cat >&2 <<-EOF
		Usage: $0 <page_order>
		  0   : disable all mTHP sizes (mTHP off)
		  2-9 : enable only the matching size (16 KB .. 2 MB)
		EOF
        return 1
    fi

    if [[ "${page_order}" -eq 1 ]]; then
        echo "Invalid page order 1 (8 KB mTHP cannot be toggled here)." >&2
        return 1
    fi

    # Disable everything first.
    local wrote_any=0 size f
    for size in "${PAGE_SIZES[@]}"; do
        f="${THP_DIR}/hugepages-${size}kB/enabled"
        if [[ -e "${f}" ]]; then
            if ! echo "never" > "${f}"; then
                echo "Failed to write ${f}" >&2
                return 1
            fi
            wrote_any=1
        fi
    done

    if [[ ${wrote_any} -eq 0 ]]; then
        echo "No mTHP enabled files found under ${THP_DIR} " \
             "(kernel without CONFIG_TRANSPARENT_HUGEPAGE_MTHP?)." >&2
        return 1
    fi

    if [[ "${page_order}" -eq 0 ]]; then
        echo "Disabled all mTHP sizes."
        return 0
    fi

    local idx=$(( page_order - 2 ))
    size=${PAGE_SIZES[$idx]}
    local target="${THP_DIR}/hugepages-${size}kB/enabled"

    if [[ ! -e "${target}" ]]; then
        echo "Kernel does not expose ${target} " \
             "(order ${page_order} unsupported here)." >&2
        return 1
    fi

    # "inherit" follows the top-level transparent_hugepage/enabled
    # setting, which the bench drivers flip to madvise.
    if ! echo "inherit" > "${target}"; then
        echo "Failed to enable ${target}" >&2
        return 1
    fi
    echo "Enabled hugepage size: ${size}kB (order ${page_order})"
}

set_mthp "${1:-}"
