# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the benchmark gate with synthetic timing output, without ikernel."""

import contextlib
import io
from pathlib import Path
import runpy
import shlex
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

BENCH = Path(__file__).resolve().parents[2] / "scripts/bench-compare.py"


class BenchCompare(unittest.TestCase):
    def compare(self, *args, base="10.00", head="20.00"):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, timing in (("base", base), ("head", head)):
                stub = root / name
                line = shlex.quote(f"probe {timing} ms")
                stub.write_text(f"#!/bin/sh\nprintf '%s\\n' {line} done\n")
                stub.chmod(0o755)
            return subprocess.run(
                [sys.executable, BENCH, "--rounds", "1", *args,
                 root, root / "base", root / "head"],
                capture_output=True, text=True, timeout=10)

    def test_invalid_thresholds(self):
        for limit in ("nan", "inf", "-inf", "1e999", "-1"):
            with self.subTest(limit=limit):
                result = self.compare(f"--limit={limit}")
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("--limit: must be finite and non-negative", result.stderr)
                self.assertEqual(result.stdout, "")

    def test_invalid_timings(self):
        for side in ("base", "head"):
            for timing in ("0.00", "-0.00", "-1.25", "nan", "inf", "9" * 400):
                with self.subTest(side=side, timing=timing):
                    result = self.compare(**{side: timing})
                    self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                    self.assertIn("timing for 'probe' must be finite and positive", result.stderr)
                    self.assertEqual(result.stdout, "")

    def test_median_overflow(self):
        large = "15" + "0" * 307
        result = self.compare("--rounds", "2", base=large, head=large)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("median for 'probe' is not finite", result.stderr)

    def test_valid_cli_verdict(self):
        result = self.compare("--limit=0")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("slower by more than 0%: probe", result.stdout)
        result = self.compare("--limit=100")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("nothing slower by more than 100%", result.stdout)

    def test_strict_threshold(self):
        for head, expected in (("115.68", 0), ("115.69", 0), ("115.70", 1)):
            with self.subTest(head=head):
                result = self.compare(base="100.60", head=head)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)
                verdict = "slower by more than 15%: probe" if expected else "nothing slower by more than 15%"
                self.assertIn(verdict, result.stdout)
        result = self.compare("--limit=10", base="100.00", head="110.00")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_even_median_at_limit(self):
        main = runpy.run_path(str(BENCH))["main"]
        # Warm-up, base, head, head, base. The fastest run regresses by more
        # than 15%, but the medians are exactly 100.60 ms and 115.69 ms.
        samples = ("1.00", "100.00", "115.01", "116.37", "101.20")
        runs = [subprocess.CompletedProcess([], 0, f"probe {ms} ms\ndone\n") for ms in samples]
        with mock.patch.object(sys, "argv", [str(BENCH), "--rounds", "2", "root", "base", "head"]), \
                mock.patch("subprocess.run", side_effect=runs), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(), 0)

    def test_median_and_fastest_must_both_regress(self):
        main = runpy.run_path(str(BENCH))["main"]
        times = {
            "base": iter(((10, 10, 10), (10, 10, 1), (10, 10, 10), (10, 10, 10))),
            "head": iter(((20, 9, 5), (20, 12, 9), (20, 12, 9))),
        }
        calls = []

        def benchmark(argv, **_kwargs):
            which = Path(argv[0]).name
            calls.append(which)
            labels = ("both", "median only", "fastest only")
            timings = [f"{label} {ms} ms" for label, ms in zip(labels, next(times[which]))]
            return subprocess.CompletedProcess(argv, 0, "\n".join(timings + ["done", ""]))

        output = io.StringIO()
        with mock.patch.object(sys, "argv", [str(BENCH), "--rounds", "3", "root", "base", "head"]), \
                mock.patch("subprocess.run", side_effect=benchmark), contextlib.redirect_stdout(output):
            self.assertEqual(main(), 1)
        self.assertEqual(calls, ["base", "base", "head", "head", "base", "base", "head"])
        self.assertTrue(output.getvalue().endswith("3 runs of each; slower by more than 15%: both\n"))


if __name__ == "__main__":
    unittest.main()
