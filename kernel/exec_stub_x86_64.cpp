// SPDX-License-Identifier: GPL-3.0-or-later

// x86_64 is not a native-execution host yet: the arm64 execution backend
// (entry.S, signals.cpp, isa_compat.cpp, avc.cpp, trap.cpp) is not built.
// This file supplies aborting stubs for the symbols the portable kernel still
// references, so the tree can compile, link and report its CLI errors.
// Each stub prints "x86_64 host: <name> not implemented" and aborts.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>

#include "avc.h"
#include "guest_ctx.h"
#include "isa_compat.h"
#include "loader.h"
#include "proc.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

extern "C" FILE* idroid_x86_diag();
#if !defined(IDROID_X86_TRANSLATOR)
extern "C" FILE* idroid_x86_diag() { return stderr; }
#endif

namespace {

[[noreturn]] void not_implemented(const char* name) {
  std::fprintf(idroid_x86_diag(), "x86_64 host: %s not implemented\n", name);
  std::fflush(idroid_x86_diag());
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
// The translated backend has one guest thread per host thread. Each host thread
// that runs guest code gets its own thread_local ThreadHost; kernel-internal
// host threads (kevent's epoll/timer/proc threads) never call thread_prepare,
// so current_thread() returns nullptr on them as on the native backend.
namespace {
thread_local ThreadHost g_translated_thread{};
thread_local bool g_translated_thread_ready = false;
// Live registered guest threads (mirrors signals.cpp's g_live table so
// thread_registered()/thread_retire() are honest for PTHREAD_START_SUSPENDED).
constexpr int kMaxLive = 1024;
std::atomic<ThreadHost*> g_live[kMaxLive];

void live_add(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* none = nullptr;
    if (slot.compare_exchange_strong(none, th)) return;
  }
  std::fprintf(idroid_x86_diag(), "x86_64 translated guest: more than %d threads\n", kMaxLive);
  std::fflush(idroid_x86_diag());
  std::abort();
}

void live_remove(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* was = th;
    if (slot.compare_exchange_strong(was, nullptr)) return;
  }
}
}  // namespace

ThreadHost* current_thread() {
  return g_translated_thread_ready ? &g_translated_thread : nullptr;
}
ThreadHost* thread_prepare() {
  ThreadHost* th = &g_translated_thread;
  std::memset(th, 0, sizeof *th);
  th->magic = ThreadHost::kMagic;
  th->host_tid = static_cast<int32_t>(gettid());
  th->altstack_flags = 0x0004;  // Darwin SS_DISABLE, as thread_prepare sets
  g_translated_thread_ready = true;
  live_add(th);
  guest_signals_set_mask(th, th->guest_sigmask);
  return th;
}
ThreadHost* thread_prepare_translated_main() { return thread_prepare(); }
bool thread_registered(const ThreadHost* th) {
  for (auto& slot : g_live)
    if (slot.load(std::memory_order_acquire) == th) return true;
  return false;
}
void thread_retire() {
  ThreadHost* th = current_thread();
  if (!th) return;
  live_remove(th);
  g_translated_thread_ready = false;
}
void threads_retired_reset() {
  ThreadHost* self = current_thread();
  for (auto& slot : g_live) {
    ThreadHost* p = slot.load(std::memory_order_acquire);
    if (p && p != self) slot.store(nullptr);
  }
}
void probe_tick() {}
#else
bool guest_sigreturn(ThreadHost*, ucontext_t*, uint64_t, int, int*) {
  not_implemented("idroid::guest_sigreturn");
}
ThreadHost* current_thread() { not_implemented("idroid::current_thread"); }
#endif
#if !defined(IDROID_X86_TRANSLATOR)
ThreadHost* thread_prepare() { not_implemented("idroid::thread_prepare"); }
bool thread_registered(const ThreadHost*) { not_implemented("idroid::thread_registered"); }
void thread_retire() { not_implemented("idroid::thread_retire"); }
void threads_retired_reset() { not_implemented("idroid::threads_retired_reset"); }
#endif
#if defined(IDROID_X86_TRANSLATOR)
// The translated backend has no native signals.cpp retired-stack list;
// threads_retired_reset() above keeps only the surviving thread in g_live.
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
#if !defined(IDROID_X86_TRANSLATOR)
int guest_sigsuspend(ThreadHost*, uint32_t) { not_implemented("idroid::guest_sigsuspend"); }
#endif

