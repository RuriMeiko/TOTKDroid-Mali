#!/usr/bin/env python3
"""Measure native frame cadence and simulation speed from a live TOTK input recording."""
import argparse
import math
import re
from pathlib import Path


def measure(log, trace, first, last):
    if "[input] replay started at frame " in log:
        raise ValueError("Replay can override the world step. Use a live input recording.")
    starts = re.findall(r"\[input\] recording started at frame (\d+)", log)
    if len(starts) != 1:
        raise ValueError("The log must contain the start of exactly one live input recording.")
    start = int(starts[0])
    if not start <= first < last:
        raise ValueError(f"The frame window must start at or after recorded frame {start} and span two presents.")
    header, *rows = trace.splitlines()
    if not header.startswith("# totk_input v2") or "world_step_seconds" not in header:
        raise ValueError("Use a v2 live input recording with a world_step_seconds column.")
    samples = rows[first - start:last - start + 1]
    if len(samples) != last - first + 1:
        raise ValueError("The requested window extends beyond the recording.")
    elapsed = []
    steps = []
    for row in samples:
        fields = row.split()
        if len(fields) != 7:
            raise ValueError("Incomplete record in the selected frame window.")
        elapsed.append(int(fields[0]))
        steps.append(float(fields[-1]))
    intervals = [b - a for a, b in zip(elapsed, elapsed[1:])]
    seconds = (elapsed[-1] - elapsed[0]) / 1000
    if seconds <= 0 or min(intervals) < 0:
        raise ValueError("The recorded clock must advance through the frame window.")
    if any(not math.isfinite(step) or step < 0 for step in steps[1:]):
        raise ValueError("Invalid world step in the frame window.")
    ordered = sorted(intervals)
    percentiles = [ordered[math.ceil(len(ordered) * q) - 1] for q in (0.50, 0.95, 0.99)]
    return len(intervals) / seconds, sum(steps[1:]) / seconds, percentiles


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="totkrecomp.log from the same launch")
    parser.add_argument("trace", type=Path, help="file written by LARECOMP_INPUT_RECORD")
    parser.add_argument("first", type=int, help="first present, inclusive")
    parser.add_argument("last", type=int, help="last present, inclusive")
    args = parser.parse_args()
    try:
        fps, ratio, (p50, p95, p99) = measure(args.log.read_text(), args.trace.read_text(), args.first, args.last)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    print(f"{args.last - args.first} intervals, {fps:.2f} FPS, {ratio:.4f} simulated seconds per real second")
    print(f"Frame intervals (ms): P50 {p50}, P95 {p95}, P99 {p99}")
