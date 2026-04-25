#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Parse migrate-hugetlb logs produced by bench-migrate-hugetlb.sh.

Single log: per-direction mean +/- stdev throughput table.
Two logs:   baseline-vs-optimized speedup table per direction.

Usage:
    parse-migrate-hugetlb.py <baseline.log>
    parse-migrate-hugetlb.py <baseline.log> <optimized.log>
    parse-migrate-hugetlb.py                # uses two newest results/migrate_*.log
                                            # (skips migrate_mthp_*.log)
"""

import glob
import os
import re
import statistics
import sys
from collections import defaultdict

HEADER_RE = re.compile(r"^# release=(?P<release>\S+)")
LINE_RE = re.compile(
    r"^MIG\s+src=(?P<src>\d+)\s+dst=(?P<dst>\d+)\s+rep=(?P<rep>\d+)\s+"
    r"num_pages=(?P<num_pages>\d+)\s+time_s=(?P<time_s>[\d.]+)\s+"
    r"tput_GBps=(?P<tput>[\d.]+)"
)


def mean_std(xs):
    if not xs:
        return None, None
    mu = statistics.fmean(xs)
    sd = statistics.pstdev(xs) if len(xs) > 1 else 0.0
    return mu, sd


def load(path):
    release = None
    # data[(src,dst)] -> (list of tput, list of time_s)
    data = defaultdict(lambda: ([], []))
    with open(path) as f:
        for line in f:
            m = HEADER_RE.match(line)
            if m and not release:
                release = m["release"]
            mr = LINE_RE.match(line.strip())
            if not mr:
                continue
            key = (int(mr["src"]), int(mr["dst"]))
            data[key][0].append(float(mr["tput"]))
            data[key][1].append(float(mr["time_s"]))
    return release or "(unknown)", data


def print_single(kernel, data):
    print(f"Kernel: {kernel}\n")
    print(f"{'dir':<8} {'tput GB/s':<22} {'time s':<20} {'n':<3}")
    print("-" * 55)
    for key in sorted(data.keys()):
        src, dst = key
        tput, time_s = data[key]
        t_mu, t_sd = mean_std(tput)
        s_mu, s_sd = mean_std(time_s)
        print(f"{src}->{dst:<5} {t_mu:6.2f} +/- {t_sd:5.2f}       "
              f"{s_mu:.4f} +/- {s_sd:.4f}   {len(tput)}")
    print()


def print_ab(ka, da, kb, db):
    print(f"Baseline kernel:   {ka}")
    print(f"Optimized kernel:  {kb}")
    print()
    print(f"{'dir':<8} {'baseline GB/s':<22} {'optimized GB/s':<22} "
          f"{'speedup':<10} {'time saved / GB':<18}")
    print("-" * 84)
    for key in sorted(set(da.keys()) & set(db.keys())):
        src, dst = key
        at_mu, at_sd = mean_std(da[key][0])
        as_mu, _ = mean_std(da[key][1])
        bt_mu, bt_sd = mean_std(db[key][0])
        bs_mu, _ = mean_std(db[key][1])
        ratio = (bt_mu / at_mu) if (at_mu and bt_mu) else None
        ratio_s = f"{ratio:.2f}x" if ratio else "-"
        saved_ms = (as_mu - bs_mu) * 1000.0 if (as_mu and bs_mu) else None
        saved_s = f"{saved_ms:+.2f} ms" if saved_ms is not None else "-"
        print(f"{src}->{dst:<5} {at_mu:6.2f} +/- {at_sd:5.2f}       "
              f"{bt_mu:6.2f} +/- {bt_sd:5.2f}       "
              f"{ratio_s:<10} {saved_s:<18}")


def main():
    args = sys.argv[1:]
    if not args:
        cands = sorted(glob.glob(os.path.join(
            os.path.dirname(__file__) or ".", "results", "migrate_*.log")),
                       key=os.path.getmtime)
        cands = [p for p in cands
                 if not os.path.basename(p).startswith("migrate_mthp_")]
        if len(cands) >= 2:
            args = cands[-2:]
        elif len(cands) == 1:
            args = cands
        else:
            print("No results/migrate_*.log found", file=sys.stderr)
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
