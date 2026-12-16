# SPDX-License-Identifier: GPL-3.0-or-later

import errno
import io
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

from present import frames, report

SCRIPT = Path(__file__).with_name("present.py")
CAPTURE = ("10000000\n1 10000000 1\n2 20000000 2\n"
           "10000000\n2 20000000 2\n3 40000000 3\n4 9223372036854775807 4\n")


class PresentTest(unittest.TestCase):
    def test_overlap_repeats_and_long_gap(self):
        period, times = frames("""
            8333333
            0 0 0
            1 10000000 7000000
            2 18333333 7000000
            3 26666666 21000000
            4 9223372036854775807 22000000
            8333333
            3 26666666 21000000
            4 26666666 22000000
            0 35000000 31000000
            5 160000000 159000000
        """.splitlines())
        self.assertEqual(period, 8333333)
        self.assertEqual(times, [10000000, 26666666, 160000000])

    def test_incomplete_measurement(self):
        for text in ("8333333\n0 0 0", "8333333\n1 2 1\n8333333\n3 4 3",
                     "8333333\n1 2 1\n16666666\n1 2 1\n3 4 3",
                     "8333333\n1 2 1\n8333333\n0 0 0\n8333333\n3 4 3",
                     "1 2 1\n3 4 3", "0\n1 2 1\n3 4 3"):
            with self.assertRaises(ValueError):
                frames(text.splitlines())

    def test_long_run_with_empty_initial_window(self):
        lines = ["10000000", "0 0 0"]
        for start in range(0, 490, 40):
            lines.append("10000000")
            for i in range(start, min(start + 127, 501)):
                shown = (i + 1) * 10000000
                lines.append(f"{shown - 3} {shown} {shown - 1}")
        period, times = frames(lines)
        self.assertEqual(len(times), 501)
        out = io.StringIO()
        with redirect_stdout(out):
            report(period, times)
        self.assertIn("first to last 5.000 s, 100.00/s", out.getvalue())

    def test_long_stall_counts_towards_rate(self):
        out = io.StringIO()
        with redirect_stdout(out):
            report(10000000, [10000000, 20000000, 210000000])
        self.assertIn("0.200 s, 10.00/s", out.getvalue())
        self.assertIn("19x:1", out.getvalue())


class PresentCliTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.capture = Path(tmp.name) / "latency capture.txt"

    def run_cli(self, *args):
        return subprocess.run([sys.executable, str(SCRIPT), *map(str, args)],
                              capture_output=True, encoding="utf-8", timeout=10,
                              env=dict(os.environ, LC_ALL="C", PYTHONIOENCODING="utf-8"))

    def assert_error(self, result, status, *parts):
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertNotIn("Traceback", result.stderr)
        for part in parts:
            self.assertIn(part, result.stderr)

    def assert_file_error(self, path, *errnos):
        result = self.run_cli(path)
        self.assert_error(result, 1, repr(str(path)))
        self.assertIn(result.stderr.strip(),
                      [f"glass: {str(path)!r}: {os.strerror(code)}" for code in errnos])

    def test_usage(self):
        help_result = self.run_cli("--help")
        self.assertEqual(help_result.returncode, 0)
        self.assertIn("usage:", help_result.stdout)
        self.assertIn("FILE", help_result.stdout)
        self.assertEqual(help_result.stderr, "")
        self.assert_error(self.run_cli(), 2, "usage:", "FILE")
        self.capture.write_text(CAPTURE)
        self.assert_error(self.run_cli(self.capture, "extra"), 2, "unrecognized arguments: extra")

    def test_missing_file_and_directory(self):
        self.assert_file_error(self.capture, errno.ENOENT)
        # Opening a directory can yield EACCES rather than EISDIR on Windows.
        self.assert_file_error(self.capture.parent, errno.EISDIR, errno.EACCES)

    def test_unreadable_file(self):
        self.capture.write_text(CAPTURE)
        self.addCleanup(self.capture.chmod, 0o600)
        self.capture.chmod(0o000)
        if os.access(self.capture, os.R_OK):
            self.skipTest("this user can read files with mode 000")
        self.assert_file_error(self.capture, errno.EACCES)

    def test_invalid_rows(self):
        for capture, message in (
            ("10000000\n\n1 bad 1\n", "line 3: expected integer timings"),
            ("10000000\n\n1 2\n", "line 3: expected three timestamps"),
            ("\n1 2 3\n", "line 2: expected a display period"),
            ("10000000\n1 2 3\n16666666\n", "line 3: display period changed"),
            ("9223372036854775808\n", "line 1: display period must be a positive signed 64-bit integer"),
            ("9" * 400 + "\n1 2 1\n2 3 2\n", "line 1: display period must be a positive signed 64-bit integer"),
        ):
            with self.subTest(message=message):
                self.capture.write_text(capture)
                self.assert_error(self.run_cli(self.capture), 1, repr(str(self.capture)), message)

    def test_valid_capture(self):
        self.capture.write_text(CAPTURE)
        result = self.run_cli(self.capture)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, "")
        self.assertEqual(result.stdout, "glass: 3 frames, first to last 0.030 s, 66.67/s\n"
                         "gaps (ms): median 15.00, p95 20.00, p99 20.00, max 20.00\n"
                         "gaps in refreshes of 10.000 ms: 1x:1, 2x:1\n")


if __name__ == "__main__":
    unittest.main()
