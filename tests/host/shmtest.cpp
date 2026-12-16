// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of shm::alloc, shm::alloc_raw, and punched-hole large-block reuse.
//   scripts/test-host.sh
#include <sys/mman.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/shm.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static bool all_zero(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (p[i] != 0) return false;
  return true;
}

static size_t count_resident_pages(void* addr, size_t len) {
  std::vector<unsigned char> vec((len + 4095) / 4096, 0);
  if (mincore(addr, len, vec.data()) != 0) return static_cast<size_t>(-1);
  size_t resident = 0;
  for (unsigned char v : vec)
    if (v & 1) ++resident;
  return resident;
}

static void check_tail_non_resident(const void* p, size_t n, const char* what) {
  if (sysconf(_SC_PAGESIZE) != 4096) return;
  uintptr_t page1 = (reinterpret_cast<uintptr_t>(p) + 4095) & ~uintptr_t{4095};
  uintptr_t end_aligned = (reinterpret_cast<uintptr_t>(p) + n + 4095) & ~uintptr_t{4095};
  size_t tail_len = static_cast<size_t>(end_aligned - page1);
  check(tail_len == n, "punched tail length covers final partial page");
  check(count_resident_pages(reinterpret_cast<void*>(page1), tail_len) == 0, what);
}

int main() {
  shm::init();

  // 1. Small/medium reused blocks zero all requested bytes after dirty free (via alloc & alloc_raw).
  for (size_t n : {size_t{1}, size_t{17}, size_t{4096}, size_t{65536}, size_t{524288}}) {
    uint8_t* p1 = static_cast<uint8_t*>(shm::alloc(n));
    check(p1 != nullptr && all_zero(p1, n), "small fresh alloc is zero");
    memset(p1, 0xA5, n);
    shm::free(p1);

    uint8_t* p2 = static_cast<uint8_t*>(shm::alloc(n));
    check(p2 == p1 && all_zero(p2, n), "small reused alloc is zeroed");
    shm::free(p2);

    uint8_t* p3 = static_cast<uint8_t*>(shm::alloc_raw(n));
    check(p3 == p1, "small alloc_raw reuses free list slot");
    memset(p3, 0x5A, n);
    shm::free(p3);

    uint8_t* p4 = static_cast<uint8_t*>(shm::alloc(n));
    check(p4 == p1 && all_zero(p4, n), "small alloc after alloc_raw+free is zeroed");
    shm::free(p4);
  }

  // 2. Large (>1 MiB) reused block keeps punched zero holes instead of re-faulting every page.
  constexpr size_t kBig = 2 * 1024 * 1024;
  uint8_t* b1 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b1 != nullptr, "large fresh alloc succeeds");
  b1[0] = 0xA5;
  b1[4080] = 0xA5;
  b1[kBig / 2] = 0xA5;
  b1[kBig - 1] = 0xA5;
  shm::free(b1);

  uint8_t* b2 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b2 == b1, "large reused alloc pops same block");
  check_tail_non_resident(b2, kBig, "large reused alloc leaves punched pages non-resident");
  check(b2[0] == 0 && b2[4079] == 0 && b2[4080] == 0 && b2[kBig / 2] == 0 && b2[kBig - 1] == 0,
        "large reused alloc reads zero across head page and punched holes");
  shm::free(b2);

  // 3. alloc_raw on large block followed by alloc still yields clean zeroed memory.
  uint8_t* b3 = static_cast<uint8_t*>(shm::alloc_raw(kBig));
  check(b3 == b1, "large alloc_raw reuses block");
  b3[0] = 0x3C;
  b3[4080] = 0x3C;
  b3[kBig / 2] = 0x3C;
  b3[kBig - 1] = 0x3C;
  check(b3[0] == 0x3C && b3[kBig / 2] == 0x3C && b3[kBig - 1] == 0x3C,
        "large alloc_raw accepts writes");
  shm::free(b3);

  uint8_t* b4 = static_cast<uint8_t*>(shm::alloc(kBig));
  check(b4 == b1, "large alloc after alloc_raw reuses block");
  check_tail_non_resident(b4, kBig, "large alloc after alloc_raw preserves zero-hole residency");
  check(all_zero(b4, kBig), "large alloc after alloc_raw+free is zero across full 2 MiB");
  shm::free(b4);

  if (failures) {
    fprintf(stderr, "shmtest: %d failed\n", failures);
    return 1;
  }
  printf("shmtest: all ok\n");
  return 0;
}
