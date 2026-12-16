// SPDX-License-Identifier: GPL-3.0-or-later

// MapleDroid-Next 40ae255 (bywanfeng, cherry-picked from c439f53).
// Replay a panel stream with every short read size, including splits
// inside the longer device motion packets and at the reader buffer edge.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "../../kernel/panel_reader.h"

using namespace idroid::hostlink;

int main() {
  std::vector<uint8_t> stream;
  std::vector<size_t> sizes;
  for (int i = 0; i < 16; ++i) {
    for (uint32_t magic : {0x4d544449u, 0x43544449u, 0x4e534449u, 0x4d444449u, 0x50544449u}) {
      size_t pos = stream.size();
      sizes.push_back(magic == 0x4d444449u ? 48 : 20);
      stream.resize(pos + sizes.back());
      memcpy(stream.data() + pos, &magic, 4);
      for (size_t j = pos + 4; j < stream.size(); ++j) stream[j] = static_cast<uint8_t>(j);
    }
  }
  for (size_t chunk = 1; chunk <= 513; ++chunk) {
    PanelReader reader;
    size_t sent = 0, seen = 0;
    bool interrupt = true;
    auto read = [&](uint8_t* dst, size_t cap) -> int {
      interrupt = !interrupt;
      if (!interrupt) {
        errno = EINTR;
        return -1;
      }
      size_t n = std::min({chunk, cap, stream.size() - sent});
      memcpy(dst, stream.data() + sent, n);
      sent += n;
      return static_cast<int>(n);
    };
    for (size_t size : sizes) {
      const uint8_t* pkt = reader.next(read);
      if (!pkt || memcmp(pkt, stream.data() + seen, size)) return 1;
      seen += size;
    }
    if (reader.next(read)) return 1;
  }
  // A single receive holds a timestamp, touch and sensor, then a
  // truncated motion record. No extra read until all three are delivered.
  for (int tail = 0; tail < 48; ++tail) {
    PanelReader reader;
    int calls = 0;
    auto read = [&](uint8_t* dst, size_t cap) {
      if (++calls > 1 || cap < 60u + tail) return 0;
      memcpy(dst, stream.data(), 60 + tail);
      return 60 + tail;
    };
    for (int i = 0; i < 3; ++i)
      if (!reader.next(read) || calls != 1) return 1;
    if (reader.next(read) || calls != 2) return 1;
  }
  puts("panelreadtest: all ok");
  return 0;
}
