#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare one PLAYER_CRC32 log with the six-second HEVC clip in README.md."""

import argparse
from fractions import Fraction
import json
from pathlib import Path
import re
import subprocess
import sys
import zlib


FPS, COUNT = 24, 144
FORMATS = {"yuv420p": ("34323076", "nv12", 1), "yuv420p10le": ("78343230", "p010le", 2)}
FRAME = re.compile(r"frame=(\d+) pos=(\d+\.\d{4}) pts=(\d+\.\d{4}) y=([0-9a-f]{8}) "
                   r"range=(\d+) format=([0-9a-f]{8}) crc32uv=([0-9a-f]{8})")


def probe(movie):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=codec_name,codec_tag_string,time_base,duration_ts:"
        "frame=pts,width,height,pix_fmt,color_range", "-of", "json", movie]))
    stream, = info["streams"]
    frames = info["frames"]
    tick = Fraction(stream["time_base"])
    if (stream["codec_name"] != "hevc" or stream["codec_tag_string"] != "hvc1"
            or stream["duration_ts"] * tick != 6 or len(frames) != COUNT
            or any(frame["pts"] * tick * FPS != i for i, frame in enumerate(frames))):
        raise ValueError("expected 144 hvc1 frames at 24 fps starting at PTS 0")
    layouts = {(f["width"], f["height"], f["pix_fmt"], f.get("color_range")) for f in frames}
    if len(layouts) != 1:
        raise ValueError("video layout changed during playback")
    w, h, fmt, levels = layouts.pop()
    if (not (0 < w <= 4096 and 0 < h <= 4096) or (w | h) & 1
            or levels != "tv" or fmt not in FORMATS):
        raise ValueError("expected even dimensions and limited-range 8- or 10-bit 4:2:0")
    return w, h, *FORMATS[fmt]


def parse(log, fourcc):
    lines = log.read_text(encoding="utf-8-sig").splitlines()
    if not 7 <= len(lines) <= COUNT + 1:
        raise ValueError("expected 6 to 144 frame lines and one AVPlayer summary")
    # 按显示 PTS 定位参考帧。轮询可漏帧，不能用日志序号或 B 帧的解码顺序代替。
    times = {f"{i / FPS:.4f}": i for i in range(COUNT)}
    samples = {}
    last, changes, previous = -1, 0, None
    for n, line in enumerate(lines[:-1], 1):
        match = FRAME.fullmatch(line)
        if not match:
            raise ValueError(f"line {n}: expected a PLAYER_CRC32 frame")
        number, pos, pts, y, spread, fmt, uv = match.groups()
        i = times.get(pts, -1)
        if int(number) != n or i <= last or float(pos) > 6 or fmt != fourcc:
            raise ValueError(f"line {n}: invalid frame number, time or pixel format")
        samples[i] = y, uv, int(spread)
        if previous is not None and previous != y:
            changes += 1
        last, previous = i, y
    first = next(iter(samples))
    summary = (f"ok AVPlayer ended=1 frames={len(samples)} changes={changes} "
               f"first={first / FPS:.4f} last={last / FPS:.4f} backwards=0")
    if lines[-1] != summary or changes < 3 or first > COUNT * 0.2 or last < COUNT * 0.8:
        raise ValueError("invalid AVPlayer summary or insufficient playback coverage")
    return samples


def compare(movie, samples, w, h, pix, size):
    cmd = ["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-noautorotate", "-i", movie,
           "-map", "0:v:0", "-fps_mode", "passthrough", "-pix_fmt", pix, "-f", "rawvideo", "-"]
    length = w * h * size
    frame = memoryview(bytearray(length + length // 2))
    y, uv = frame[:length], frame[length:]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as decoder:
        for i in range(COUNT):
            if decoder.stdout.readinto(frame) != len(frame):
                raise ValueError(f"short FFmpeg frame at PTS {i / FPS:.4f}")
            if i not in samples:
                continue
            # 与 player.m 的 16×16 采样间隔一致。两个 CRC 仍覆盖各自完整的可见平面。
            levels = [int.from_bytes(y[j:j + size], "little") >> (6 if size == 2 else 0)
                      for row in range(0, h, 16)
                      for j in range(row * w * size, (row + 1) * w * size, 16 * size)]
            expected = f"{zlib.crc32(y):08x}", f"{zlib.crc32(uv):08x}", max(levels) - min(levels)
            if samples[i] != expected:
                decoder.kill()
                raise ValueError(f"PTS {i / FPS:.4f} (Y, UV, range): got {samples[i]}, expected {expected}")
        if decoder.stdout.read(1) or decoder.wait():
            raise ValueError("unexpected FFmpeg frame count or decoder failure")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("movie", type=Path)
    parser.add_argument("log", type=Path)
    parser.add_argument("--complete", action="store_true", help="require all 144 frames")
    args = parser.parse_args()
    movie = args.movie.resolve(strict=True)
    w, h, fourcc, pix, size = probe(movie)
    samples = parse(args.log, fourcc)
    compare(movie, samples, w, h, pix, size)
    print(f"{w}x{h} {pix} matched={len(samples)}/{COUNT} unsampled={COUNT - len(samples)}")
    if args.complete and len(samples) != COUNT:
        raise ValueError("incomplete frame coverage")


if __name__ == "__main__":
    try:
        main()
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"FAIL {error}")
