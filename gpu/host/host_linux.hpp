// SPDX-License-Identifier: GPL-3.0-or-later

// What gpu-host has in place of display_out.hpp on a Linux host (the Docker
// image), where there is neither an app to show the panel's pictures as the buffers they were
// drawn in (AImageReader, AHardwareBuffer, the display link) nor a performance hint session
// (APerformanceHint).
//
// Without a display gpu-host is what it is for an Android build started without --display:
// Host::present answers kIOReturnUnsupported, so ikernel takes the picture the caller's way, from
// the surface's own memory, and sends it down the panel link. The GPU draws into that memory in
// place (--surface-ram), so the picture holds what the GPU drew.
#pragma once
#include <stdint.h>

#include <string>

class DisplayOut {
 public:
  explicit DisplayOut(void (*)(const char* fmt, ...)) {}
  // Never starts: there is nothing to show the pictures in, so the host runs with no display.
  bool start(uint32_t, uint32_t, const std::string&) { return false; }
  uint32_t width() const { return 0; }
  uint32_t height() const { return 0; }
  bool showing() { return false; }
  void note_presented() {}
  void hide() {}
};
