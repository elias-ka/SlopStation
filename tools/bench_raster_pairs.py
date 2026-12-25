#!/usr/bin/env python3
"""Compare `slopstation_bench --path raster` throughput between two builds.

Alternates baseline and candidate runs so host frequency and background load
affect both sides. Reports the median Mpx/s per workload and checks the
specialization floors from platform/build-config.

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
    r"^raster\s+(.+?):\s+[0-9.]+\s+s\s+[0-9.]+\s+M(?:tris|rect)/s\s+([0-9.]+)\s+Mpx/s",
    re.MULTILINE,
)

# Workload name -> minimum candidate/baseline median ratio.
FLOORS = {
    "textured 4bpp": 1.10,
    "textured 8bpp": 1.10,
    "textured 16bpp": 1.04,
    "gouraud": 0.95,
    "solid rect": 0.95,
}


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_arguments(parser)
    parser.add_argument(
        "--no-gate", action="store_true", help="report only; do not enforce floors"
    )
    return parser.parse_args()


def run_once(binary: Path) -> dict[str, float]:
    output = run_binary(binary, ["--path", "raster"])
    values = {
        match.group(1).strip(): float(match.group(2))
        for match in RATE_RE.finditer(output)
    }
    if not values:
        sys.stderr.write(output)
        raise SystemExit(f"could not find raster rates in {binary} output")
    return values


def main() -> int:
    args = parse_args()

    def on_warmup(
        index: int, baseline: dict[str, float], candidate: dict[str, float]
    ) -> None:
        print(f"warmup {index + 1}: {baseline} / {candidate}")

    baseline_samples, candidate_samples = run_paired(
        args, run_once, on_warmup=on_warmup
    )
    baseline_rates = workload_samples(baseline_samples)
    candidate_rates = workload_samples(candidate_samples)

    failed = False
    for name in FLOORS:
        if name not in baseline_rates or name not in candidate_rates:
            print(f"FAIL: missing workload {name}", file=sys.stderr)
            failed = True
            continue
        base = statistics.median(baseline_rates[name])
        cand = statistics.median(candidate_rates[name])
        ratio = cand / base
        floor = FLOORS[name]
        state = "PASS" if ratio >= floor else "FAIL"
        if ratio < floor:
            failed = True
        print(
            f"{name:>14}: base {base:8.1f}  cand {cand:8.1f}  ratio {ratio:.3f}x  "
            f"floor {floor:.2f}x  {state}  "
            f"(base {min(baseline_rates[name]):.1f}-{max(baseline_rates[name]):.1f}, "
            f"cand {min(candidate_rates[name]):.1f}-{max(candidate_rates[name]):.1f})"
        )

    if failed:
        if args.no_gate:
            print("REPORT ONLY: one or more raster workloads are below their floor")
            return 0
        print("FAIL: one or more raster workloads missed its floor", file=sys.stderr)
        return 1
    print("PASS: all raster workloads meet their floors")
    return 0


if __name__ == "__main__":
    sys.exit(main())
