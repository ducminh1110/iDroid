// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the PACGA stubs (kernel/pacga.h). A core without FEAT_PAuth traps on each
// PACGA; ikernel rewrites a trapping site to a B into a stub that calls a SipHash routine.
// The stub must give Xd the same keyed code as the SIGILL handler (pacga::code), with the
// key ikernel holds, and leave every other register, the flags, the stack pointer and the
// caller's red zone as they were.
//
// The test runs the code it emits (arm64 only: scripts/test-host.sh runs it on the device).
// A harness emitted beside the stub loads x0-x30 (but x18) and NZCV from a table, runs the
// rewritten site and stores them all back, with SP and the 128 bytes below it.
//   scripts/test-host.sh
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>

#include "../../kernel/pacga.h"

using namespace idroid;

static int failures;

static void expect(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  }
}

// PACGA Xd, Xn, Xm|SP
static uint32_t pacga_insn(uint32_t d, uint32_t n, uint32_t m) { return 0x9ac03000u | m << 16 | n << 5 | d; }

// SipHash-2-4's own test vector: the 16 bytes 00..0f with the key 00..0f.
static void known_answer() {
  const uint64_t key[2] = {0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull};
  expect(pacga::code(key, 0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull) == 0x3f2acc7f00000000ull,
         "SipHash-2-4 test vector (16 bytes)");
  printf("ok known answer\n");
}

#if defined(__aarch64__)
// ---- the harness's instructions ----------------------------------------------------------
static uint32_t stp(uint32_t t, uint32_t t2, uint32_t n, int off) {
  return 0xa9000000u | (static_cast<uint32_t>(off / 8) & 0x7f) << 15 | t2 << 10 | n << 5 | t;
}
static uint32_t ldp(uint32_t t, uint32_t t2, uint32_t n, int off) { return stp(t, t2, n, off) | 1u << 22; }
static uint32_t str(uint32_t t, uint32_t n, uint32_t off) { return 0xf9000000u | (off / 8) << 10 | n << 5 | t; }
static uint32_t ldr(uint32_t t, uint32_t n, uint32_t off) { return str(t, n, off) | 1u << 22; }

// The table the harness reads and writes, in 64-bit words.
enum : int { kSpAfter = 31, kNzcv = 32, kSpAtSite = 33, kRedZone = 40, kCanary = 56, kTable = 64 };
constexpr uint32_t kFrame = 128;  // x19-x30, the table's address, two words of scratch

// The registers the harness loads: all of x1-x30 but x18 (the platform's), then x0.
static void load_or_store(uint32_t* w, size_t& n, bool store, uint32_t first) {
  for (uint32_t r = first; r <= 30; ++r) {
    if (r == 18) continue;
    if (r + 1 <= 30 && r + 1 != 18) {
      w[n++] = store ? stp(r, r + 1, 0, 8 * r) : ldp(r, r + 1, 0, 8 * r);
      ++r;
    } else {
      w[n++] = store ? str(r, 0, 8 * r) : ldr(r, 0, 8 * r);
    }
  }
}

