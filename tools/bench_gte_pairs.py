#!/usr/bin/env python3
"""Compare `slopstation_bench --path gte` throughput between two builds.

Alternates baseline and candidate runs so host frequency and background load
affect both sides. Reports the median Mcommands/s per workload and the
candidate/baseline ratio.

Stdlib only.
"""

from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys
from pathlib import Path

RATE_RE = re.compile(
    r"^gte\s+(.+?):\s+[0-9.]+\s+s\s+([0-9.]+)\s+Mcommands/s",
    re.MULTILINE,
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument(
        "--pairs", type=int, default=5, help="counted alternating pairs (default: 5)"
    )
    parser.add_argument(
        "--warmup", type=int, default=1, help="uncounted warmup pairs (default: 1)"
    )
    return parser.parse_args()


def run_once(binary: Path) -> dict[str, float]:
    result = subprocess.run(
        [str(binary), "--path", "gte"], text=True, capture_output=True
    )
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} exited with {result.returncode}")
    values = {
        match.group(1).strip(): float(match.group(2))
        for match in RATE_RE.finditer(result.stdout)
    }
    if not values:
        sys.stderr.write(result.stdout)
        raise SystemExit(f"could not find GTE rates in {binary} output")
    return values


def main() -> int:
    args = parse_args()
    for path in (args.baseline, args.candidate):
        if not path.exists():
            raise SystemExit(f"missing path: {path}")
    if args.pairs < 5:
        print(
            "warning: the spec floor calls for at least five counted pairs",
            file=sys.stderr,
        )

    for index in range(args.warmup):
        baseline = run_once(args.baseline)
        candidate = run_once(args.candidate)
        print(
            f"warmup {index + 1}: baseline {baseline['game mix']:.1f} / candidate {candidate['game mix']:.1f} Mcommands/s (game mix)"
        )

    baseline_rates: dict[str, list[float]] = {}
    candidate_rates: dict[str, list[float]] = {}
    for index in range(args.pairs):
        if index % 2 == 0:
            baseline = run_once(args.baseline)
            candidate = run_once(args.candidate)
        else:
            candidate = run_once(args.candidate)
            baseline = run_once(args.baseline)
        for name, value in baseline.items():
            baseline_rates.setdefault(name, []).append(value)
        for name, value in candidate.items():
            candidate_rates.setdefault(name, []).append(value)

    for name in baseline_rates:
        if name not in candidate_rates:
            continue
        base = statistics.median(baseline_rates[name])
        cand = statistics.median(candidate_rates[name])
        ratio = cand / base
        print(
            f"{name:>12}: base {base:8.1f}  cand {cand:8.1f}  ratio {ratio:.3f}x  "
            f"(base {min(baseline_rates[name]):.1f}-{max(baseline_rates[name]):.1f}, "
            f"cand {min(candidate_rates[name]):.1f}-{max(candidate_rates[name]):.1f})"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
