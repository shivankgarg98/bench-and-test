#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Parse one or two logs produced by bench-dma-bw.sh.

Single log: print per-(mode, channels, xfer_size) throughput grid plus
            per-phase breakdown (prep / submit / issue / wait, in us
            summed across channels for the whole timed loop).
Two logs:   print a baseline-vs-optimised table per cell, with '!'
            flagging rows whose stdev is at least 5% of the mean.

Mode names (sg_mode in the kernel module):
   0  single-page    reuse one folio per channel (peak engine)
   1  memcpy-loop    DCBM-style, one prep_dma_memcpy per SG entry
   2  memcpy_sg      one prep_dma_memcpy_sg per batch

Usage:
    parse-dma-bw.py <baseline.log>
    parse-dma-bw.py <baseline.log> <optimised.log>
    parse-dma-bw.py                 # picks the two newest results/dma_bw_*.log
"""

import glob
import os
import re
import statistics
import sys
from collections import defaultdict

HEADER_RE = re.compile(r"^# release=(?P<release>\S+)")
LINE_RE = re.compile(
    r"^MODE\s+mode=(?P<mode>\d+)\s+mode_name=(?P<name>\S+)\s+"
    r"channels=(?P<channels>\d+)\s+xfer_size=(?P<xfer>\d+)\s+"
    r"sg_entries=(?P<sge>\d+)\s+iterations=(?P<iters>\d+)\s+"
    r"rep=(?P<rep>\d+)\s+agg_GBps=(?P<tput>[\d.]+)\s+"
    r"run_us=(?P<run_us>\d+)\s+prep_us=(?P<prep_us>\d+)\s+"
    r"submit_us=(?P<submit_us>\d+)\s+issue_us=(?P<issue_us>\d+)\s+"
    r"wait_us=(?P<wait_us>\d+)\s+prep_calls=(?P<calls>\d+)"
)


def bytes_str(n):
    for unit, step in [("G", 1 << 30), ("M", 1 << 20), ("K", 1 << 10)]:
        if n >= step and n % step == 0:
            return f"{n // step}{unit}"
    return f"{n}B"


def mean_std(xs):
    if not xs:
        return None, None
    mu = statistics.fmean(xs)
    sd = statistics.pstdev(xs) if len(xs) > 1 else 0.0
    return mu, sd


def load(path):
    """key -> {tput: [], run_us: [], prep_us: [], submit_us: [],
              issue_us: [], wait_us: [], calls: []}"""
    release = None
    data = defaultdict(lambda: {k: [] for k in (
        "tput", "run_us", "prep_us", "submit_us",
        "issue_us", "wait_us", "calls")})
    with open(path) as f:
        for line in f:
            m = HEADER_RE.match(line)
            if m and not release:
                release = m["release"]
            mr = LINE_RE.match(line.strip())
            if not mr:
                continue
            key = (int(mr["mode"]), mr["name"],
                   int(mr["channels"]), int(mr["xfer"]))
            d = data[key]
            d["tput"].append(float(mr["tput"]))
            d["run_us"].append(int(mr["run_us"]))
            d["prep_us"].append(int(mr["prep_us"]))
            d["submit_us"].append(int(mr["submit_us"]))
            d["issue_us"].append(int(mr["issue_us"]))
            d["wait_us"].append(int(mr["wait_us"]))
            d["calls"].append(int(mr["calls"]))
    return release or "(unknown)", data


def print_single(release, data):
    print(f"Kernel: {release}\n")
    by_xfer = defaultdict(list)
    for key, vals in data.items():
        mode, name, chans, xfer = key
        by_xfer[xfer].append((mode, name, chans, vals))

    for xfer in sorted(by_xfer.keys()):
        print(f"=== xfer_size = {bytes_str(xfer)} ===")
        print(f"  {'mode':<14} {'chans':<6} {'tput GB/s':<22} "
              f"{'run ms':<10} {'prep_us':<10} {'wait_us':<10} {'n':<3}")
        print("  " + "-" * 74)
        for mode, name, chans, vals in sorted(by_xfer[xfer]):
            t_mu, t_sd = mean_std(vals["tput"])
            r_mu, _ = mean_std(vals["run_us"])
            p_mu, _ = mean_std(vals["prep_us"])
            w_mu, _ = mean_std(vals["wait_us"])
            r_str = f"{r_mu/1000.0:.2f}" if r_mu is not None else "-"
            p_str = f"{p_mu:.0f}" if p_mu is not None else "-"
            w_str = f"{w_mu:.0f}" if w_mu is not None else "-"
            print(f"  {name:<14} c={chans:<4} "
                  f"{t_mu:6.2f} +/- {t_sd:5.2f}       "
                  f"{r_str:<10} {p_str:<10} {w_str:<10} "
                  f"{len(vals['tput'])}")
        print()


def _fmt_cell(mu, sd, noisy_pct):
    if mu is None:
        return f"{'--':>21}"
    rel = (sd / mu * 100.0) if mu else 0.0
    flag = "!" if rel >= noisy_pct else " "
    return f"{mu:7.2f} +/- {sd:5.2f}{flag}  "


def print_ab(ka, da, kb, db, noisy_pct=5.0):
    print(f"Baseline kernel:   {ka}")
    print(f"Optimised kernel:  {kb}")
    print(f"('!' flags rows where stdev >= {noisy_pct:.0f}% of mean)")
    print()

    keys = sorted(set(da.keys()) | set(db.keys()))
    if not keys:
        print("No data.")
        return

    # Group into per-xfer tables.
    by_xfer = defaultdict(list)
    for k in keys:
        by_xfer[k[3]].append(k)

    for xfer in sorted(by_xfer.keys()):
        print(f"=== xfer_size = {bytes_str(xfer)} ===")
        print(f"  {'mode':<14} {'chans':<6} "
              f"{'baseline GB/s':<23} "
              f"{'optimised GB/s':<23} "
              f"{'speedup':<10}")
        print("  " + "-" * 78)
        for k in sorted(by_xfer[xfer]):
            mode, name, chans, _ = k
            a_mu, a_sd = mean_std(da.get(k, {}).get("tput", []))
            b_mu, b_sd = mean_std(db.get(k, {}).get("tput", []))
            if a_mu and b_mu:
                ratio = f"{(b_mu / a_mu):.2f}x"
            elif b_mu:
                ratio = "  new  "
            elif a_mu:
                ratio = " gone  "
            else:
                ratio = "  n/a  "
            print(f"  {name:<14} c={chans:<4} "
                  f"{_fmt_cell(a_mu, a_sd, noisy_pct)}"
                  f"{_fmt_cell(b_mu, b_sd, noisy_pct)}"
                  f"{ratio:<10}")
        print()


def main():
    args = sys.argv[1:]
    if not args:
        cands = sorted(glob.glob(os.path.join(
            os.path.dirname(__file__) or ".", "results", "dma_bw_*.log")),
                       key=os.path.getmtime)
        if len(cands) >= 2:
            args = cands[-2:]
        elif len(cands) == 1:
            args = cands
        else:
            print("No results/dma_bw_*.log found", file=sys.stderr)
            sys.exit(1)

    if len(args) == 1:
        release, data = load(args[0])
        print(f"Parsing: {args[0]}\n")
        print_single(release, data)
    else:
        ka, da = load(args[0])
        kb, db = load(args[1])
        print(f"Parsing baseline:  {args[0]}")
        print(f"Parsing optimised: {args[1]}\n")
        print_ab(ka, da, kb, db)


if __name__ == "__main__":
    main()
