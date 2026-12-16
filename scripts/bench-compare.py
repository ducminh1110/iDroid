#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

"""Compares two builds of ikernel by the guest's timings of its basic operations
(tests/guest/bench.c), on this machine (arm64 Linux, as IDROID_TARGET=local).

  scripts/bench-compare.py [--rounds N] [--limit PERCENT] [--summary FILE] ROOT BASE HEAD

ROOT is a root with /usr/local/bin/bench in it (scripts/run.sh puts it there), BASE and HEAD
the two ikernels. The two are run in turn, N times each (BASE HEAD HEAD BASE ..., so neither
always follows the other), since a machine shared with others is not as fast one minute as
the next: a stored number from another day says little, the other build a second later a
lot. An operation counts as slower when HEAD's median and HEAD's fastest run are both more
than PERCENT above BASE's: the median alone moves with the machine's load, the fastest run
alone with one lucky run. PERCENT must be finite and non-negative, and timings finite and
positive. Exit status 1 on a regression or an invalid run; the table goes to standard output
and, as Markdown, to FILE (a workflow's $GITHUB_STEP_SUMMARY).
"""
import argparse
from decimal import Decimal
import math
import os
import re
import subprocess
import sys
import tempfile

LINE = re.compile(r"^(\S.*?)\s+(-?[0-9]+(?:\.[0-9]+)?|[+-]?(?i:inf(?:inity)?|nan)) ms$")


def run(ikernel, root, scratch, expect=None):
    """One run's timings by operation. A run that did not end well, or without exactly one
    timing for each operation of `expect` (and for no other), ends the comparison: what is
    missing from one side would be left out of it."""
    p = subprocess.run(
        [ikernel, "--root", root, "--scratch", scratch, "--panel-port", "0", "/usr/local/bin/bench"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=300)
    lines = p.stdout.splitlines()

    def stop(why):
        sys.exit(f"bench-compare.py: {ikernel}: {why}:\n{p.stdout[-2000:]}")

    if p.returncode != 0:
        stop(f"exit status {p.returncode}")
    if "done" not in lines:
        stop("the run did not finish")
    times = {}
    for m in filter(None, map(LINE.match, lines)):
        if m.group(1) in times:
            stop(f"two timings of {m.group(1)!r}")
        ms = float(m.group(2))
        if not math.isfinite(ms) or ms <= 0:
            stop(f"timing for {m.group(1)!r} must be finite and positive")
        times[m.group(1)] = Decimal(m.group(2))
    if not times:
        stop("no timings")
    if expect is not None and set(times) != set(expect):
        stop(f"timings of {sorted(times)}, not of {sorted(expect)}")
    return times


def summarize(name, samples):
    ordered = sorted(samples)
    n = len(ordered)
    middle = ordered[(n - 1) // 2:n // 2 + 1]
    # Keep rejecting a non-finite median sum, including overflow on even rounds.
    if not math.isfinite(sum(map(float, middle))):
        sys.exit(f"bench-compare.py: median for {name!r} is not finite")
    return sum(middle) / len(middle), ordered[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=10)
    ap.add_argument("--limit", type=float, default=15.0)
    ap.add_argument("--summary")
    ap.add_argument("root")
    ap.add_argument("base")
    ap.add_argument("head")
    a = ap.parse_args()
    if a.rounds < 1:
        ap.error("--rounds: at least 1")
    if not math.isfinite(a.limit) or a.limit < 0:
        ap.error("--limit: must be finite and non-negative")
    root = os.path.realpath(a.root)
    builds = {"base": os.path.realpath(a.base), "head": os.path.realpath(a.head)}
    with tempfile.TemporaryDirectory(prefix="idroid-bench-") as scratch:
        # The first run is not counted: the files are read once, for both, and it says which
        # operations every run has to time.
        names = list(run(builds["base"], root, scratch))
        times = {which: {n: [] for n in names} for which in builds}
        for i in range(a.rounds):
            for which in (("base", "head") if i % 2 == 0 else ("head", "base")):
                for name, ms in run(builds[which], root, scratch, names).items():
                    times[which][name].append(ms)

    # 保留 bench 打印的十进制时间，避免恰好达到阈值时被浮点误差判为超限。
    limit = Decimal(str(a.limit))
    rows, slower = [], []
    for name in names:
        base, head = times["base"][name], times["head"][name]
        assert len(base) == len(head) == a.rounds
        bm, bl = summarize(name, base)
        hm, hl = summarize(name, head)
        dm = (hm - bm) * 100 / bm
        dl = (hl - bl) * 100 / bl
        bad = dm > limit and dl > limit
        if bad:
            slower.append(name)
        rows.append((name, bm, hm, dm, bl, hl, dl, "slower" if bad else ""))

    head = ("operation", "base median", "head median", "change", "base fastest", "head fastest", "change", "")
    cells = [head] + [(n, f"{bm:.2f} ms", f"{hm:.2f} ms", f"{dm:+.1f}%", f"{bl:.2f} ms", f"{hl:.2f} ms", f"{dl:+.1f}%", v)
                      for n, bm, hm, dm, bl, hl, dl, v in rows]
    widths = [max(len(r[i]) for r in cells) for i in range(len(head))]
    for r in cells:
        print("  ".join(c.ljust(w) for c, w in zip(r, widths)).rstrip())
    verdict = (f"slower by more than {a.limit:g}%: {', '.join(slower)}" if slower
               else f"nothing slower by more than {a.limit:g}%")
    print(f"{a.rounds} runs of each; {verdict}")
    if a.summary:
        with open(a.summary, "a") as f:
            f.write("### ikernel: basic operations, base against head\n\n")
            f.write("| " + " | ".join(head) + " |\n|" + " --- |" * len(head) + "\n")
            for r in cells[1:]:
                f.write("| " + " | ".join(r) + " |\n")
            f.write(f"\n{a.rounds} runs of each, in turn. {verdict[0].upper() + verdict[1:]}.\n")
    return 1 if slower else 0


if __name__ == "__main__":
    sys.exit(main())
