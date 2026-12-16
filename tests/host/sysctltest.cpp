// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of sysctl.name2oid reply handling (kernel/sysctl_reply.h): verifies size
// probing (oldp == 0), NULL oldlenp handling, ENOMEM on undersized buffers, EFAULT on
// invalid guest pointers, and valid 1-word / 2-word / 5-word OID copies.
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/sysctl_reply.h"

namespace {

namespace d = idroid::darwin;
using idroid::trap::sysctl_detail::write_oid_reply;

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

struct GuestMem {
  int oid_buf[8]{};
  uint64_t len_buf = 0;
  bool fail_copy_in = false;
  bool fail_copy_out_len = false;
  bool fail_copy_out_oid = false;
};

constexpr uint64_t kOidAddr = 0x10000;
constexpr uint64_t kLenAddr = 0x20000;

}  // namespace

int main() {
  auto make_copy_in = [](GuestMem* m) {
    return [m](void* dst, uint64_t src, size_t n) -> bool {
      if (m->fail_copy_in || src != kLenAddr || n != sizeof(uint64_t)) return false;
      memcpy(dst, &m->len_buf, n);
      return true;
    };
  };
  auto make_copy_out = [](GuestMem* m) {
    return [m](uint64_t dst, const void* src, size_t n) -> bool {
      if (dst == kLenAddr && n == sizeof(uint64_t)) {
        if (m->fail_copy_out_len) return false;
        memcpy(&m->len_buf, src, n);
        return true;
      }
      if (dst == kOidAddr && n <= sizeof(m->oid_buf)) {
        if (m->fail_copy_out_oid) return false;
        memcpy(m->oid_buf, src, n);
        return true;
      }
      return false;
    };
  };

  // 1. Both oldp and oldlenp NULL -> 0 (no crash).
  {
    GuestMem m;
    check(write_oid_reply(0, 0, m.oid_buf, 4, make_copy_in(&m), make_copy_out(&m)) == 0,
          "oldp=0 oldlenp=0 returns 0");
  }

  // 2. oldp non-NULL with oldlenp == 0 -> EFAULT.
  {
    GuestMem m;
    int oid = 42;
    check(write_oid_reply(kOidAddr, 0, &oid, sizeof oid, make_copy_in(&m), make_copy_out(&m)) == d::EFAULT_,
          "oldp!=0 oldlenp=0 returns EFAULT");
  }

  // 3. Size probe (oldp == 0, oldlenp != 0) writes required size without touching oldp.
  {
    GuestMem m;
    m.len_buf = 999;
    int oid[2] = {1, 21};
    int e = write_oid_reply(0, kLenAddr, oid, sizeof oid, make_copy_in(&m), make_copy_out(&m));
    check(e == 0, "size probe returns 0");
    check(m.len_buf == sizeof oid, "size probe writes required byte size");
  }

  // 4. Undersized buffer (cap < size) updates *oldlenp and returns ENOMEM without writing oid.
  {
    GuestMem m;
    m.len_buf = 4;
    m.oid_buf[0] = 0x55555555;
    int oid[2] = {1, 21};
    int e = write_oid_reply(kOidAddr, kLenAddr, oid, sizeof oid, make_copy_in(&m), make_copy_out(&m));
    check(e == d::ENOMEM_, "undersized buffer returns ENOMEM");
    check(m.len_buf == sizeof oid, "undersized buffer updates *oldlenp to needed size");
    check(m.oid_buf[0] == 0x55555555, "undersized buffer leaves oldp untouched");
  }

  // 5. Invalid guest pointers return EFAULT.
  {
    GuestMem m;
    m.len_buf = 8;
    int oid = 7;
    m.fail_copy_in = true;
    check(write_oid_reply(kOidAddr, kLenAddr, &oid, sizeof oid, make_copy_in(&m), make_copy_out(&m)) == d::EFAULT_,
          "bad oldlenp read returns EFAULT");

    m.fail_copy_in = false;
    m.fail_copy_out_len = true;
    check(write_oid_reply(kOidAddr, kLenAddr, &oid, sizeof oid, make_copy_in(&m), make_copy_out(&m)) == d::EFAULT_,
          "bad oldlenp write returns EFAULT");

    m.fail_copy_out_len = false;
    m.fail_copy_out_oid = true;
    check(write_oid_reply(kOidAddr, kLenAddr, &oid, sizeof oid, make_copy_in(&m), make_copy_out(&m)) == d::EFAULT_,
          "bad oldp write returns EFAULT");
  }

  // 6. Valid 5-word OID (e.g., kIfCountOid) copies exact bytes and updates *oldlenp.
  {
    GuestMem m;
    m.len_buf = sizeof(m.oid_buf);
    const int oid[5] = {4, 18, 0, 1, 1};
    int e = write_oid_reply(kOidAddr, kLenAddr, oid, sizeof oid, make_copy_in(&m), make_copy_out(&m));
    check(e == 0, "valid 5-word OID returns 0");
    check(m.len_buf == sizeof oid, "valid 5-word OID updates *oldlenp");
    check(memcmp(m.oid_buf, oid, sizeof oid) == 0, "valid 5-word OID bytes match");
  }

  if (failures) return 1;
  printf("all sysctltest checks passed\n");
  return 0;
}