// Emits `void run(uint64_t* table)` at w: returns the index of its PACGA site.
static size_t emit_harness(uint32_t* w, size_t& n, uint32_t site_insn) {
  w[n++] = 0xd10003ffu | kFrame << 10;  // sub sp, sp, #kFrame
  for (uint32_t r = 19; r <= 29; r += 2) w[n++] = stp(r, r + 1, 31, 8 * (r - 19));
  w[n++] = str(0, 31, 96);
  w[n++] = 0x910003e1u;                  // mov x1, sp
  w[n++] = str(1, 0, 8 * kSpAtSite);
  // The red zone below SP gets the canary.
  w[n++] = ldr(1, 0, 8 * kCanary);
  for (int off = -16; off >= -128; off -= 16) w[n++] = stp(1, 1, 31, off);
  w[n++] = ldr(1, 0, 8 * kNzcv);
  w[n++] = 0xd51b4201u;                  // msr nzcv, x1
  load_or_store(w, n, false, 1);
  w[n++] = ldr(0, 0, 0);
  const size_t site = n;
  w[n++] = site_insn;
  // Back: x0 and x1 to the scratch above the table's address, then everything to the table.
  w[n++] = stp(0, 1, 31, 112);
  w[n++] = ldr(0, 31, 96);
  load_or_store(w, n, true, 2);
  w[n++] = ldp(2, 3, 31, 112);
  w[n++] = stp(2, 3, 0, 0);
  w[n++] = 0x910003e2u;                  // mov x2, sp
  w[n++] = str(2, 0, 8 * kSpAfter);
  w[n++] = 0xd53b4202u;                  // mrs x2, nzcv
  w[n++] = str(2, 0, 8 * kNzcv);
  for (int i = 0; i < 8; ++i) {
    w[n++] = ldp(2, 3, 31, -16 * (i + 1));
    w[n++] = stp(2, 3, 0, 8 * (kRedZone + 2 * i));
  }
  for (uint32_t r = 19; r <= 29; r += 2) w[n++] = ldp(r, r + 1, 31, 8 * (r - 19));
  w[n++] = 0x910003ffu | kFrame << 10;  // add sp, sp, #kFrame
  w[n++] = 0xd65f03c0u;                  // ret
  return site;
}

// The code: the routine at 0, the stub at kStubAt, the harness at kHarnessAt.
constexpr size_t kCodeBytes = 0x4000, kStubAt = 0x1000, kHarnessAt = 0x2000;
static uint8_t* g_code;
static uint64_t g_key[2];

static bool writable(bool on) {
  if (mprotect(g_code, kCodeBytes, on ? PROT_READ | PROT_WRITE : PROT_READ | PROT_EXEC) != 0) {
    perror("mprotect");
    return false;
  }
  if (!on) __builtin___clear_cache(reinterpret_cast<char*>(g_code), reinterpret_cast<char*>(g_code + kCodeBytes));
  return true;
}

static void routine_matches() {
  std::mt19937_64 rng(1);
  const auto routine = reinterpret_cast<uint64_t (*)(uint64_t, uint64_t)>(g_code + pacga::kRoutineEntry);
  bool ok = true;
  for (int i = 0; i < 20000 && ok; ++i) {
    const uint64_t p = rng(), m = i & 1 ? rng() : rng() & 0xffff;
    ok = routine(p, m) == pacga::code(g_key, p, m);
  }
  expect(ok, "the routine's code is pacga::code's");
  // It reads the key where ikernel keeps it, at each call.
  const uint64_t before = routine(0x180001234, 0x42);
  g_key[1] ^= 1;
  const uint64_t after = routine(0x180001234, 0x42);
  expect(after != before && after == pacga::code(g_key, 0x180001234, 0x42), "the routine follows the key");
  g_key[1] ^= 1;
  printf("ok routine\n");
}

