// SPDX-License-Identifier: GPL-3.0-or-later

// x86_64 implementations of the guest_ctx.h accessors over the translated guest
// thread state held by the idroid-exec shim. One guest thread = one host thread, so
// the current translated thread is a thread_local pointer; the ucontext_t argument
// is ignored because the Linux x86_64 ucontext_t has no guest register layout.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ucontext.h>

#include "guest_ctx.h"
#include "idroid_exec.h"

extern "C" FILE* idroid_x86_diag();

namespace {

thread_local IdroidExecThread* g_thread = nullptr;

IdroidExecThread* bound_thread(const char* what) {
  if (g_thread == nullptr) {
    std::fprintf(idroid_x86_diag(), "x86_64 translated guest: %s with no bound guest thread\n", what);
    std::fflush(idroid_x86_diag());
    std::abort();
  }
  return g_thread;
}

[[noreturn]] void shim_failed(const char* what, int rc) {
  std::fprintf(idroid_x86_diag(), "x86_64 translated guest: %s failed: rc=%d (%s)\n", what, rc,
               idroid_exec_last_error());
  std::fflush(idroid_x86_diag());
  std::abort();
}

void check(int rc, const char* what) {
  if (rc != IDROID_EXEC_OK) shim_failed(what, rc);
}

}  // namespace

extern "C" void idroid_exec_bind_thread(IdroidExecThread* thread) { g_thread = thread; }
namespace idroid {
// The IdroidExecThread bound to this host thread while trap::dispatch runs; the
// translated signal-frame save/restore (signals_state_x86_64.cpp) reads and
// writes the guest registers through it.
IdroidExecThread* translated_bound_thread() { return g_thread; }
}  // namespace idroid

namespace idroid::guest {

uint64_t gpr(const ucontext_t&, int i) {
  uint64_t v = 0;
  check(idroid_exec_get_x(bound_thread("gpr"), static_cast<uint32_t>(i), &v), "idroid_exec_get_x");
  return v;
}

void set_gpr(ucontext_t&, int i, uint64_t v) {
  check(idroid_exec_set_x(bound_thread("set_gpr"), static_cast<uint32_t>(i), v), "idroid_exec_set_x");
}

uint64_t* gpr_ptr(ucontext_t&) {
  uint64_t* p = nullptr;
  check(idroid_exec_gpr_ptr(bound_thread("gpr_ptr"), &p), "idroid_exec_gpr_ptr");
  return p;
}

uint64_t pc(const ucontext_t&) {
  uint64_t v = 0;
  check(idroid_exec_get_pc(bound_thread("pc"), &v), "idroid_exec_get_pc");
  return v;
}

void set_pc(ucontext_t&, uint64_t v) {
  check(idroid_exec_set_pc(bound_thread("set_pc"), v), "idroid_exec_set_pc");
}

uint64_t sp(const ucontext_t&) {
  uint64_t v = 0;
  check(idroid_exec_get_sp(bound_thread("sp"), &v), "idroid_exec_get_sp");
  return v;
}

void set_sp(ucontext_t&, uint64_t v) {
  check(idroid_exec_set_sp(bound_thread("set_sp"), v), "idroid_exec_set_sp");
}

uint64_t pstate(const ucontext_t&) {
  uint32_t nzcv = 0;
  check(idroid_exec_get_nzcv(bound_thread("pstate"), &nzcv), "idroid_exec_get_nzcv");
  return static_cast<uint64_t>(nzcv);
}

void set_pstate(ucontext_t&, uint64_t v) {
  check(idroid_exec_set_nzcv(bound_thread("set_pstate"), static_cast<uint32_t>(v)),
        "idroid_exec_set_nzcv");
}

uint32_t pc_offset() {
  // There is no guest ucontext_t layout on x86_64; only arm64 builds use this offset.
  std::fprintf(idroid_x86_diag(), "x86_64 translated guest: guest::pc_offset has no x86_64 meaning\n");
  std::fflush(idroid_x86_diag());
  std::abort();
}

}  // namespace idroid::guest
