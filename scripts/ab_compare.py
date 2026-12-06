#!/usr/bin/env python3
"""Interleaved A/B(/C...) comparison of flux_bench_queue builds.

Laptop and hybrid CPUs drift with temperature and turbo budget, so comparing
two long runs taken one after the other is misleading: whichever binary runs
first from idle gets boosted. This driver rotates the variants per
(workload, threads) configuration in short runs, so every variant sees the
same thermal conditions, and reports the median across rounds.

Example:
    python scripts/ab_compare.py --variant base=old/flux_bench_queue \
        --variant new=build/release/bench/flux_bench_queue --rounds 4

Each variant is a NAME=PATH pair pointing at a flux_bench_queue executable.
Only the flux::mpmc_queue rows are compared (the mutex baseline is identical
code in every build).
"""

from __future__ import annotations

import argparse
import csv
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

CONFIGS = [
    ("balanced", 1),
    ("balanced", 2),
    ("balanced", 4),
    ("balanced", 8),
    ("split", 2),
    ("split", 4),
    ("split", 8),
]


def run_once(exe: str, workload: str, threads: int, args: argparse.Namespace) -> tuple[float, float]:
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "result.csv"
        subprocess.run(
            [
                exe,
                "--workloads", workload,
                "--threads", str(threads),
                "--reps", str(args.reps),
                "--ops", str(args.ops),
                "--latency-ops", str(args.latency_ops),
                "--csv", str(out),
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        with out.open(newline="") as f:
            for row in csv.DictReader(f):
                if row["queue"].startswith("flux"):
                    return float(row["ops_per_sec_median"]) / 1e6, float(row["p99_ns"])
    raise RuntimeError(f"no flux row produced by {exe}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--variant", action="append", required=True, metavar="NAME=PATH")
    parser.add_argument("--rounds", type=int, default=4)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument("--ops", type=int, default=300_000)
    parser.add_argument("--latency-ops", type=int, default=20_000)
    args = parser.parse_args()

    variants = []
    for spec in args.variant:
        name, sep, path = spec.partition("=")
        if not sep or not Path(path).exists():
            parser.error(f"bad variant {spec!r} (expected NAME=PATH to an existing file)")
        variants.append((name, path))

    names = [n for n, _ in variants]
    header = f"{'workload':9} {'thr':>3} | " + " ".join(f"{n:>9}" for n in names) + " | " + " ".join(
        f"{'p99 ' + n:>11}" for n in names
    )
    print(f"median Mops/s and p99 ns over {args.rounds} rotated rounds")
    print(header)
    for workload, threads in CONFIGS:
        results: dict[str, list[tuple[float, float]]] = {n: [] for n in names}
        for r in range(args.rounds):
            order = variants[r % len(variants):] + variants[: r % len(variants)]  # rotate start
            for name, exe in order:
                results[name].append(run_once(exe, workload, threads, args))
        tput = {n: statistics.median(x[0] for x in results[n]) for n in names}
        p99 = {n: statistics.median(x[1] for x in results[n]) for n in names}
        print(
            f"{workload:9} {threads:>3} | "
            + " ".join(f"{tput[n]:9.1f}" for n in names)
            + " | "
            + " ".join(f"{p99[n]:11.0f}" for n in names),
            flush=True,
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
