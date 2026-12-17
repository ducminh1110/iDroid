// SPDX-License-Identifier: GPL-3.0-or-later

// x86_64 is not a native-execution host yet: the arm64 execution backend
// (entry.S, signals.cpp, isa_compat.cpp, avc.cpp, trap.cpp) is not built.
// This file supplies aborting stubs for the symbols the portable kernel still
// references, so the tree can compile, link and report its CLI errors.
// Each stub prints "x86_64 host: <name> not implemented" and aborts.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/types.h>
#include <ucontext.h>
#include <unistd.h>

#include "avc.h"
#include "guest_ctx.h"
#include "isa_compat.h"
#include "signals.h"
#include "trap.h"

namespace {

[[noreturn]] void not_implemented(const char* name) {
  std::fprintf(stderr, "x86_64 host: %s not implemented\n", name);
  std::fflush(stderr);
  std::abort();
}

}  // namespace

namespace idroid {
namespace guest {

#if !defined(IDROID_X86_TRANSLATOR)
uint64_t gpr(const ucontext_t&, int) { not_implemented("idroid::guest::gpr"); }
void set_gpr(ucontext_t&, int, uint64_t) { not_implemented("idroid::guest::set_gpr"); }
void set_pc(ucontext_t&, uint64_t) { not_implemented("idroid::guest::set_pc"); }
void set_sp(ucontext_t&, uint64_t) { not_implemented("idroid::guest::set_sp"); }
#endif

}  // namespace guest

// Diagnostic knobs normally defined by signals.cpp; the CLI writes them before
// reaching any guest execution.
uint32_t g_probe_after = 2000;

#if defined(IDROID_X86_TRANSLATOR)
// The translated backend has one guest thread per host thread; run_dyld_run
// creates the main thread's real ThreadHost state (thread port, TSD, tid) here
// instead of leaving current_thread() null, so the portable Mach/BSD traps see
// the same per-thread fields the native backend sets up in thread_prepare().
namespace {
ThreadHost g_translated_main_thread{};
bool g_translated_main_thread_ready = false;
}
ThreadHost* current_thread() {
  return g_translated_main_thread_ready ? &g_translated_main_thread : nullptr;
}
ThreadHost* thread_prepare_translated_main() {
  ThreadHost* th = &g_translated_main_thread;
  std::memset(th, 0, sizeof *th);
  th->magic = ThreadHost::kMagic;
  th->host_tid = static_cast<int32_t>(gettid());
  th->altstack_flags = 0x0004;  // Darwin SS_DISABLE, as thread_prepare sets
  g_translated_main_thread_ready = true;
  return th;
}
void probe_tick() {}
#else
bool guest_sigreturn(ThreadHost*, ucontext_t*, uint64_t, int, int*) {
  not_implemented("idroid::guest_sigreturn");
}
ThreadHost* current_thread() { not_implemented("idroid::current_thread"); }
#endif
ThreadHost* thread_prepare() { not_implemented("idroid::thread_prepare"); }
bool thread_registered(const ThreadHost*) { not_implemented("idroid::thread_registered"); }
void thread_retire() { not_implemented("idroid::thread_retire"); }
#if defined(IDROID_X86_TRANSLATOR)
// The translated backend has no native signals.cpp retired-stack list; the
// single translated main thread has no retired ThreadHost blocks to release.
void threads_retired_reset() {}
#else
void threads_retired_reset() { not_implemented("idroid::threads_retired_reset"); }
#endif
int thread_suspend_port(uint32_t) { not_implemented("idroid::thread_suspend_port"); }
int thread_resume_port(uint32_t) { not_implemented("idroid::thread_resume_port"); }
int thread_get_state_port(uint32_t, uint32_t, uint32_t*, uint32_t*) {
  not_implemented("idroid::thread_get_state_port");
}
int thread_info_port(uint32_t, int32_t, uint32_t*, uint32_t*) {
  not_implemented("idroid::thread_info_port");
}
#if !defined(IDROID_X86_TRANSLATOR)
void set_dispatchqueue_offset(uint64_t) { not_implemented("idroid::set_dispatchqueue_offset"); }

int guest_sigaction(int, uint64_t, uint64_t) { not_implemented("idroid::guest_sigaction"); }
int guest_sigprocmask(ThreadHost*, int, uint64_t, uint64_t) {
  not_implemented("idroid::guest_sigprocmask");
}
int guest_sigaltstack(ThreadHost*, uint64_t, uint64_t) {
  not_implemented("idroid::guest_sigaltstack");
}
bool guest_signal_is_caught(int) { not_implemented("idroid::guest_signal_is_caught"); }
bool guest_signal_has_pending(ThreadHost*) { not_implemented("idroid::guest_signal_has_pending"); }
bool guest_sigchld_autoreap() { not_implemented("idroid::guest_sigchld_autoreap"); }
void guest_signals_set_mask(ThreadHost*, uint32_t) {
  not_implemented("idroid::guest_signals_set_mask");
}
void guest_signals_reset_default(uint32_t) { not_implemented("idroid::guest_signals_reset_default"); }
void guest_signals_on_fork(ThreadHost*) { not_implemented("idroid::guest_signals_on_fork"); }
void guest_signals_on_exec(ThreadHost*) { not_implemented("idroid::guest_signals_on_exec"); }
#endif
// Guest signal delivery (handler invocation, sigsuspend, sigreturn) is still
// absent on the translated backend; those stop honestly at the aborting stubs.
int guest_sigsuspend(ThreadHost*, uint32_t) { not_implemented("idroid::guest_sigsuspend"); }

int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) {
  not_implemented("idroid::create_host_thread");
}

