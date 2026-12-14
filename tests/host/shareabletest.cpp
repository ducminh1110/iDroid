// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for vm::make_shareable and vm::share_at on sparse anonymous mappings:
// verifies populated pages preserve their contents and share future writes across aliases,
// untouched pages remain unpopulated sparse holes when /proc/self/pagemap is available, and
// concurrent same-source remaps do not lose populated data after the first thread replaces
// the source VMA with a shared memfd whose PTEs are not yet faulted in.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../../kernel/identity.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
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

namespace identity {
bool mac() { return false; }
}  // namespace identity

namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
void forget_region(uint64_t, uint64_t) {}
void on_unmap(uint64_t, uint64_t) {}
void on_protect(uint64_t, uint64_t, int) {}
void reset_local() {}
}  // namespace memobj

}  // namespace idroid

using namespace idroid;

static int g_fails = 0;
static void check(bool ok, const char* what) {
  printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

static bool has_pagemap(void* page_va, size_t hpage) {
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) return false;
  uint64_t entry = 0;
  const off_t off = static_cast<off_t>((reinterpret_cast<uintptr_t>(page_va) / hpage) * sizeof(uint64_t));
  const bool ok = pread(pm, &entry, sizeof entry, off) == static_cast<ssize_t>(sizeof entry);
  close(pm);
  return ok;
}

static size_t count_resident(void* p, size_t len, size_t hpage) {
  std::vector<unsigned char> vec(len / hpage, 0);
  if (mincore(p, len, vec.data()) != 0) return len / hpage;
  size_t n = 0;
  for (unsigned char v : vec)
    if (v & 1u) ++n;
  return n;
}

