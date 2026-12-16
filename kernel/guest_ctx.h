// SPDX-License-Identifier: GPL-3.0-or-later

// Accessors between the trap dispatcher and the host's ucontext_t. The arm64 build
// uses the Linux arm64 ucontext_t fields directly; other hosts only see declarations
// so the dispatcher can be syntax-checked without an arm64 ucontext_t layout.
#pragma once
#include <cstdint>
#include <ucontext.h>

namespace idroid::guest {

#if defined(__aarch64__)

inline uint64_t gpr(const ucontext_t& ctx, int i) { return ctx.uc_mcontext.regs[i]; }
inline void set_gpr(ucontext_t& ctx, int i, uint64_t v) { ctx.uc_mcontext.regs[i] = v; }
inline uint64_t* gpr_ptr(ucontext_t& ctx) {
  return reinterpret_cast<uint64_t*>(ctx.uc_mcontext.regs);
}
inline uint64_t pc(const ucontext_t& ctx) { return ctx.uc_mcontext.pc; }
inline void set_pc(ucontext_t& ctx, uint64_t v) { ctx.uc_mcontext.pc = v; }
inline uint64_t sp(const ucontext_t& ctx) { return ctx.uc_mcontext.sp; }
inline void set_sp(ucontext_t& ctx, uint64_t v) { ctx.uc_mcontext.sp = v; }
inline uint64_t pstate(const ucontext_t& ctx) { return ctx.uc_mcontext.pstate; }
inline void set_pstate(ucontext_t& ctx, uint64_t v) { ctx.uc_mcontext.pstate = v; }
inline constexpr uint32_t pc_offset() {
  return static_cast<uint32_t>(__builtin_offsetof(ucontext_t, uc_mcontext) +
                               __builtin_offsetof(mcontext_t, pc));
}

#else

uint64_t gpr(const ucontext_t& ctx, int i);
void set_gpr(ucontext_t& ctx, int i, uint64_t v);
uint64_t* gpr_ptr(ucontext_t& ctx);
uint64_t pc(const ucontext_t& ctx);
void set_pc(ucontext_t& ctx, uint64_t v);
uint64_t sp(const ucontext_t& ctx);
void set_sp(ucontext_t& ctx, uint64_t v);
uint64_t pstate(const ucontext_t& ctx);
void set_pstate(ucontext_t& ctx, uint64_t v);
uint32_t pc_offset();

#endif

}  // namespace idroid::guest
