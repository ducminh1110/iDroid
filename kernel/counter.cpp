// SPDX-License-Identifier: GPL-3.0-or-later

#include "commpage.h"

#include <cerrno>
#include <ctime>

namespace idroid::commpage {
namespace {

uint64_t cntfrq() {
  uint64_t f;
#if defined(__aarch64__)
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
#else
  // The x86_64 counter is CLOCK_MONOTONIC in nanoseconds.
  f = 1000000000ull;
#endif
  return f;
}

uint64_t cntvct() {
  uint64_t v;
#if defined(__aarch64__)
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  v = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
  return v;
}

uint64_t clock_ns(clockid_t id) {
  struct timespec ts;
  clock_gettime(id, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t raw_ns() { return clock_ns(CLOCK_MONOTONIC_RAW); }

uint64_t suspend_offset_ns() {
  const uint64_t mono = clock_ns(CLOCK_MONOTONIC);
  const uint64_t boot = clock_ns(CLOCK_BOOTTIME);
  return boot > mono ? boot - mono : 0;
}

// The counter's ticks over 20 ms of CLOCK_MONOTONIC_RAW, each end read between two clock reads
// so a preemption there shows as a wide bracket, retried. On the Exynos 2100 CNTFRQ_EL0
// can read either zero or changing nonzero values while CNTVCT_EL0 runs steadily at 26 MHz.
// Check even a nonzero register once before forking. Keep its exact rate when within 0.2%.
uint64_t measure_frequency(uint64_t reported) {
  auto sample = [](uint64_t* ticks, uint64_t* ns) {
    for (int tries = 0;; ++tries) {
      const uint64_t before = raw_ns(), t = cntvct(), after = raw_ns();
      if (after - before < 20000 || tries == 20) {
        *ticks = t;
        *ns = before + (after - before) / 2;
        return;
      }
    }
  };
  for (int attempt = 0; attempt < 5; ++attempt) {
    const uint64_t s0 = suspend_offset_ns();
    uint64_t t0, n0, t1, n1;
    sample(&t0, &n0);
    struct timespec pause = {0, 20 * 1000 * 1000};
    while (nanosleep(&pause, &pause) != 0 && errno == EINTR) {}
    sample(&t1, &n1);
    const uint64_t s1 = suspend_offset_ns();
    // CLOCK_MONOTONIC_RAW stops across suspend while CNTVCT_EL0 can keep ticking;
    // retry if device suspend elapsed during the calibration window.
    if (s1 > s0 && s1 - s0 > 100000) continue;
    if (n1 <= n0 || t1 <= t0) return kFrequency;
    const uint64_t hz = static_cast<uint64_t>(static_cast<double>(t1 - t0) * 1e9 / static_cast<double>(n1 - n0));
    const uint64_t error = hz > reported ? hz - reported : reported - hz;
    if (reported && error <= hz / 500) return reported;
    // Recover common counter rates (19.2, 24, 25, 26 MHz) without sample jitter.
    const uint64_t rounded = (hz + 50000) / 100000 * 100000;
    return rounded ? rounded : kFrequency;
  }
  return reported ? reported : kFrequency;
}

}  // namespace

uint64_t reported_frequency() {
  static const uint64_t rate = cntfrq();
  return rate;
}

uint64_t host_frequency() {
  static const uint64_t rate = measure_frequency(reported_frequency());
  return rate;
}

}  // namespace idroid::commpage