int main() {
  printf("shareabletest:\n");
  constexpr uint64_t kLen = 32ull << 20;  // 32 MiB sparse anonymous region
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const size_t hpage = hpage_raw > 0 ? static_cast<size_t>(hpage_raw) : 4096u;

  void* src_p = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* dst_p = mmap(nullptr, kLen, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  check(src_p != MAP_FAILED && dst_p != MAP_FAILED, "reserve 32 MiB source and destination ranges");
  if (src_p == MAP_FAILED || dst_p == MAP_FAILED) return 1;

#ifdef MADV_NOHUGEPAGE
  (void)madvise(src_p, kLen, MADV_NOHUGEPAGE);
#endif

  const uint64_t src = reinterpret_cast<uint64_t>(src_p);
  const uint64_t dst = reinterpret_cast<uint64_t>(dst_p);

  // Touch only 3 scattered pages out of 32 MiB.
  auto* b_src = static_cast<volatile uint8_t*>(src_p);
  b_src[0] = 0x5A;
  b_src[16 * vm::kPage + 123] = 0xC3;
  b_src[kLen - 7] = 0xE7;

  const bool pm_ok = has_pagemap(src_p, hpage);
  const size_t before_res = count_resident(src_p, kLen, hpage);

  check(vm::make_shareable(src, kLen, PROT_READ | PROT_WRITE), "make_shareable succeeds on 32 MiB sparse mapping");
  check(vm::share_at(src, kLen, dst), "share_at remaps shared memfd to alias");

  if (pm_ok) {
    const size_t after_res = count_resident(src_p, kLen, hpage);
    // Allow generous headroom above initial touched footprint while rejecting full 32 MiB population.
    check(after_res <= before_res + 64 && after_res < (kLen / hpage) / 4,
          "untouched holes stay sparse after make_shareable");
  }

  auto* b_dst = static_cast<volatile uint8_t*>(dst_p);
  check(b_dst[0] == 0x5A && b_dst[16 * vm::kPage + 123] == 0xC3 && b_dst[kLen - 7] == 0xE7 &&
            b_dst[8 * vm::kPage] == 0,
        "populated bytes and untouched zero holes match in alias");

  // Writes to both populated pages and previously untouched sparse holes propagate both ways.
  b_src[16 * vm::kPage + 123] = 0x19;
  b_dst[64 * vm::kPage + 9] = 0x8D;
  check(b_dst[16 * vm::kPage + 123] == 0x19 && b_src[64 * vm::kPage + 9] == 0x8D,
        "writes to populated and sparse pages are shared across both mappings");

  munmap(dst_p, kLen);
  munmap(src_p, kLen);

  // Concurrent same-source remaps: 4 threads simultaneously call make_shareable + share_at on the
  // same private anonymous range (simulating threads that classified the mapping before taking
  // g_share_lock). Even though the winning make_shareable replaces the source with a freshly
  // mapped shared memfd whose PTEs are not yet faulted in, losing threads must reuse the shared
  // mapping without wiping its contents.
  {
    constexpr int kThreads = 4;
    constexpr int kRounds = 40;
    constexpr uint64_t kRaceLen = 8 * vm::kPage;
    bool race_ok = true;

    for (int round = 0; round < kRounds && race_ok; ++round) {
      void* rsrc_p = mmap(nullptr, kRaceLen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      void* aliases[kThreads] = {};
      for (int t = 0; t < kThreads; ++t)
        aliases[t] = mmap(nullptr, kRaceLen, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (rsrc_p == MAP_FAILED) {
        race_ok = false;
        break;
      }
      auto* rs = static_cast<volatile uint8_t*>(rsrc_p);
      rs[0] = 0xA1;
      rs[3 * vm::kPage + 17] = 0xB2;
      rs[7 * vm::kPage + 99] = 0xC4;

      struct Arg {
        pthread_barrier_t* bar;
        uint64_t src;
        uint64_t dst;
        uint64_t len;
        std::atomic<int>* bad;
      };
      pthread_barrier_t bar;
      pthread_barrier_init(&bar, nullptr, kThreads);
      std::atomic<int> bad{0};
      pthread_t th[kThreads];
      Arg args[kThreads];
      for (int t = 0; t < kThreads; ++t) {
        args[t] = {&bar, reinterpret_cast<uint64_t>(rsrc_p), reinterpret_cast<uint64_t>(aliases[t]), kRaceLen, &bad};
        pthread_create(
            &th[t], nullptr,
            +[](void* p) -> void* {
              auto* a = static_cast<Arg*>(p);
              pthread_barrier_wait(a->bar);
              if (!vm::make_shareable(a->src, a->len, PROT_READ | PROT_WRITE) ||
                  !vm::share_at(a->src, a->len, a->dst)) {
                a->bad->fetch_add(1);
              }
              return nullptr;
            },
            &args[t]);
      }
      for (int t = 0; t < kThreads; ++t) pthread_join(th[t], nullptr);
      pthread_barrier_destroy(&bar);

      if (bad.load() != 0 || rs[0] != 0xA1 || rs[3 * vm::kPage + 17] != 0xB2 || rs[7 * vm::kPage + 99] != 0xC4)
        race_ok = false;

      // Verify all 4 aliases share the exact same underlying memfd (a write to source reaches all 4).
      rs[5 * vm::kPage + 5] = 0x77;
      for (int t = 0; t < kThreads && race_ok; ++t) {
        auto* ad = static_cast<volatile uint8_t*>(aliases[t]);
        if (ad[0] != 0xA1 || ad[3 * vm::kPage + 17] != 0xB2 || ad[7 * vm::kPage + 99] != 0xC4 ||
            ad[5 * vm::kPage + 5] != 0x77)
          race_ok = false;
      }

      for (int t = 0; t < kThreads; ++t)
        if (aliases[t] != MAP_FAILED) munmap(aliases[t], kRaceLen);
      munmap(rsrc_p, kRaceLen);
    }
    check(race_ok, "concurrent make_shareable preserves bytes and shared backing");
  }

  printf("shareabletest: %s\n", g_fails ? "FAILED" : "all ok");
  return g_fails ? 1 : 0;
}
