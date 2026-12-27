#!/usr/bin/env python3
"""Compare `slopstation_bench --path transfers` throughput between two builds.

Alternates baseline and candidate runs so host frequency and background load
affect both sides. Reports the median Mpixels/s per workload and gates the
candidate against a non-regression floor.

Stdlib only.
"""

from __future__ import annotations

import argparse
import re
import statistics
import sys
from pathlib import Path

from bench_pairs_common import (
    add_common_arguments,
    run_binary,
    run_paired,
    workload_samples,
)

RATE_RE = re.compile(
    r"^transfer\s+(.+?):\s+[0-9.]+\s+s\s+.*?([0-9.]+)\s+Mpixels/s",
    re.MULTILINE,
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_arguments(parser)
    parser.add_argument(
        "--min-ratio",
        type=float,
        default=0.95,
        help="required candidate/baseline ratio per workload (default: 0.95)",
    )
    parser.add_argument(
        "--no-gate", action="store_true", help="report only; do not enforce floors"
    )
    return parser.parse_args()


def run_once(binary: Path) -> dict[str, float]:
    output = run_binary(binary, ["--path", "transfers"])
    values = {
        match.group(1).strip(): float(match.group(2))
        for match in RATE_RE.finditer(output)
    }
    if not values:
        sys.stderr.write(output)
        raise SystemExit(f"could not find transfer rates in {binary} output")
    return values


def main() -> int:
    args = parse_args()

    def on_warmup(
        index: int, baseline: dict[str, float], candidate: dict[str, float]
    ) -> None:
        print(f"warmup {index + 1}: baseline {baseline} / candidate {candidate}")

    baseline_samples, candidate_samples = run_paired(
        args, run_once, on_warmup=on_warmup
    )
    baseline_rates = workload_samples(baseline_samples)
    candidate_rates = workload_samples(candidate_samples)

    failed = False
    for name in baseline_rates:
        if name not in candidate_rates:
            print(f"FAIL: missing workload {name}", file=sys.stderr)
            failed = True
            continue
        base = statistics.median(baseline_rates[name])
        cand = statistics.median(candidate_rates[name])
        ratio = cand / base if base > 0.0 else 0.0
        state = "PASS" if ratio >= args.min_ratio else "FAIL"
        if ratio < args.min_ratio:
            failed = True
        print(
            f"{name:>18}: base {base:8.1f}  cand {cand:8.1f}  ratio {ratio:.3f}x  "
            f"floor {args.min_ratio:.2f}x  {state}  "
            f"(base {min(baseline_rates[name]):.1f}-{max(baseline_rates[name]):.1f}, "
            f"cand {min(candidate_rates[name]):.1f}-{max(candidate_rates[name]):.1f})"
        )
    if not baseline_rates:
        print("FAIL: no transfer workloads sampled", file=sys.stderr)
        failed = True
    if failed:
        if args.no_gate:
            print("REPORT ONLY: one or more transfer workloads are below their floor")
            return 0
        print("FAIL: one or more transfer workloads missed its floor", file=sys.stderr)
        return 1
    print("PASS: all transfer workloads meet their floors")
    return 0


if __name__ == "__main__":
    sys.exit(main())
