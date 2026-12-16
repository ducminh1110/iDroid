#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""按 AVC 输入包索引校验 Android 的 NV12 CRC32。省略日志时输出参考值。"""

import argparse
import json
from pathlib import Path
import re
import subprocess as sp
import zlib

ROW = re.compile(r"\btag=(\d+)\s+y=([0-9a-f]{8})\s+uv=([0-9a-f]{8})\b", re.I)


def probe(movie, entries):
    return json.loads(sp.check_output(["ffprobe", "-v", "error", "-select_streams", "v:0",
                                      "-show_entries", entries, "-of", "json", movie]))


def reference(movie):
    packets = probe(movie, "packet=pos,pts")["packets"]
    info = probe(movie, "stream=codec_name,width,height:frame=pkt_pos,pts,width,height,pix_fmt,color_range")
    stream, = info["streams"]
    w, h = stream["width"], stream["height"]
    if stream["codec_name"] != "h264" or (w | h) & 1 or min(w, h) <= 0:
        raise ValueError("expected AVC with even dimensions")
    # B 帧使输出次序不同于解码次序。按 MP4 中包的文件偏移配对，并交叉核对 PTS。
    by_pos = {p["pos"]: i for i, p in enumerate(packets, 1)}
    frames = info["frames"]
    tags = [by_pos[f["pkt_pos"]] for f in frames]
    if not packets or len(by_pos) != len(packets) or sorted(tags) != list(range(1, len(packets) + 1)):
        raise ValueError("expected exactly one decoded frame per video packet")
    for f, tag in zip(frames, tags):
        if f["pts"] != packets[tag - 1]["pts"]:
            raise ValueError(f"inconsistent packet PTS at tag={tag}")
        # order.mp4 未标色阶，按普通 yuv420p 的视频范围原值处理，不做强度缩放。
        if (f["width"], f["height"], f["pix_fmt"]) != (w, h, "yuv420p") or f.get(
                "color_range", "unknown") not in ("tv", "unknown"):
            raise ValueError("expected fixed 8-bit limited-range 4:2:0")
    cmd = ["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-noautorotate", "-i", movie,
           "-map", "0:v:0", "-fps_mode", "passthrough", "-pix_fmt", "nv12", "-f", "rawvideo", "-"]
    y_size = w * h
    frame = memoryview(bytearray(y_size * 3 // 2))
    expected = {}
    with sp.Popen(cmd, stdout=sp.PIPE) as decoder:
        for tag in tags:
            if decoder.stdout.readinto(frame) != len(frame):
                raise ValueError(f"short FFmpeg frame for tag={tag}")
            expected[tag] = zlib.crc32(frame[:y_size]), zlib.crc32(frame[y_size:])
        if decoder.stdout.read(1) or decoder.wait():
            raise ValueError("FFmpeg frame count mismatch or decoder error")
    return expected


def row(tag, pair):
    return f"tag={tag} y={pair[0]:08x} uv={pair[1]:08x}"


def verify(expected, lines, ordered=False):
    seen = set()
    displaced = 0
    for line in lines:
        m = ROW.search(line)
        if not m:
            continue
        tag = int(m[1])
        if tag in seen or tag not in expected:
            raise ValueError(f"duplicate or unexpected tag={tag}")
        if tag != len(seen) + 1:
            displaced += 1
            if ordered:
                raise ValueError(f"expected tag={len(seen) + 1}, got tag={tag}")
        seen.add(tag)
        if (int(m[2], 16), int(m[3], 16)) != expected[tag]:
            raise ValueError(f"expected {row(tag, expected[tag])}, got {m[0]}")
    missing = expected.keys() - seen
    if missing:
        raise ValueError(f"missing {len(missing)} frames, first missing tag={min(missing)}")
    return displaced


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("movie", type=Path)
    parser.add_argument("log", nargs="?", type=Path)
    parser.add_argument("--ordered", action="store_true", help="另要求日志按输入包顺序逐帧返回")
    args = parser.parse_args()
    try:
        expected = reference(args.movie.resolve(strict=True))
        if args.log is None:
            for tag in sorted(expected):
                print(row(tag, expected[tag]))
            return
        with args.log.open(encoding="utf-8-sig") as lines:
            displaced = verify(expected, lines, args.ordered)
        print(f"OK NV12 Y+UV matched={len(expected)}/{len(expected)} displaced={displaced}")
    except (ValueError, KeyError, OSError, sp.CalledProcessError) as e:
        parser.exit(1, f"FAIL: {e}\n")


if __name__ == "__main__":
    main()
