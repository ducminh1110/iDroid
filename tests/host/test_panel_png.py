# SPDX-License-Identifier: GPL-3.0-or-later
"""Decode panel screenshots offline, without a device or a PNG dependency."""

import random
import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from panel import write_png


class PanelPngTest(unittest.TestCase):
    def check_png(self, width, height, rgba):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "shot.png"
            write_png(path, width, height, rgba)
            png = path.read_bytes()

        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        offset = 8
        tags = []
        stream = zlib.decompressobj()
        rows = bytearray()
        while offset < len(png):
            length, tag = struct.unpack_from(">I4s", png, offset)
            end = offset + 8 + length
            self.assertLessEqual(end + 4, len(png))
            data = png[offset + 8:end]
            crc, = struct.unpack_from(">I", png, end)
            self.assertEqual(crc, zlib.crc32(tag + data))
            if tag == b"IHDR":
                self.assertEqual(struct.unpack(">IIBBBBB", data), (width, height, 8, 6, 0, 0, 0))
            if tag == b"IDAT":
                rows.extend(stream.decompress(data))
            if tag == b"IEND":
                self.assertEqual(data, b"")
            tags.append(tag)
            offset = end + 4

        count = len(tags) - 2
        self.assertGreaterEqual(count, 1)
        self.assertEqual(tags, [b"IHDR"] + [b"IDAT"] * count + [b"IEND"])
        rows.extend(stream.flush())
        self.assertTrue(stream.eof)
        self.assertEqual(stream.unused_data, b"")
        self.assertEqual(stream.unconsumed_tail, b"")
        stride = width * 4
        expected = b"".join(b"\0" + rgba[y:y + stride] for y in range(0, len(rgba), stride))
        self.assertEqual(rows, expected)
        return count

    def test_tiny_rgba(self):
        self.check_png(2, 2, bytes(range(16)))

    def test_noisy_frame_uses_multiple_idat_chunks(self):
        width, height = 128, 577
        rgba = random.Random(521).randbytes(width * height * 4)
        self.assertGreater(self.check_png(width, height, rgba), 1)


if __name__ == "__main__":
    unittest.main()
