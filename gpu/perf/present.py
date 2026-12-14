#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure a panel layer from successive dumpsys SurfaceFlinger --latency outputs."""

import math
import statistics
import sys
from collections import Counter


def frames(lines):
    """Keep the first presentation of each ready buffer and one frame per refresh."""
    period = None
    windows = []
    first = {}
    for line in lines:
        if not line.strip():
            continue
        fields = list(map(int, line.split()))
        if len(fields) == 1:
            if fields[0] <= 0 or (period and fields[0] != period):
                raise ValueError("invalid or changing display period")
            period = fields[0]
            windows.append(set())
            continue
        if period is None or len(fields) != 3:
            raise ValueError("expected a period and triples of request, present and ready times")
        if not all(0 < t < (1 << 63) - 1 for t in fields):
            continue  # empty slot or unsignalled fence
        _, shown, ready = fields
        windows[-1].add(shown)
        first[ready] = min(shown, first.get(ready, shown))
    previous = None
    for current in windows:
        if previous and previous.isdisjoint(current):
            raise ValueError("non-overlapping windows, frames may have been lost")
        previous = current
    times = sorted(set(first.values()))
    if len(times) < 2:
        raise ValueError("fewer than two frames")
    return period, times


def report(period, times):
    gaps = sorted(b - a for a, b in zip(times, times[1:]))
    span = (times[-1] - times[0]) / 1e9
    bins = Counter(max(1, round(gap / period)) for gap in gaps)
    print(f"glass: {len(times)} frames, first to last {span:.3f} s, {len(gaps) / span:.2f}/s")
    p95, p99 = (gaps[math.ceil(p * len(gaps)) - 1] for p in (0.95, 0.99))
    print(f"gaps (ms): median {statistics.median(gaps) / 1e6:.2f}, p95 {p95 / 1e6:.2f}, "
          f"p99 {p99 / 1e6:.2f}, max {gaps[-1] / 1e6:.2f}")
    print(f"gaps in refreshes of {period / 1e6:.3f} ms:",
          ", ".join(f"{k}x:{v}" for k, v in sorted(bins.items())))


if __name__ == "__main__":
    try:
        with open(sys.argv[1]) as f:
            report(*frames(f))
    except ValueError as error:
        sys.exit(f"glass: {error}")
