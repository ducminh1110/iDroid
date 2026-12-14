# SPDX-License-Identifier: GPL-3.0-or-later

import io
import unittest
from contextlib import redirect_stdout

from present import frames, report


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


if __name__ == "__main__":
    unittest.main()
