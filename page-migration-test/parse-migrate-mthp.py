#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Parse migrate-mthp logs produced by bench-migrate-mthp.sh.

Single log: per (order, direction) mean +/- stdev throughput table.
Two logs:   baseline-vs-optimized speedup per cell, with '!' flagging
            rows whose stdev is at least 5% of the mean.

Usage:
    parse-migrate-mthp.py <baseline.log>
    parse-migrate-mthp.py <baseline.log> <optimized.log>
    parse-migrate-mthp.py                # picks newest two
                                         # results/migrate_mthp_*.log
"""

import glob
import os
import re
import statistics
import sys
from collections import defaultdict

HEADER_RE = re.compile(r"^# release=(?P<release>\S+)")
LINE_RE = re.compile(
    r"^MIG\s+order=(?P<order>\d+)\s+pagesize=(?P<pagesize>\d+)\s+"
    r"src=(?P<src>\d+)\s+dst=(?P<dst>\d+)\s+rep=(?P<rep>\d+)\s+"
    r"page_count=(?P<page_count>\d+)\s+time_s=(?P<time_s>[\d.]+)\s+"
    r"tput_GBps=(?P<tput>[\d.]+)"
)


def pagesize_str(order):
    kb = 4 * (1 << order)
    if kb < 1024:
        return f"{kb}K"
    return f"{kb // 1024}M"


def mean_std(xs):
    if not xs:
        return None, None
    mu = statistics.fmean(xs)
    sd = statistics.pstdev(xs) if len(xs) > 1 else 0.0
    return mu, sd


def load(path):
    release = None
    # data[(order, src, dst)] -> (tput_list, time_list)
    data = defaultdict(lambda: ([], []))
    with open(path) as f:
        for line in f:
            m = HEADER_RE.match(line)
            if m and not release:
                release = m["release"]
            mr = LINE_RE.match(line.strip())
            if not mr:
                continue
            key = (int(mr["order"]), int(mr["src"]), int(mr["dst"]))
            data[key][0].append(float(mr["tput"]))
            data[key][1].append(float(mr["time_s"]))
    return release or "(unknown)", data


def print_single(kernel, data):
    print(f"Kernel: {kernel}\n")
    # Group by (src, dst). Rows = order.
    by_dir = defaultdict(list)
    for key, vals in data.items():
        order, src, dst = key
        by_dir[(src, dst)].append((order, vals))

    for (src, dst) in sorted(by_dir.keys()):
        print(f"=== direction {src} -> {dst} ===")
        print(f"  {'order':<6} {'pgsize':<8} {'tput GB/s':<22} "
              f"{'time s':<18} {'n':<3}")
        print("  " + "-" * 60)
        for order, vals in sorted(by_dir[(src, dst)]):
            t_mu, t_sd = mean_std(vals[0])
            s_mu, s_sd = mean_std(vals[1])
            print(f"  {order:<6} {pagesize_str(order):<8} "
                  f"{t_mu:6.2f} +/- {t_sd:5.2f}       "
                  f"{s_mu:.4f} +/- {s_sd:.4f}   {len(vals[0])}")
        print()


def _fmt_cell(mu, sd, noisy_pct):
    if mu is None:
        return f"{'--':>21}"
    rel = (sd / mu * 100.0) if mu else 0.0
    flag = "!" if rel >= noisy_pct else " "
    return f"{mu:7.2f} +/- {sd:5.2f}{flag}  "


def print_ab(ka, da, kb, db, noisy_pct=5.0):
    print(f"Baseline kernel:   {ka}")
    print(f"Optimized kernel:  {kb}")
    print(f"('!' flags rows where stdev >= {noisy_pct:.0f}% of mean)")
    print()

    keys = sorted(set(da.keys()) | set(db.keys()))
    if not keys:
        print("no data")
        return

    by_dir = defaultdict(set)
    all_orders_seen = set()
    for (order, src, dst) in keys:
        by_dir[(src, dst)].add(order)
        all_orders_seen.add(order)
    orders_row_set = sorted(all_orders_seen)

    for (src, dst) in sorted(by_dir.keys()):
        print(f"=== direction {src} -> {dst} ===")
        print(f"  {'order':<6} {'pgsize':<8} "
              f"{'baseline GB/s':<23} "
              f"{'optimized GB/s':<23} "
              f"{'speedup':<10}")
        print("  " + "-" * 76)
        for order in orders_row_set:
            k = (order, src, dst)
            a_mu, a_sd = mean_std(da.get(k, ([], []))[0])
            b_mu, b_sd = mean_std(db.get(k, ([], []))[0])
            if a_mu is None and b_mu is None:
                print(f"  {order:<6} {pagesize_str(order):<8} "
                      f"{'--':>21}  {'--':>21}  "
                      f"{'  n/a':<10}  (not measured)")
                continue
            if a_mu and b_mu:
                ratio_str = f"{(b_mu / a_mu):.2f}x"
            elif b_mu:
                ratio_str = "  new  "
            elif a_mu:
                ratio_str = " gone  "
            else:
                ratio_str = "  n/a  "
            print(f"  {order:<6} {pagesize_str(order):<8} "
                  f"{_fmt_cell(a_mu, a_sd, noisy_pct)}"
                  f"{_fmt_cell(b_mu, b_sd, noisy_pct)}"
                  f"{ratio_str:<10}")
        print()


def main():
    args = sys.argv[1:]
    if not args:
        cands = sorted(glob.glob(os.path.join(
            os.path.dirname(__file__) or ".",
            "results", "migrate_mthp_*.log")),
                       key=os.path.getmtime)
        if len(cands) >= 2:
            args = cands[-2:]
        elif len(cands) == 1:
            args = cands
        else:
            print("No results/migrate_mthp_*.log found", file=sys.stderr)
            sys.exit(1)

    if len(args) == 1:
        kernel, data = load(args[0])
        print(f"Parsing: {args[0]}\n")
        print_single(kernel, data)
    else:
        ka, da = load(args[0])
        kb, db = load(args[1])
        print(f"Parsing baseline:  {args[0]}")
        print(f"Parsing optimized: {args[1]}\n")
        print_ab(ka, da, kb, db)


if __name__ == "__main__":
    main()