void install_signal_handlers() { not_implemented("idroid::install_signal_handlers"); }
void install_seccomp() { not_implemented("idroid::install_seccomp"); }
void log_guest_frames(uint64_t) { not_implemented("idroid::log_guest_frames"); }
void log_crash_messages() { not_implemented("idroid::log_crash_messages"); }
void probe_add(uint64_t, int, int, int64_t, int64_t) { not_implemented("idroid::probe_add"); }
void poke_add(uint64_t, uint32_t) { not_implemented("idroid::poke_add"); }
#if defined(IDROID_X86_TRANSLATOR)
// probes_configured() is false on the translated backend, so there is no probe
// to enable; exec_image's call is a no-op rather than an abort.
void probes_enable(bool) {}
#else
void probes_enable(bool) { not_implemented("idroid::probes_enable"); }
#endif
// Probes cannot be configured on the translated backend (probe_add/poke_add
// abort), so none is configured: map_macho takes the deterministic no-ASLR path.
#if defined(IDROID_X86_TRANSLATOR)
bool probes_configured() { return false; }
#else
bool probes_configured() { not_implemented("idroid::probes_configured"); }
#endif
#if defined(IDROID_X86_TRANSLATOR)
// Probes cannot be configured on the translated backend (probe_add/poke_add
// abort), so probes_configured() is false and there is no host probe state to
// quiesce across fork(2). The host fork runs with only this one thread, and the
// translated runtime needs no probe reset in the parent or the child.
void probes_before_fork() {}
void probes_after_fork() {}
#else
void probes_before_fork() { not_implemented("idroid::probes_before_fork"); }
void probes_after_fork() { not_implemented("idroid::probes_after_fork"); }
#endif

namespace isa_compat {

#if defined(IDROID_X86_TRANSLATOR)
// The translated x86_64 backend never executes arm64 code natively, so there is no
// host SIGILL emulation range table to populate. loader::map_dylinker still reports
// every mapped executable image here, like any other backend.
void note_image(uint64_t, uint64_t) {}
// The range table stays empty (note_image above is a no-op), so forgetting a
// range, clearing it, or resetting its lock after fork has nothing to do.
void forget(uint64_t, uint64_t) {}
void forget_all() {}
void reset_after_fork() {}
// The native SIGILL handler is also missing here: pacga::emit_routine emits arm64
// code that only runs natively, and pointer authentication is handled by Stela's
// software PA context in the translator. Do not reserve or patch for PACGA stubs.
bool pacga_stubs() { return false; }
#else
void note_image(uint64_t, uint64_t) { not_implemented("idroid::isa_compat::note_image"); }
void forget(uint64_t, uint64_t) { not_implemented("idroid::isa_compat::forget"); }
void forget_all() { not_implemented("idroid::isa_compat::forget_all"); }
void reset_after_fork() { not_implemented("idroid::isa_compat::reset_after_fork"); }
bool pacga_stubs() { not_implemented("idroid::isa_compat::pacga_stubs"); }
#endif
void note_copy(uint64_t, uint64_t, uint64_t) { not_implemented("idroid::isa_compat::note_copy"); }
const uint64_t* generic_key() { not_implemented("idroid::isa_compat::generic_key"); }
void set_pacga_stubs(bool) { not_implemented("idroid::isa_compat::set_pacga_stubs"); }

}  // namespace isa_compat

namespace trap {

#if !defined(IDROID_X86_TRANSLATOR)
const char* bsd_name(int) { not_implemented("idroid::trap::bsd_name"); }
const char* mach_name(int) { not_implemented("idroid::trap::mach_name"); }
[[noreturn]] void guest_crashed(int) { not_implemented("idroid::trap::guest_crashed"); }
#endif

}  // namespace trap

}  // namespace idroid

// avc.cpp is skipped on x86_64; no portable file references these yet, but keep
// them as aborting stubs for completeness of the backend surface.
namespace idroid::avc {

int create(unsigned, void*, void**) { not_implemented("idroid::avc::create"); }
int create_hevc(unsigned, void*, void**) { not_implemented("idroid::avc::create_hevc"); }
int mac_create_session(void*, void*, void*, void*, void*, void*, void*) {
  not_implemented("idroid::avc::mac_create_session");
}

}  // namespace idroid::avc

extern "C" {

void idroid_enter_guest_regs(const uint64_t*) {
  not_implemented("idroid_enter_guest_regs");
}
void idroid_fast_svc_entry() { not_implemented("idroid_fast_svc_entry"); }
int idroid_guest_store32(void*, uint32_t) { not_implemented("idroid_guest_store32"); }
int idroid_guest_cas32(uint32_t*, uint32_t*, uint32_t) {
  not_implemented("idroid_guest_cas32");
}

}  // extern "C"
