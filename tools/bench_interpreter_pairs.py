#!/usr/bin/env python3
"""Compare scheduled block-interpreter throughput between two slopstation_bench builds.

The two binaries are alternated on the same workload so host frequency and
background load affect both sides of the comparison. The median of the counted
runs is the reported result; the minimum and maximum show the observed spread.

Stdlib only, so it runs with the uv-managed interpreter already on PATH.
"""

from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys
from pathlib import Path

RATE_RE = re.compile(r"^\s*scheduled:\s+[0-9.]+\s+s\s+(\d+)\s+cycles/s", re.MULTILINE)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--baseline",
        required=True,
        type=Path,
        help="pre-change slopstation_bench binary",
    )
    parser.add_argument(
        "--candidate",
        required=True,
        type=Path,
        help="post-change slopstation_bench binary",
    )
    parser.add_argument(
        "--pairs",
        type=int,
        default=5,
        help="counted baseline/candidate pairs (default: 5)",
    )
    parser.add_argument(
        "--warmup", type=int, default=1, help="uncounted warmup pairs (default: 1)"
    )
    parser.add_argument(
        "--cycles",
        type=int,
        default=20_000_000,
        help="emulated-cycle budget (default: 20000000)",
    )
    parser.add_argument(
        "--path", default="all", help="slopstation_bench --path value (default: all)"
    )
    parser.add_argument(
        "--rom", help="PS-EXE workload path (default: benchmark default)"
    )
    parser.add_argument(
        "--min-ratio",
        type=float,
        default=1.12,
        help="required candidate/baseline ratio (default: 1.12)",
    )
    return parser.parse_args()


def run_once(binary: Path, args: argparse.Namespace) -> int:
    command = [
        str(binary),
        "--path",
        args.path,
        "--cycles",
        str(args.cycles),
    ]
    if args.rom is not None:
        command.extend(["--rom", str(args.rom)])
    result = subprocess.run(command, text=True, capture_output=True)
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} exited with {result.returncode}")
    match = RATE_RE.search(result.stdout)
    if match is None:
        sys.stderr.write(result.stdout)
        raise SystemExit(f"could not find a scheduled rate in {binary} output")
    return int(match.group(1))


def describe(label: str, rates: list[int]) -> None:
    print(
        f"{label}: median {statistics.median(rates):,.0f} cycles/s "
        f"(min {min(rates):,}, max {max(rates):,}, n={len(rates)})"
    )


def main() -> int:
    args = parse_args()
    paths = [args.baseline, args.candidate]
    if args.rom is not None:
        paths.append(args.rom)
    for path in paths:
        if not path.exists():
            raise SystemExit(f"missing path: {path}")
    if args.pairs < 5:
        print(
            "warning: the spec floor calls for at least five counted pairs",
            file=sys.stderr,
        )

    for index in range(args.warmup):
        baseline = run_once(args.baseline, args)
        candidate = run_once(args.candidate, args)
        print(
            f"warmup {index + 1}: baseline {baseline:,}, candidate {candidate:,} cycles/s"
        )

    baseline_rates: list[int] = []
    candidate_rates: list[int] = []
    for index in range(args.pairs):
        # Alternate the order inside each pair so a slow upward or downward
        # host drift does not land on one side of the comparison.
        if index % 2 == 0:
            baseline = run_once(args.baseline, args)
            candidate = run_once(args.candidate, args)
        else:
            candidate = run_once(args.candidate, args)
            baseline = run_once(args.baseline, args)
        baseline_rates.append(baseline)
        candidate_rates.append(candidate)
        print(
            f"pair {index + 1}: baseline {baseline:,}, candidate {candidate:,} cycles/s "
            f"({candidate / baseline:.3f}x)"
        )

    baseline_median = statistics.median(baseline_rates)
    candidate_median = statistics.median(candidate_rates)
    ratio = candidate_median / baseline_median
    describe("baseline", baseline_rates)
    describe("candidate", candidate_rates)
    print(f"ratio: {ratio:.3f}x (required {args.min_ratio:.3f}x)")
    if ratio < args.min_ratio:
        print("FAIL: candidate median is below the required ratio", file=sys.stderr)
        return 1
    print("PASS: candidate median meets the required ratio")
    return 0


if __name__ == "__main__":
    sys.exit(main())