// One PACGA Xd, Xn, Xm through its stub. Returns false on a mismatch (reported).
static bool run_case(uint32_t rd, uint32_t rn, uint32_t rm, std::mt19937_64& rng) {
  const uint32_t insn = pacga_insn(rd, rn, rm);
  if (!writable(true)) return false;
  auto* harness = reinterpret_cast<uint32_t*>(g_code + kHarnessAt);
  size_t n = 0;
  const size_t site_index = emit_harness(harness, n, insn);
  const uint64_t site = reinterpret_cast<uint64_t>(harness + site_index);
  const uint64_t stub_at = reinterpret_cast<uint64_t>(g_code + kStubAt);
  uint32_t stub[pacga::kStubBytes / 4];
  const size_t size = pacga::emit_stub(stub, stub_at, reinterpret_cast<uint64_t>(g_code) + pacga::kRoutineEntry, site, insn);
  if (!size || size > pacga::kStubBytes) {
    fprintf(stderr, "FAIL stub for pacga x%u, x%u, x%u: size %zu\n", rd, rn, rm, size);
    ++failures;
    return false;
  }
  memcpy(g_code + kStubAt, stub, size);
  if (!pacga::encode_b(site, stub_at, &harness[site_index])) return false;
  if (!writable(false)) return false;

  uint64_t in[kTable], out[kTable];
  for (auto& v : in) v = rng();
  in[kNzcv] = (rng() & 0xf) << 28;
  memcpy(out, in, sizeof in);
  reinterpret_cast<void (*)(uint64_t*)>(g_code + kHarnessAt)(out);

  const uint64_t sp = out[kSpAtSite];
  bool ok = true;
  char what[128];
  const auto check = [&](bool good, const char* fmt, unsigned a) {
    if (good) return;
    snprintf(what, sizeof what, fmt, a);
    fprintf(stderr, "FAIL pacga x%u, x%u, x%u: %s\n", rd, rn, rm, what);
    ++failures;
    ok = false;
  };
  for (unsigned r = 0; r <= 30; ++r) {
    if (r == 18) continue;
    if (r == rd) continue;
    check(out[r] == in[r], "x%u changed", r);
  }
  if (rd != 31) {
    const uint64_t pointer = rn == 31 ? 0 : in[rn];
    const uint64_t modifier = rm == 31 ? sp : in[rm];
    check(out[rd] == pacga::code(g_key, pointer, modifier), "x%u is not the code", rd);
  }
  check(out[kNzcv] == in[kNzcv], "NZCV changed (%u)", 0);
  check(out[kSpAfter] == sp, "SP changed (%u)", 0);
  for (int i = 0; i < 16; ++i) check(out[kRedZone + i] == in[kCanary], "red zone word %u changed", i);
  return ok;
}

static void stubs() {
  std::mt19937_64 rng(2);
  int cases = 0, bad = 0;
  // Every Xd with Xn and Xm among the registers the stub saves, the others, XZR and SP.
  const uint32_t operands[] = {0, 1, 2, 5, 7, 8, 15, 16, 17, 19, 29, 30, 31};
  for (uint32_t rd = 0; rd <= 31; ++rd) {
    if (rd == 18) continue;
    for (uint32_t rn : operands)
      for (uint32_t rm : operands) bad += !run_case(rd, rn, rm, rng), ++cases;
  }
  for (int i = 0; i < 2000; ++i) {
    uint32_t r[3];
    for (auto& x : r) do x = rng() & 31; while (x == 18);
    bad += !run_case(r[0], r[1], r[2], rng), ++cases;
  }
  expect(bad == 0, "stubs");
  printf("ok %d stubs\n", cases);
}

#endif  // __aarch64__

static void reach() {
  uint32_t stub[pacga::kStubBytes / 4];
  const uint32_t insn = pacga_insn(0, 1, 2);
  const uint64_t at = 0x188168000;
  expect(pacga::emit_stub(stub, at, at - 0x7f00000, at + 0x10, insn) != 0, "routine in reach");
  expect(pacga::emit_stub(stub, at, at + pacga::kRoutineEntry, at - 0x7f00000, insn) != 0, "site in reach");
  expect(pacga::emit_stub(stub, at, at - 0x8000100, at + 0x10, insn) == 0, "routine out of reach");
  expect(pacga::emit_stub(stub, at, at + pacga::kRoutineEntry, at + 0x8000100, insn) == 0, "site out of reach");
  uint32_t b;
  expect(pacga::encode_b(at, at - 0x8000000, &b) && b == 0x16000000u, "B at -128 MiB");
  uint64_t decoded = 0;
  expect(pacga::decode_b(at, b, &decoded) && decoded == at - 0x8000000, "decode B at -128 MiB");
  expect(pacga::encode_b(at, at + 0x7fffffc, &b), "B at +128 MiB - 4");
  expect(pacga::decode_b(at, b, &decoded) && decoded == at + 0x7fffffc, "decode B at +128 MiB - 4");
  expect(!pacga::encode_b(at, at + 0x8000000, &b), "no B at +128 MiB");
  expect(!pacga::decode_b(at, 0xd503201fu, &decoded), "decode rejects NOP");
  expect(!pacga::decode_b(at, 0x94000001u, &decoded), "decode rejects BL");
  expect(pacga::is_pacga(0x9ac23020u) && !pacga::is_pacga(0x9ac23420u), "PACGA's encoding");
  printf("ok reach\n");
}

