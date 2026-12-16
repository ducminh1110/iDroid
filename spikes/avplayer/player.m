// SPDX-License-Identifier: GPL-3.0-or-later

// A launchd job of the booted test phone (see README.md). AVPlayer opens the
// MP4 and drives the clock. Read actual frames, including their display times.
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

#if PLAYER_MAIN10
#define OUTPUT_FORMAT kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
#else
#define OUTPUT_FORMAT kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
#endif

#if PLAYER_CRC32
#include <zlib.h>

// This sample has a single reader. The UV checksum belongs to the same locked frame.
static unsigned uv_crc;

static int inspect(CVPixelBufferRef image, unsigned* hash, int* range) {
  if (CVPixelBufferGetPixelFormatType(image) != OUTPUT_FORMAT || CVPixelBufferGetPlaneCount(image) != 2 ||
      CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return 0;
  const int bytes = OUTPUT_FORMAT == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1;
  size_t w = CVPixelBufferGetWidth(image), h = CVPixelBufferGetHeight(image);
  size_t row = w * bytes;
  unsigned checks[2] = {};
  int ok = w > 0 && w <= 4096 && h > 0 && h <= 4096;
  int lo = 1023, hi = 0;
  for (int p = 0; ok && p < 2; ++p) {
    size_t lines = h >> p;
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, p);
    const unsigned char* base = CVPixelBufferGetBaseAddressOfPlane(image, p);
    if (!base || stride < row || CVPixelBufferGetHeightOfPlane(image, p) < lines) {
      ok = 0;
      break;
    }
    if (stride == row) {
      checks[p] = crc32(0, base, lines * row);
    } else {
      for (size_t i = 0; i < lines; ++i)
        checks[p] = crc32(checks[p], base + i * stride, row);
    }
    if (!p) {
      // 仅抽样估计亮度范围，两个 CRC 均覆盖完整可见平面。
      for (size_t y = 0; y < h; y += 16) {
        for (size_t x = 0; x < w; x += 16) {
          const unsigned char* s = base + y * stride + x * bytes;
          int v = bytes == 2 ? (s[0] | (s[1] << 8)) >> 6 : s[0];
          if (v < lo) lo = v;
          if (v > hi) hi = v;
        }
      }
    }
  }
  *range = hi - lo;
  *hash = checks[0];
  uv_crc = checks[1];
  return !CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly) && ok;
}
#else
static int inspect(CVPixelBufferRef image, unsigned* hash, int* range) {
  if (CVPixelBufferGetPixelFormatType(image) != OUTPUT_FORMAT ||
      CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return 0;
  size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
  size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
  const unsigned char* base = CVPixelBufferGetBaseAddressOfPlane(image, 0);
  const int bytes = OUTPUT_FORMAT == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1;
  int ok = base && width && height && stride >= width * bytes;
  // 只取有效的亮度像素。行尾填充不属于画面，不参与哈希。
  unsigned value = 2166136261u;
  int lo = 1023, hi = 0;
  for (size_t y = 0; ok && y < height; ++y) {
    for (size_t x = 0; x < width; ++x) {
      const unsigned char* sample = base + y * stride + x * bytes;
      int v = sample[0];
      value = (value ^ v) * 16777619u;
      if (bytes == 2) {
        value = (value ^ sample[1]) * 16777619u;
        v = (v | (sample[1] << 8)) >> 6;
      }
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
  }
  *hash = value;
  *range = hi - lo;
  return !CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly) && ok;
}
#endif

static int play(AVPlayer* player, AVPlayerItem* item, AVPlayerItemVideoOutput* output) {
  double first = -1, last = -1, limit = CFAbsoluteTimeGetCurrent() + 45;
  unsigned frames = 0, changes = 0, prev = 0;
  [player play];
  while (CFAbsoluteTimeGetCurrent() < limit) {
    @autoreleasepool {
      // Leave time to hash two bytes per pixel even at UHD.
      if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.002, 0) == kCFRunLoopRunFinished) usleep(2000);
      if (item.status == AVPlayerItemStatusFailed || player.status == AVPlayerStatusFailed) return 1;
      if (item.status != AVPlayerItemStatusReadyToPlay) continue;
      CMTime now = player.currentTime, when;
      double pos = CMTimeGetSeconds(now), duration = CMTimeGetSeconds(item.duration);
      if ([output hasNewPixelBufferForItemTime:now]) {
        CVPixelBufferRef image = [output copyPixelBufferForItemTime:now itemTimeForDisplay:&when];
        if (image) {
          unsigned hash;
          int range;
          int ok = inspect(image, &hash, &range);
          CFRelease(image);
          double pts = CMTimeGetSeconds(when);
          if (!ok || !isfinite(pts) || pts < last) return 1;
          if (!frames) first = pts;
          if (frames && hash != prev) ++changes;
          prev = hash;
          last = pts;
#if PLAYER_CRC32
          printf("frame=%u pos=%.4f pts=%.4f y=%08x range=%d format=%08x crc32uv=%08x\n",
                 ++frames, pos, pts, hash, range, (unsigned)OUTPUT_FORMAT, uv_crc);
#else
          printf("frame=%u pos=%.4f pts=%.4f y=%08x range=%d format=%08x\n",
                 ++frames, pos, pts, hash, range, (unsigned)OUTPUT_FORMAT);
#endif
        }
      }
      if (duration > 0 && pos >= duration - 0.05 && player.rate == 0) {
        if (frames < 6 || changes < 3 || first > 0.2 * duration || last < 0.8 * duration) return 1;
        printf("ok AVPlayer ended=1 frames=%u changes=%u first=%.4f last=%.4f backwards=0\n",
               frames, changes, first, last);
        return 0;
      }
    }
  }
  return 1;
}

int main(void) {
  @autoreleasepool {
    NSURL* url = [NSURL fileURLWithPath:@"/usr/local/film.mp4"];
    AVPlayerItem* item = [AVPlayerItem playerItemWithURL:url];
    NSDictionary* attrs = @{(NSString*)kCVPixelBufferPixelFormatTypeKey: @(OUTPUT_FORMAT)};
    AVPlayerItemVideoOutput* output = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:attrs];
    if (!item || !output) return 1;
    [item addOutput:output];
    AVPlayer* player = [AVPlayer playerWithPlayerItem:item];
    int result = !player || play(player, item, output);
    [player pause];
    [item removeOutput:output];
    [output release];
    if (result) printf("FAIL AVPlayer\n");
    return result;
  }
}
