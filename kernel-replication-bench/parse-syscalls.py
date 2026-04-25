#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Parse logs produced by bench-syscalls.sh.

Single log: per-(test, cache state) mean +/- stdev table.
Two logs:   baseline-vs-replicated speedup table for each test.

For the kernel page-replication evaluation use case, the
"baseline" log is from a vanilla kernel and the second is from a
kernel with text/RO-data replication enabled.  The expected outcome
is: cold-cache numbers shrink toward hot-cache numbers because off-
node text fetches are eliminated.

Usage:
    parse-syscalls.py <baseline.log>
    parse-syscalls.py <baseline.log> <replicated.log>
    parse-syscalls.py                       # picks the two newest
                                            # results/syscalls_*.log
"""

import glob
import os
import re
import statistics
import sys
from collections import defaultdict

HEADER_RE = re.compile(r"^# release=(?P<release>\S+)")
LINE_RE = re.compile(
    r"^BENCH\s+cache=(?P<cache>hot|cold)\s+rep=(?P<rep>\d+)\s+"
    r"(?P<test>\S+)\s+us=(?P<us>[\d.]+)\s+n=(?P<n>\d+)"
)


def mean_std(xs):
    if not xs:
        return None, None
    mu = statistics.fmean(xs)
    sd = statistics.pstdev(xs) if len(xs) > 1 else 0.0
    return mu, sd


def load(path):
    release = None
    data = defaultdict(list)
    n_iters = {}
    with open(path) as f:
        for line in f:
            m = HEADER_RE.match(line)
            if m and not release:
                release = m["release"]
            mr = LINE_RE.match(line.strip())
            if not mr:
                continue
            key = (mr["test"], mr["cache"])
            data[key].append(float(mr["us"]))
            n_iters[mr["test"]] = int(mr["n"])
    return release or "(unknown)", data, n_iters


def print_single(release, data, n_iters):
    print(f"Kernel: {release}\n")
    tests = sorted({t for (t, _) in data.keys()})
    print(f"{'test':<24} {'cache':<6} {'us':<22} {'us/iter':<14} {'reps':<5}")
    print("-" * 72)
    for test in tests:
        for cache in ("hot", "cold"):
            xs = data.get((test, cache), [])
            if not xs:
                continue
            mu, sd = mean_std(xs)
            n = n_iters.get(test, 1)
            per_iter = (mu / n) if n else mu
            print(f"{test:<24} {cache:<6} "
                  f"{mu:8.1f} +/- {sd:6.1f}    "
                  f"{per_iter:6.2f}        "
                  f"{len(xs):<5}")
    print()


def _fmt_cell(mu, sd, noisy_pct):
    if mu is None:
        return f"{'--':>21}"
    rel = (sd / mu * 100.0) if mu else 0.0
    flag = "!" if rel >= noisy_pct else " "
    return f"{mu:8.1f} +/- {sd:6.1f}{flag}  "


def print_ab(ka, da, kb, db, noisy_pct=10.0):
    print(f"Baseline kernel:    {ka}")
    print(f"Replicated kernel:  {kb}")
    print(f"('!' flags rows where stdev >= {noisy_pct:.0f}% of mean)")
    print()
    print(f"{'test':<24} {'cache':<6} {'baseline us':<24} "
          f"{'replicated us':<24} {'speedup':<8}")
    print("-" * 90)
    keys = sorted(set(da.keys()) | set(db.keys()))
    for key in keys:
        test, cache = key
        a_mu, a_sd = mean_std(da.get(key, []))
        b_mu, b_sd = mean_std(db.get(key, []))
        if a_mu and b_mu:
            ratio = f"{(a_mu / b_mu):.2f}x"
        elif b_mu:
            ratio = "  new"
        elif a_mu:
            ratio = " gone"
        else:
            ratio = "   -"
        print(f"{test:<24} {cache:<6} "
              f"{_fmt_cell(a_mu, a_sd, noisy_pct)}"
              f"{_fmt_cell(b_mu, b_sd, noisy_pct)}"
              f"{ratio:<8}")
    print()


def main():
    args = sys.argv[1:]
    if not args:
        cands = sorted(glob.glob(os.path.join(
            os.path.dirname(__file__) or ".", "results", "syscalls_*.log")),
                       key=os.path.getmtime)
        if len(cands) >= 2:
            args = cands[-2:]
        elif len(cands) == 1:
            args = cands
        else:
            print("No results/syscalls_*.log found", file=sys.stderr)
            sys.exit(1)

    if len(args) == 1:
        release, data, n_iters = load(args[0])
        print(f"Parsing: {args[0]}\n")
        print_single(release, data, n_iters)
    else:
        ka, da, _ = load(args[0])
        kb, db, _ = load(args[1])
        print(f"Parsing baseline:   {args[0]}")
        print(f"Parsing replicated: {args[1]}\n")
        print_ab(ka, da, kb, db)


if __name__ == "__main__":
    main()
