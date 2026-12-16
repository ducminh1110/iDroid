// SPDX-License-Identifier: GPL-3.0-or-later

// Software PACGA without a signal (docs/pacga.md). A core without FEAT_PAuth traps on
// each PACGA, and ikernel computes the keyed code in its SIGILL handler
// (kernel/isa_compat.cpp). On the first trap at a shared-cache site the handler also
// rewrites that PACGA to a B into a stub of its own, which computes the same code with the
// same key in guest code: later runs take no signal.
//
// This file holds the code and the instructions; where the stubs go and when a site is
// rewritten is the loader's (kernel/loader.cpp: patch_pacga). It depends on nothing else
// in the kernel, so a host test (tests/host/pacgatest.cpp) runs what it emits.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace idroid::pacga {

// PACGA Xd, Xn, Xm|SP.
inline bool is_pacga(uint32_t insn) { return (insn & 0xffe0fc00u) == 0x9ac03000u; }

// The keyed 32-bit code of (pointer, modifier) in the upper half of the result: SipHash-2-4
// of the two words with the 128-bit key.
uint64_t code(const uint64_t key[2], uint64_t pointer, uint64_t modifier);

// The routine every stub of one region calls. It is emitted at the region's start: data
// first (where to read the key, SipHash's constants), then the code at kRoutineEntry.
// Called with x0 = pointer, x1 = modifier, it returns the code in x0 and changes x2-x7
// only (an AAPCS64 leaf: a test calls it as a function). It reads the key through the
// pointer it was given each time, so the key itself stays in ikernel's memory alone.
constexpr size_t kRoutineEntry = 40;
constexpr size_t kRoutineBytes = 640;  // with room to spare; emit_routine checks
// Writes the routine into out (kRoutineBytes) for a region whose key is at *key. Returns
// the bytes it used.
size_t emit_routine(uint8_t* out, const uint64_t* key);

// A stub: for the PACGA `insn` at `site`, saves what the routine changes below the stack
// pointer and the 128-byte red zone, calls the routine at `routine`, writes Xd and
// branches back to site + 4. It changes no other register, no flag and no memory above the
// red zone. kStubBytes bounds its size. Returns its size in bytes, or 0 where the stub at
// `at` cannot reach `routine` or site + 4 with a branch.
constexpr size_t kStubBytes = 72;
size_t emit_stub(uint32_t* out, uint64_t at, uint64_t routine, uint64_t site, uint32_t insn);

// B from `from` to `to`: false where it is out of range (±128 MiB).
bool encode_b(uint64_t from, uint64_t to, uint32_t* out);

// Decodes an A64 unconditional `B imm26` at `from` into `*to`.
inline bool decode_b(uint64_t from, uint32_t insn, uint64_t* to) {
  if ((insn & 0xfc000000u) != 0x14000000u) return false;
  const int64_t imm26 = static_cast<int32_t>(insn << 6) >> 6;
  *to = static_cast<uint64_t>(static_cast<int64_t>(from) + imm26 * 4);
  return true;
}

// One reserved stub region [lo, hi) with `used` bytes published (routine first, then stubs).
struct Region {
  uint64_t lo = 0;
  uint64_t hi = 0;
  std::atomic<uint64_t> used{0};
};

// True when `r` has room for `bytes` more bytes within [lo, hi).
inline bool region_has_room(const Region& r, size_t bytes, uint64_t* used_out = nullptr) {
  const uint64_t cap = r.hi > r.lo ? r.hi - r.lo : 0;
  const uint64_t used = r.used.load(std::memory_order_relaxed);
  if (used_out) *used_out = used;
  return used <= cap && cap - used >= bytes;
}

// True when `insn` at `site` is a `B` targeting a published stub in one of `regions`.
inline bool is_stub_branch(uint64_t site, uint32_t insn, const Region* regions, int count) {
  uint64_t target = 0;
  if (!decode_b(site, insn, &target) || (target & 3u) != 0) return false;
  for (int i = 0; i < count; ++i) {
    const Region& r = regions[i];
    const uint64_t used = r.used.load(std::memory_order_acquire);
    const uint64_t cap = r.hi > r.lo ? r.hi - r.lo : 0;
    const uint64_t published = used < cap ? used : cap;
    if (target >= r.lo + kRoutineBytes && target < r.lo + published) return true;
  }
  return false;
}

}  // namespace idroid::pacga