static void region_bounds_and_branch() {
  // 512 KiB region at a realistic high virtual address (r.hi >> r.used).
  pacga::Region regions[2];
  regions[0].lo = 0x188168000ull;
  regions[0].hi = regions[0].lo + 0x80000ull;
  regions[0].used.store(pacga::kRoutineBytes, std::memory_order_relaxed);
  regions[1].lo = 0x190000000ull;
  regions[1].hi = regions[1].lo + 0x80000ull;
  regions[1].used.store(pacga::kRoutineBytes, std::memory_order_relaxed);

  const uint64_t site = 0x180400000ull;
  const uint32_t insn = pacga_insn(0, 1, 2);
  uint32_t stub[pacga::kStubBytes / 4], branch = 0;

  // Before any stub is published, a branch to the first stub slot is not yet recognized.
  const uint64_t first_at = regions[0].lo + pacga::kRoutineBytes;
  expect(pacga::encode_b(site, first_at, &branch), "encode branch to first stub");
  expect(!pacga::is_stub_branch(site, branch, regions, 2), "unpublished stub rejected");

  // Fill region 0 until exhausted: 640 + 7700 * 68 = 524240, leaving 48 < kStubBytes (72).
  int filled = 0;
  uint64_t used = 0;
  while (pacga::region_has_room(regions[0], pacga::kStubBytes, &used)) {
    const uint64_t at = regions[0].lo + used;
    const size_t size = pacga::emit_stub(stub, at, regions[0].lo + pacga::kRoutineEntry, site, insn);
    expect(size > 0 && pacga::region_has_room(regions[0], size), "emitted stub fits");
    regions[0].used.store(used + size, std::memory_order_release);
    ++filled;
  }
  expect(filled == 7700, "512 KiB region fits 7700 ordinary 68-byte stubs");
  const uint64_t final_used = regions[0].used.load(std::memory_order_relaxed);
  expect(final_used == 524240 && regions[0].lo + final_used <= regions[0].hi, "region never overflows");
  expect(!pacga::region_has_room(regions[0], pacga::kStubBytes), "exhausted region refuses next stub");
  expect(pacga::region_has_room(regions[1], pacga::kStubBytes), "second region still has room");

  // Delayed SIGILL handler observing a site rewritten by another thread:
  expect(pacga::is_stub_branch(site, branch, regions, 2), "published stub branch recognized");
  uint32_t to_routine = 0, past_used = 0, outside = 0;
  expect(pacga::encode_b(site, regions[0].lo + pacga::kRoutineEntry, &to_routine), "encode to routine");
  expect(!pacga::is_stub_branch(site, to_routine, regions, 2), "branch into routine rejected");
  expect(pacga::encode_b(site, regions[0].lo + final_used, &past_used), "encode past used");
  expect(!pacga::is_stub_branch(site, past_used, regions, 2), "branch past published stubs rejected");
  expect(pacga::encode_b(site, regions[0].hi + 4, &outside), "encode outside region");
  expect(!pacga::is_stub_branch(site, outside, regions, 2), "branch outside region rejected");
  expect(!pacga::is_stub_branch(site, insn, regions, 2), "non-branch instruction rejected");
  printf("ok region bounds & concurrent branch (%d stubs to exhaustion)\n", filled);
}

int main() {
  known_answer();
  reach();
  region_bounds_and_branch();
#if defined(__aarch64__)
  g_code = static_cast<uint8_t*>(mmap(nullptr, kCodeBytes, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (g_code == MAP_FAILED) {
    perror("mmap");
    return 1;
  }
  std::mt19937_64 rng(3);
  g_key[0] = rng();
  g_key[1] = rng();
  if (pacga::emit_routine(g_code, g_key) > pacga::kRoutineBytes) {
    fprintf(stderr, "FAIL routine size\n");
    return 1;
  }
  if (!writable(false)) return 1;
  routine_matches();
  stubs();
#else
  printf("skip: the stubs run on arm64 only\n");
#endif
  if (failures) {
    fprintf(stderr, "pacgatest: %d failures\n", failures);
    return 1;
  }
  printf("pacgatest: all passed\n");
  return 0;
}