#if defined(IDROID_X86_TRANSLATOR)
// Same as signals.cpp:86-99: block internal and deliverable guest signals in
// the new host thread. The translated backend has no host signal delivery, but
// blocking the same set keeps guest-targeted signals from killing kernel threads.
// On x86_64 translated code and trap dispatch run on this host pthread stack with
// guest sp held only in the translated register state, so a caller-requested
// native arm64 guest stack size (64 KiB in kernel/threads.cpp) is too small for a
// host stack; raise it to 2 MiB for the host thread (guest stack memory unchanged).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  static constexpr int kDeliverableDarwinSigs[] = {
      1, 2, 3, 6, 13, 14, 15, 16, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 30, 31};
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&set, lsig);
  }
  pthread_attr_t host_attr;
  bool use_host_attr = false;
  if (attr != nullptr) {
    host_attr = *attr;
    size_t ss = 0;
    if (pthread_attr_getstacksize(&host_attr, &ss) == 0 && ss < (2u << 20)) {
      if (pthread_attr_setstacksize(&host_attr, 2u << 20) == 0) use_host_attr = true;
    }
  }
  pthread_sigmask(SIG_BLOCK, &set, &old);
  int r = pthread_create(t, use_host_attr ? &host_attr : attr, main, arg);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  return r;
}
#else
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) {
  not_implemented("idroid::create_host_thread");
}
#endif

void install_signal_handlers() { not_implemented("idroid::install_signal_handlers"); }
void install_seccomp() { not_implemented("idroid::install_seccomp"); }
#if defined(IDROID_X86_TRANSLATOR)
namespace {
bool read_guest_mem(uint64_t addr, void* out, size_t n) {
  iovec local = {out, n}, remote = {reinterpret_cast<void*>(addr), n};
  return process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(n);
}
void read_guest_cstr(uint64_t addr, char* out, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    size_t want = std::min<size_t>(cap - 1 - n, vm::kPage - (addr + n) % vm::kPage);
    if (!read_guest_mem(addr + n, out + n, want)) break;
    if (void* nul = memchr(out + n, 0, want)) {
      n = static_cast<char*>(nul) - out;
      break;
    }
    n += want;
  }
  out[n] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n') *c = ' ';
}
}  // namespace

// The translated backend can read guest memory directly for the crash log;
// same frame walk and crash-info strings as signals.cpp's native backend.
void log_guest_frames(uint64_t fp) {
  for (int i = 0; i < 32 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
    uint64_t pair[2];
    if (!read_guest_mem(fp, pair, sizeof pair)) break;
    std::fprintf(idroid_x86_diag(), "  frame %2d %#llx\n", i,
                 (unsigned long long)(pair[1] & 0x0000007FFFFFFFFFull));
    if (pair[0] <= fp) break;
    fp = pair[0];
  }
  std::fflush(idroid_x86_diag());
}

