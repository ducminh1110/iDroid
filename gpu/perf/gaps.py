#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Locate long presentation gaps in a panel layer's SurfaceFlinger --latency snapshots."""

import argparse
import math
import statistics
import sys

from present import presentations


def report(pairs, min_ms):
    waits = sorted(shown - ready for shown, ready in pairs if ready is not None)
    print(f"ready to present: {len(waits)}/{len(pairs)} frames", end="")
    if waits:
        p95 = waits[math.ceil(0.95 * len(waits)) - 1]
        print(f", median {statistics.median(waits) / 1e6:.2f} ms, p95 {p95 / 1e6:.2f} ms", end="")
    print()
    gaps = [(end - start, start, end, ready) for (start, _), (end, ready) in zip(pairs, pairs[1:])
            if end - start >= min_ms * 1_000_000]
    print(f"gaps >= {min_ms} ms: {len(gaps)}/{len(pairs) - 1} (including idle time)")
    origin = pairs[0][0]
    for gap, start, end, ready in sorted(gaps, key=lambda row: -row[0])[:5]:
        wait = "unknown" if ready is None else f"{(end - ready) / 1e6:.2f} ms"
        print(f"  +{(start - origin) / 1e6:.2f} to +{(end - origin) / 1e6:.2f} ms: "
              f"gap {gap / 1e6:.2f} ms, next buffer ready to present {wait}, presented at {end} ns")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("latency", help="latency.txt from drag.sh")
    parser.add_argument("--min-ms", type=int, default=50, help="minimum gap in milliseconds (default 50)")
    args = parser.parse_args()
    if args.min_ms < 1:
        parser.error("--min-ms must be positive")
    try:
        with open(args.latency) as f:
            _, pairs = presentations(f)
    except (OSError, ValueError) as error:
        sys.exit(f"gaps: {error}")
    report(pairs, args.min_ms)


if __name__ == "__main__":
    main()
