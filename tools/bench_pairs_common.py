#!/usr/bin/env python3
"""Shared alternating baseline/candidate harness for benchmark pair scripts."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path
from typing import Callable, Iterable, TypeVar

T = TypeVar("T")
RunOnce = Callable[[Path], T]
Hook = Callable[[int, T, T], None]
SUBPROCESS_TIMEOUT_SEC = 600


def add_common_arguments(
    parser: argparse.ArgumentParser,
    *,
    pairs_help: str = "counted alternating pairs (default: 5)",
    warmup_help: str = "uncounted warmup pairs (default: 1)",
) -> None:
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--candidate", required=True, type=Path)
    parser.add_argument("--pairs", type=int, default=5, help=pairs_help)
    parser.add_argument("--warmup", type=int, default=1, help=warmup_help)


def run_binary(binary: Path, command: list[str]) -> str:
    try:
        result = subprocess.run(
            [str(binary), *command],
            text=True,
            capture_output=True,
            timeout=SUBPROCESS_TIMEOUT_SEC,
        )
    except subprocess.TimeoutExpired as exc:
        if exc.stdout:
            sys.stderr.write(
                exc.stdout
                if isinstance(exc.stdout, str)
                else exc.stdout.decode(errors="replace")
            )
        if exc.stderr:
            sys.stderr.write(
                exc.stderr
                if isinstance(exc.stderr, str)
                else exc.stderr.decode(errors="replace")
            )
        raise SystemExit(
            f"{binary} timed out after {SUBPROCESS_TIMEOUT_SEC}s"
        ) from None
    if result.returncode != 0:
        sys.stderr.write(result.stdout)
        sys.stderr.write(result.stderr)
        raise SystemExit(f"{binary} exited with {result.returncode}")
    return result.stdout


def run_paired(
    args: argparse.Namespace,
    run_once: RunOnce[T],
    *,
    on_warmup: Hook[T] | None = None,
    on_pair: Hook[T] | None = None,
    extra_paths: Iterable[Path] = (),
) -> tuple[list[T], list[T]]:
    if args.pairs <= 0:
        raise SystemExit("--pairs must be positive")
    if args.warmup < 0:
        raise SystemExit("--warmup must be non-negative")
    for path in (args.baseline, args.candidate, *extra_paths):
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
        if on_warmup is not None:
            on_warmup(index, baseline, candidate)

    baseline_samples: list[T] = []
    candidate_samples: list[T] = []
    for index in range(args.pairs):
        if index % 2 == 0:
            baseline = run_once(args.baseline)
            candidate = run_once(args.candidate)
        else:
            candidate = run_once(args.candidate)
            baseline = run_once(args.baseline)
        baseline_samples.append(baseline)
        candidate_samples.append(candidate)
        if on_pair is not None:
            on_pair(index, baseline, candidate)
    return baseline_samples, candidate_samples


def workload_samples(samples: Iterable[dict[str, float]]) -> dict[str, list[float]]:
    rates: dict[str, list[float]] = {}
    for sample in samples:
        for name, value in sample.items():
            rates.setdefault(name, []).append(value)
    return rates
