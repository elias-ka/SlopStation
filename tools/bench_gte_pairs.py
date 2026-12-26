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
import sys
from pathlib import Path

from bench_pairs_common import (
    add_common_arguments,
    run_binary,
    run_paired,
    workload_samples,
)

RATE_RE = re.compile(
    r"^gte\s+(.+?):\s+[0-9.]+\s+s\s+([0-9.]+)\s+Mcommands/s",
    re.MULTILINE,
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_arguments(parser)
    return parser.parse_args()


def run_once(binary: Path) -> dict[str, float]:
    output = run_binary(binary, ["--path", "gte"])
    values = {
        match.group(1).strip(): float(match.group(2))
        for match in RATE_RE.finditer(output)
    }
    if not values:
        sys.stderr.write(output)
        raise SystemExit(f"could not find GTE rates in {binary} output")
    if "game mix" not in values:
        sys.stderr.write(output)
        raise SystemExit(f"could not find GTE game mix in {binary} output")
    return values


def main() -> int:
    args = parse_args()

    def on_warmup(
        index: int, baseline: dict[str, float], candidate: dict[str, float]
    ) -> None:
        print(
            f"warmup {index + 1}: baseline {baseline['game mix']:.1f} / candidate {candidate['game mix']:.1f} Mcommands/s (game mix)"
        )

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
        ratio = cand / base
        print(
            f"{name:>12}: base {base:8.1f}  cand {cand:8.1f}  ratio {ratio:.3f}x  "
            f"(base {min(baseline_rates[name]):.1f}-{max(baseline_rates[name]):.1f}, "
            f"cand {min(candidate_rates[name]):.1f}-{max(candidate_rates[name]):.1f})"
        )
    if not baseline_rates:
        print("FAIL: no GTE workloads sampled", file=sys.stderr)
        failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
