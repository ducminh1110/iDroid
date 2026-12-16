// SPDX-License-Identifier: GPL-3.0-or-later

// kernel/sensors.cpp: the location fix kept in the shared arena. Invalid fixes are dropped;
// a fix made before the one kept (providers deliver out of order) does not replace it; the
// age is counted from when Android made the fix (CLOCK_BOOTTIME), a fix from the future
// counting as made now.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <unistd.h>

#include "../../kernel/sensors.h"
#include "../../kernel/shm.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  printf("%s: %s\n", msg, cond ? "ok" : "FAILED");
  if (!cond) ++failures;
}

static int64_t boottime_ns() {
  timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

static sensors::Report report(double latitude, int64_t at) {
  sensors::Report r{};
  r.fix.latitude = latitude;
  r.fix.longitude = 121.0;
  r.fix.horizontal_accuracy = 10;
  r.fix.vertical_accuracy = -1;
  r.fix.speed = -1;
  r.fix.course = -1;
  r.boottime_ns = at;
  return r;
}

int main() {
  shm::init();
  sensors::init();
  sensors::Fix f;
  uint32_t generation = 0;
  int64_t age = 0;
  check(!sensors::location(&f, &generation, &age), "no fix before the first");

  sensors::Report bad = report(91, boottime_ns());
  sensors::report_location(bad);
  check(!sensors::location(&f, &generation, &age), "a latitude past 90 is dropped");

  const int64_t now = boottime_ns();
  sensors::report_location(report(10, now - 30 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 1 && f.latitude == 10,
        "the first fix is kept");
  check(age >= 30000 && age < 40000, "its age counts from when Android made it");

  sensors::report_location(report(20, now - 10 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "a newer fix replaces it");

  sensors::report_location(report(30, now - 20 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "an older fix delivered later does not");

  sensors::report_location(report(40, boottime_ns() + 3600 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 3 && f.latitude == 40 && age < 5000,
        "a fix from the future counts as made now");

  // wait_location times out cleanly when generation has not advanced.
  sensors::Fix wf{};
  uint32_t wgen = 0;
  int64_t wage = 0;
  check(!sensors::wait_location(3, 20, &wf, &wgen, &wage),
        "wait_location returns false on timeout without new fix");

  // wait_location wakes immediately via futex when a fresh fix arrives (well before timeout).
  const int64_t wait_start_ns = boottime_ns();
  std::thread poster([] {
    usleep(30000);
    sensors::report_location(report(31.2304, boottime_ns()));
  });
  bool woke = sensors::wait_location(3, 1500, &wf, &wgen, &wage);
  const int64_t elapsed_ms = (boottime_ns() - wait_start_ns) / 1000000;
  poster.join();
  check(woke && wgen == 4 && wf.latitude > 31.23 && wf.latitude < 31.24 && elapsed_ms < 500,
        "wait_location wakes via futex on fresh report before timeout");

  if (failures) {
    printf("%d failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
