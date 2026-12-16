// SPDX-License-Identifier: GPL-3.0-or-later

// The panel link's input reader, from MapleDroid-Next 40ae255 (bywanfeng, cherry-picked from
// c439f53). One reader per connection: take whatever is already queued, but never wait for
// another packet once this one is complete. A timestamp, a touch and a sensor sample written
// together used to take three recv calls; now one read delivers all of them.
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>

namespace idroid::hostlink {

constexpr uint32_t kDeviceMotionMagic = 0x4d444449;  // 'IDDM'

// One reader per connection. Take whatever is already queued, but never
// wait for another packet once this one is complete. See hostlink.h.
class PanelReader {
 public:
  template <typename Read>
  const uint8_t* next(Read read) {
    for (;;) {
      if (end_ - start_ >= 20) {
        const uint8_t* packet = data_ + start_;
        uint32_t magic;
        memcpy(&magic, packet, sizeof magic);
        const size_t size = magic == kDeviceMotionMagic ? 48 : 20;
        if (end_ - start_ >= size) {
          start_ += size;
          return packet;
        }
      }
      if (start_) {
        end_ -= start_;
        if (end_) memmove(data_, data_ + start_, end_);
        start_ = 0;
      }
      auto n = read(data_ + end_, sizeof data_ - end_);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return nullptr;
      end_ += static_cast<size_t>(n);
    }
  }

 private:
  uint8_t data_[512];
  size_t start_ = 0, end_ = 0;
};

}  // namespace idroid::hostlink
