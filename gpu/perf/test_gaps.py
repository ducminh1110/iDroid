# SPDX-License-Identifier: GPL-3.0-or-later

import io
import unittest
from contextlib import redirect_stdout

from gaps import report
from present import frames, presentations


class GapTest(unittest.TestCase):
    def test_windows_and_ambiguous_refresh(self):
        rows = """10000000
            1 10000000 8000000
            2 20000000 8000000
            3 30000000 28000000
            4 80000000 72000000
            10000000
            3 30000000 28000000
            4 80000000 72000000
            5 80000000 73000000
            6 140000000 141000000
            7 9223372036854775807 150000000
        """.splitlines()
        period, pairs = presentations(rows)
        self.assertEqual(pairs, [(10000000, 8000000), (30000000, 28000000),
                                 (80000000, None), (140000000, None)])
        self.assertEqual(frames(rows), (period, [t for t, _ in pairs]))
        out = io.StringIO()
        with redirect_stdout(out):
            report(pairs, 50)
        self.assertIn("ready to present: 2/4 frames", out.getvalue())
        self.assertIn("gaps >= 50 ms: 2/3", out.getvalue())
        self.assertEqual(out.getvalue().count("unknown"), 2)

    def test_longest_first_and_limit(self):
        # Non-zero origin and six qualifying gaps, one exactly on the threshold.
        pairs = [(1_000_000_000, None)]
        for ms, wait in ((50, 11), (60, 15), (90, 35), (80, 10), (70, 30), (100, 20), (49, 12)):
            shown = pairs[-1][0] + ms * 1_000_000
            pairs.append((shown, shown - wait * 1_000_000))
        out = io.StringIO()
        with redirect_stdout(out):
            report(pairs, 50)
        lines = out.getvalue().splitlines()
        self.assertIn("median 15.00 ms, p95 35.00 ms", lines[0])
        self.assertIn("6/7", lines[1])
        self.assertEqual(len(lines), 7)
        self.assertIn("+350.00 to +450.00 ms: gap 100.00 ms", lines[2])
        self.assertIn("next buffer ready to present 20.00 ms, presented at 1450000000 ns", lines[2])
        self.assertIn("gap 90.00 ms, next buffer ready to present 35.00 ms", lines[3])
        self.assertIn("gap 60.00 ms", lines[-1])

    def test_no_wait_samples_or_long_gaps(self):
        out = io.StringIO()
        with redirect_stdout(out):
            report([(1, None), (2, None)], 50)
        self.assertIn("0/2 frames", out.getvalue())
        self.assertIn("0/1", out.getvalue())


if __name__ == "__main__":
    unittest.main()