void log_crash_messages() {
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2] = {};
  if (!base || !read_guest_mem(base + 0x1c0, images, sizeof images) || images[1] > 20000) return;
  for (uint32_t i = 0; i < images[1]; ++i) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info{};
    if (!read_guest_mem(base + images[0] + i * sizeof info, &info, sizeof info)) return;
    uint32_t mh[8] = {};
    if (!read_guest_mem(info.address, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20))
      continue;
    static uint8_t cmds[1u << 16];
    const uint32_t size = std::min<uint32_t>(mh[5], sizeof cmds);
    if (!read_guest_mem(info.address + sizeof mh, cmds, size)) continue;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= size; ++k) {
      uint32_t cmd = 0, len = 0;
      memcpy(&cmd, cmds + at, 4);
      memcpy(&len, cmds + at + 4, 4);
      if (len < 8 || len > size - at) break;
      if (cmd == 0x19 && len >= 72) {
        uint32_t nsects = 0;
        memcpy(&nsects, cmds + at + 64, 4);
        for (uint32_t n = 0; n < nsects && 72 + (n + 1) * 80ull <= len; ++n) {
          const uint8_t* sect = cmds + at + 72 + n * 80;
          if (strncmp(reinterpret_cast<const char*>(sect), "__crash_info", 16) != 0) continue;
          uint64_t addr = 0, fields[5] = {};
          memcpy(&addr, sect + 32, 8);
          if (!read_guest_mem(addr, fields, sizeof fields)) continue;
          static const char* const kNames[] = {nullptr, "message", "signature", "backtrace", "message 2"};
          for (int f = 1; f < 5; ++f) {
            if (!fields[f]) continue;
            char text[1024], path[256];
            read_guest_cstr(fields[f], text, sizeof text);
            read_guest_cstr(base + info.path_offset, path, sizeof path);
            const char* name = strrchr(path, '/');
            if (text[0])
              std::fprintf(idroid_x86_diag(), "  %s's %s: %s\n", name ? name + 1 : path, kNames[f], text);
          }
        }
      }
      at += len;
    }
  }
  std::fflush(idroid_x86_diag());
}
#else
void log_guest_frames(uint64_t) { not_implemented("idroid::log_guest_frames"); }
void log_crash_messages() { not_implemented("idroid::log_crash_messages"); }
#endif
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
#if defined(IDROID_X86_TRANSLATOR)
extern void idroid_translated_guest_thread_enter(const uint64_t* regs);
#endif

void idroid_enter_guest_regs(const uint64_t* regs) {
#if defined(IDROID_X86_TRANSLATOR)
  idroid_translated_guest_thread_enter(regs);
  __builtin_unreachable();
#else
  not_implemented("idroid_enter_guest_regs");
#endif
}
void idroid_fast_svc_entry() { not_implemented("idroid_fast_svc_entry"); }
#if defined(IDROID_X86_TRANSLATOR)
// fault-contained guest word accesses for shared callers (entry.S on arm64):
// guest memory is mapped in-process on the translated backend, so a store is
// done through process_vm_writev (returns -1 on EFAULT instead of faulting
// the host) and the compare-exchange as a host atomic on mapped guest memory.
int idroid_guest_store32(void* addr, uint32_t value) {
  if (!idroid::vm::range_in_guest(reinterpret_cast<uint64_t>(addr), sizeof value)) return -1;
  iovec local{&value, sizeof value};
  iovec remote{addr, sizeof value};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) ==
                 static_cast<ssize_t>(sizeof value)
             ? 0
             : -1;
}
int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired) {
  if (!addr || !expected ||
      !idroid::vm::range_in_guest(reinterpret_cast<uint64_t>(addr), sizeof *addr))
    return -1;
  uint32_t current = 0;
  iovec local{&current, sizeof current};
  iovec remote{addr, sizeof current};
  if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
      static_cast<ssize_t>(sizeof current))
    return -1;
  uint32_t seen = *expected;
  if (__atomic_compare_exchange_n(addr, &seen, desired, false, __ATOMIC_SEQ_CST,
                                  __ATOMIC_SEQ_CST))
    return 1;
  *expected = seen;
  return 0;
}
#else
int idroid_guest_store32(void*, uint32_t) { not_implemented("idroid_guest_store32"); }
int idroid_guest_cas32(uint32_t*, uint32_t*, uint32_t) {
  not_implemented("idroid_guest_cas32");
}
#endif

}  // extern "C"
