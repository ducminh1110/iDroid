// SPDX-License-Identifier: GPL-3.0-or-later

// Guest POSIX signal state and delivery for the x86_64 translated backend.
// The tables, structures and per-function semantics mirror the portable parts
// of kernel/signals.cpp (guest_sigaction .. guest_signals_on_exec and the
// Darwin arm64 signal frame). Delivery happens at a syscall boundary in the
// translated run loop (and on wakeup from guest_sigsuspend), never
// asynchronously inside translated code: host signals only mark a pending bit.

#include "signals.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "darwin.h"
#include "idroid_exec.h"
#include "log.h"
#include "proc.h"
#include "vm.h"

namespace idroid {
namespace d = darwin;

// Implemented in exec_translated_ctx_x86_64.cpp: the translated thread bound to
// this host thread while trap::dispatch runs.
IdroidExecThread* translated_bound_thread();

extern "C" FILE* idroid_x86_diag();

namespace {

// Darwin POSIX signals safe to mirror on the host; same list as
// signals.cpp:62-67.
static constexpr int kDeliverableDarwinSigs[] = {
    1 /*SIGHUP*/,  2 /*SIGINT*/,   3 /*SIGQUIT*/,  6 /*SIGABRT*/,  13 /*SIGPIPE*/,
    14 /*SIGALRM*/, 15 /*SIGTERM*/, 16 /*SIGURG*/,  18 /*SIGTSTP*/, 19 /*SIGCONT*/,
    20 /*SIGCHLD*/, 21 /*SIGTTIN*/, 22 /*SIGTTOU*/, 23 /*SIGIO*/,   24 /*SIGXCPU*/,
    25 /*SIGXFSZ*/, 26 /*SIGVTALRM*/, 27 /*SIGPROF*/, 28 /*SIGWINCH*/, 30 /*SIGUSR1*/,
    31 /*SIGUSR2*/,
};

static bool is_deliverable_darwin_sig(int dsig) {
  for (int s : kDeliverableDarwinSigs)
    if (s == dsig) return true;
  return false;
}

// signals.cpp:76-82
static int deliverable_linux_to_darwin(int lsig) {
  if (lsig == SIGSYS || lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL ||
      lsig == SIGTRAP || lsig == SIGFPE)
    return 0;
  int dsig = proc::linux_signal_to_darwin(lsig);
  return is_deliverable_darwin_sig(dsig) ? dsig : 0;
}

// signals.cpp:84
static constexpr uint32_t kUncatchableDarwinMask = (1u << (9 - 1)) | (1u << (17 - 1));

// Darwin arm64 signal ABI structures, identical to signals.cpp:202-290.
struct DarwinSigInfo {
  int32_t signo;
  int32_t err;
  int32_t code;
  int32_t pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr;
  uint64_t value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(DarwinSigInfo) == 104);

// signals.cpp:217-222, 292-298
// signals.cpp:217-222, 292-298
struct DarwinSigAltStack {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t _pad;
};
static_assert(sizeof(DarwinSigAltStack) == 24);

struct DarwinUContext64 {
  int32_t uc_onstack;
  uint32_t uc_sigmask;
  DarwinSigAltStack uc_stack;
  uint64_t uc_link;
  uint64_t uc_mcsize;
  uint64_t uc_mcontext;
};
static_assert(sizeof(DarwinUContext64) == 56);

struct DarwinExceptionState64 {
  uint64_t far;
  uint32_t esr;
  uint32_t exception;
};

struct DarwinThreadState64 {
  uint64_t x[29];
  uint64_t fp;
  uint64_t lr;
  uint64_t sp;
  uint64_t pc;
  uint32_t cpsr;
  uint32_t pad;
};
static_assert(sizeof(DarwinThreadState64) == 272);

struct DarwinNeonState64 {
  uint64_t v[64];
  uint32_t fpsr;
  uint32_t fpcr;
  uint64_t pad;
};
static_assert(sizeof(DarwinNeonState64) == 528);

struct DarwinMContext64 {
  DarwinExceptionState64 es;
  DarwinThreadState64 ss;
  DarwinNeonState64 ns;
};
static_assert(sizeof(DarwinMContext64) == 816);

struct alignas(16) DarwinSigFrame {
  DarwinSigInfo si;
  uint8_t _pad0[8];
  DarwinUContext64 uc;
  uint8_t _pad1[8];
  DarwinMContext64 mc;
};
static_assert(__builtin_offsetof(DarwinSigFrame, uc) == 112);
static_assert(__builtin_offsetof(DarwinSigFrame, mc) == 176);
static_assert((sizeof(DarwinSigFrame) & 15) == 0);

// signals.cpp:278-291
constexpr int kDarwinSaOnstack = 0x0001;
constexpr int kDarwinSaRestart = 0x0002;
constexpr int kDarwinSaResethand = 0x0004;
constexpr int kDarwinSaNocldstop = 0x0008;
constexpr int kDarwinSaNodefer = 0x0010;
constexpr int kDarwinSaNocldwait = 0x0020;
constexpr int kDarwinSaSiginfo = 0x0040;
constexpr int kDarwinSsOnstack = 0x0001;
constexpr int kDarwinSsDisable = 0x0004;
constexpr int kUcTrad = 1;
constexpr int kUcFlavor = 30;
constexpr uint32_t kUcSetAltStack = 0x40000000u;
constexpr uint32_t kUcResetAltStack = 0x80000000u;

struct GuestSigAction {
  uint64_t handler;  // 0 = SIG_DFL, 1 = SIG_IGN, else user handler
  uint64_t tramp;    // _sigtramp address from libsystem_platform
  uint32_t mask;     // Darwin 32-bit sa_mask
  int32_t flags;     // Darwin SA_* flags
};

// signals.cpp:299-303
GuestSigAction g_guest_actions[32];
std::atomic<int> g_sigact_lock{0};
std::atomic<bool> g_sigchld_autoreap{false};
std::atomic<bool> g_sigchld_caught{false};

// signals.cpp:44-47 (read by entry.S natively; plain state here).
std::atomic<uint32_t> g_pending_guest_sigs{0};
std::atomic<uint8_t> g_need_reap_children{0};
siginfo_t g_pending_siginfo[32];
int32_t g_pending_sender_pid[32];

// signals.cpp:724
std::atomic<uint64_t> g_dispatchqueue_offset{0};

// Fallback for a null ThreadHost: the host mask is synchronized when a
// ThreadHost exists; a null one keeps plain thread-local data.
thread_local uint32_t t_fallback_sigmask = 0;

// signals.cpp:311-314
struct SigActHold {
  SigActHold() { while (g_sigact_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~SigActHold() { g_sigact_lock.store(0, std::memory_order_release); }
};

// signals.cpp:305-309
int32_t translate_sender_pid(const siginfo_t* lsi) {
  if (!lsi) return 0;
  int32_t gpid = (lsi->si_pid > 0) ? proc::guest_pid_of_signal_safe(lsi->si_pid) : -1;
  return gpid > 0 ? gpid : lsi->si_pid;
}

// signals.cpp:329-362
void sync_host_sigmask(uint32_t dmask) {
  sigset_t add{}, del{};
  sigemptyset(&add);
  sigemptyset(&del);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(&add, lsig);
    else sigaddset(&del, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &add, nullptr);
  pthread_sigmask(SIG_UNBLOCK, &del, nullptr);
}

void apply_darwin_mask_to_sigset(uint32_t dmask, sigset_t* set) {
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(set, lsig);
    else sigdelset(set, lsig);
  }
}

// Host signal handler: only records the pending Darwin bit and the siginfo; the
// run loop delivers the guest frame at the next syscall boundary. Mirrors the
// pending path of signals.cpp:1304-1354 without running guest code in signal
// context.
void translated_host_signal_handler(int sig, siginfo_t* si, void*) {
  int dsig = deliverable_linux_to_darwin(sig);
  if (!dsig) return;
  const int32_t sender_pid = translate_sender_pid(si);
  if (dsig == 20 /*SIGCHLD*/ && g_sigchld_autoreap.load(std::memory_order_acquire))
    g_need_reap_children.store(1, std::memory_order_release);
  if (si) g_pending_siginfo[dsig] = *si;
  g_pending_sender_pid[dsig] = sender_pid;
  uint32_t bit = 1u << (dsig - 1);
  ThreadHost* th = current_thread();
  if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
  else g_pending_guest_sigs.fetch_or(bit, std::memory_order_release);
}

// Guest_sigaction mirrors native host disposition changes (signals.cpp:1568-1617),
// including installing translated_host_signal_handler for caught guest signals so
// host SIGCHLD (a child's exit) and cross-process signals become pending bits.
void mirror_host_disposition(int dsig, const GuestSigAction& act, bool autoreap, bool caught) {
  if (!is_deliverable_darwin_sig(dsig)) return;
  int lsig = proc::darwin_signal_to_linux(dsig);
  if (lsig <= 0) return;
  struct sigaction sa {};
  sigemptyset(&sa.sa_mask);
  if (dsig == 20 /*SIGCHLD*/) {
    if (!caught) {
      sa.sa_handler = SIG_DFL;
      if (act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
      sigaction(lsig, &sa, nullptr);
    } else {
      sa.sa_sigaction = translated_host_signal_handler;
      sa.sa_flags = SA_SIGINFO;
      if (act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
      if (act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
      apply_darwin_mask_to_sigset(act.mask, &sa.sa_mask);
      sigaction(lsig, &sa, nullptr);
    }
    (void)autoreap;
    return;
  }
  if (act.handler == 0 || act.handler == 1) {
    sa.sa_handler = (act.handler == 1) ? SIG_IGN : SIG_DFL;
    sigaction(lsig, &sa, nullptr);
  } else if (caught) {
    // No SA_RESTART: caught guest signals must interrupt blocking host syscalls so
    // the run loop reaches a syscall boundary and delivers the guest handler.
    sa.sa_sigaction = translated_host_signal_handler;
    sa.sa_flags = SA_SIGINFO;
    if (act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
    apply_darwin_mask_to_sigset(act.mask, &sa.sa_mask);
    sigaction(lsig, &sa, nullptr);
  }
}

void require_shim(int rc, const char* what) {
  if (rc == IDROID_EXEC_OK) return;
  std::fprintf(idroid_x86_diag(), "x86_64 translated guest: signal %s failed: rc=%d (%s)\n", what, rc,
               idroid_exec_last_error());
  std::fflush(idroid_x86_diag());
  std::abort();
}

void require_bound_thread(const char* what) {
  if (translated_bound_thread() == nullptr) {
    std::fprintf(idroid_x86_diag(), "x86_64 translated guest: signal %s with no bound thread\n", what);
    std::fflush(idroid_x86_diag());
    std::abort();
  }
}

// signals.cpp:364-449, reading/writing the translated thread's registers instead
// of an arm64 ucontext_t. It builds the same DarwinSigFrame on the guest stack.
bool deliver_guest_signal_frame(ThreadHost* th, int dsig, const GuestSigAction& act,
                                const siginfo_t* lsi, int32_t sender_pid, uint32_t saved_dmask,
                                uint64_t fault_addr = 0, uint32_t darwin_exception = 0) {
  if (act.handler <= 1 || !act.tramp || !vm::in_guest(act.tramp)) return false;
  require_bound_thread("frame write");
  IdroidExecThread* t = translated_bound_thread();
  uint64_t x[31] = {};
  for (int i = 0; i < 31; ++i)
    require_shim(idroid_exec_get_x(t, static_cast<uint32_t>(i), &x[i]), "get_x");
  uint64_t sp = 0, pc = 0;
  require_shim(idroid_exec_get_sp(t, &sp), "get_sp");
  require_shim(idroid_exec_get_pc(t, &pc), "get_pc");
  uint32_t nzcv = 0;
  require_shim(idroid_exec_get_nzcv(t, &nzcv), "get_nzcv");

  uint64_t frame_sp = 0;
  bool use_alt = false;
  if ((act.flags & kDarwinSaOnstack) && th && !(th->altstack_flags & kDarwinSsDisable) &&
      !th->on_altstack && th->altstack_sp && th->altstack_size >= sizeof(DarwinSigFrame) + 128) {
    frame_sp = (th->altstack_sp + th->altstack_size - sizeof(DarwinSigFrame)) & ~15ull;
    use_alt = true;
  } else {
    if (sp < sizeof(DarwinSigFrame) + 128) return false;
    frame_sp = (sp - 128 - sizeof(DarwinSigFrame)) & ~15ull;
  }
  if (!vm::range_in_guest(frame_sp, sizeof(DarwinSigFrame))) return false;

  DarwinSigFrame frame{};
  frame.si.signo = dsig;
  if (lsi) {
    frame.si.err = lsi->si_errno ? d::err(lsi->si_errno) : 0;
    frame.si.code = lsi->si_code;
    frame.si.pid = sender_pid;
    frame.si.uid = lsi->si_uid;
    frame.si.status = lsi->si_status;
  }
  frame.si.addr = fault_addr;
  frame.uc.uc_onstack = (th && th->on_altstack) ? 1 : 0;
  frame.uc.uc_sigmask = saved_dmask;
  if (th) {
    frame.uc.uc_stack.ss_sp = th->altstack_sp;
    frame.uc.uc_stack.ss_size = th->altstack_size;
    frame.uc.uc_stack.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
  } else {
    frame.uc.uc_stack.ss_flags = kDarwinSsDisable;
  }
  frame.uc.uc_mcsize = sizeof(DarwinMContext64);
  frame.uc.uc_mcontext = frame_sp + offsetof(DarwinSigFrame, mc);

  for (int i = 0; i < 29; ++i) frame.mc.ss.x[i] = x[i];
  frame.mc.ss.fp = x[29];
  frame.mc.ss.lr = x[30];
  frame.mc.ss.sp = sp;
  frame.mc.ss.pc = pc;
  frame.mc.ss.cpsr = nzcv;
  frame.mc.es.far = fault_addr;
  frame.mc.es.exception = darwin_exception;

  for (uint32_t v = 0; v < 32; ++v) {
    uint64_t lo = 0, hi = 0;
    require_shim(idroid_exec_get_v(t, v, &lo, &hi), "get_v");
    frame.mc.ns.v[v * 2] = lo;
    frame.mc.ns.v[v * 2 + 1] = hi;
  }
  require_shim(idroid_exec_get_fpsr(t, &frame.mc.ns.fpsr), "get_fpsr");
  require_shim(idroid_exec_get_fpcr(t, &frame.mc.ns.fpcr), "get_fpcr");

  memcpy(reinterpret_cast<void*>(frame_sp), &frame, sizeof frame);

  uint32_t new_dmask = saved_dmask | act.mask;
  if (!(act.flags & kDarwinSaNodefer)) new_dmask |= 1u << (dsig - 1);
  new_dmask &= ~kUncatchableDarwinMask;
  if (th) {
    th->guest_sigmask = new_dmask;
    if (use_alt) th->on_altstack = 1;
  }
  sync_host_sigmask(new_dmask);

  const uint64_t orig_pc = pc;
  require_shim(idroid_exec_set_x(t, 0, act.handler), "set_x0");
  require_shim(idroid_exec_set_x(t, 1, (act.flags & kDarwinSaSiginfo) ? kUcFlavor : kUcTrad),
               "set_x1");
  require_shim(idroid_exec_set_x(t, 2, static_cast<uint64_t>(dsig)), "set_x2");
  require_shim(idroid_exec_set_x(t, 3, frame_sp + offsetof(DarwinSigFrame, si)), "set_x3");
  require_shim(idroid_exec_set_x(t, 4, frame_sp + offsetof(DarwinSigFrame, uc)), "set_x4");
  require_shim(idroid_exec_set_x(t, 5, 0), "set_x5");
  require_shim(idroid_exec_set_x(t, 30, orig_pc), "set_x30");
  require_shim(idroid_exec_set_sp(t, frame_sp), "set_sp");
  require_shim(idroid_exec_set_pc(t, act.tramp), "set_pc");
  require_shim(idroid_exec_set_nzcv(t, nzcv & ~0xf0000000u), "set_nzcv");
  return true;
}

}  // namespace

void guest_signals_deliver_pending(ThreadHost* th) {
  // Mirrors signals.cpp:451-512. Called at a syscall boundary with the
  // translated thread bound.
  if (g_need_reap_children.exchange(0, std::memory_order_acq_rel) ||
      (g_sigchld_autoreap.load(std::memory_order_acquire) &&
       !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
    proc::reap_auto_reaped_children();
  }
  if (!th) return;
  const bool from_sigsuspend = th->has_sigsuspend_restore != 0;
  const uint32_t check_mask = from_sigsuspend ? th->sigsuspend_temp_mask : th->guest_sigmask;
  const uint32_t restore_mask = from_sigsuspend ? th->sigsuspend_restore_mask : th->guest_sigmask;
  const bool can_restart = th->can_restart != 0;
  th->can_restart = 0;

  uint32_t th_pend = __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE);
  uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
  uint32_t avail = (th_pend | gl_pend) & ~check_mask;
  if (!avail) {
    if (from_sigsuspend) th->has_sigsuspend_restore = 0;
    return;
  }

  for (int dsig = 1; dsig <= 31; ++dsig) {
    uint32_t bit = 1u << (dsig - 1);
    if (!(avail & bit)) continue;
    bool claimed = false;
    if (th_pend & bit) {
      if (__atomic_fetch_and(&th->pending_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed && (gl_pend & bit)) {
      if (g_pending_guest_sigs.fetch_and(~bit, std::memory_order_acq_rel) & bit) claimed = true;
    }
    if (!claimed) continue;

    GuestSigAction act{};
    {
      SigActHold h;
      act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) signal(lsig, SIG_DFL);
      }
    }
    siginfo_t si_copy = g_pending_siginfo[dsig];
    int32_t sender_pid = g_pending_sender_pid[dsig];
    if (act.handler > 1 && act.tramp) {
      th->has_sigsuspend_restore = 0;
      if (can_restart && (act.flags & kDarwinSaRestart)) {
        require_bound_thread("restart");
        IdroidExecThread* t = translated_bound_thread();
        require_shim(idroid_exec_set_pc(t, th->restart_pc), "restart pc");
        require_shim(idroid_exec_set_x(t, 0, th->restart_x0), "restart x0");
        require_shim(idroid_exec_set_x(t, 16, th->restart_x16), "restart x16");
        require_shim(idroid_exec_set_nzcv(t, static_cast<uint32_t>(th->restart_pstate)),
                     "restart nzcv");
      }
      if (deliver_guest_signal_frame(th, dsig, act, &si_copy, sender_pid, restore_mask)) return;
    }
  }
  if (from_sigsuspend) th->has_sigsuspend_restore = 0;
}

bool guest_signals_deliver_stop(ThreadHost* th, int dsig, uint64_t fault_addr, int si_code,
                                uint64_t pc) {
  if (dsig < 1 || dsig > 31) return false;
  GuestSigAction act{};
  {
    SigActHold h;
    act = g_guest_actions[dsig];
  }
  const bool caught = act.handler > 1 && act.tramp && vm::in_guest(act.tramp);
  if (caught) {
    siginfo_t si{};
    si.si_signo = proc::darwin_signal_to_linux(dsig);
    si.si_code = si_code;
    si.si_pid = 0;
    si.si_uid = 0;
    const uint32_t mask = th ? th->guest_sigmask : 0;
    const uint32_t exc = dsig == 5 ? 6u : (dsig == 4 ? 2u : 1u);
    if (deliver_guest_signal_frame(th, dsig, act, &si, 0, mask, fault_addr, exc)) return true;
  }
  // No caught guest handler (or the Darwin frame could not be built): the guest
  // process ends with the signal, as the native backend's trap::guest_crashed does.
  int lsig = proc::darwin_signal_to_linux(dsig);
  if (lsig <= 0) lsig = dsig;
  logf("ikernel: guest process ends on signal %d (pc %#llx fault %#llx)", dsig,
       static_cast<unsigned long long>(pc), static_cast<unsigned long long>(fault_addr));
  proc::on_exit(dsig);
  signal(lsig, SIG_DFL);
  raise(lsig);
  _exit(128 + lsig);
}

int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr) {
  // Mirrors signals.cpp:1549-1631.
  if (dsig < 1 || dsig > 31) return d::EINVAL_;
  if (nsa_addr && (dsig == 9 || dsig == 17)) return d::EINVAL_;
  if (osa_addr && !vm::range_in_guest(osa_addr, 16)) return d::EFAULT_;
  if (nsa_addr && !vm::range_in_guest(nsa_addr, 24)) return d::EFAULT_;

  GuestSigAction old_act{};
  GuestSigAction new_act{};
  if (nsa_addr) {
    const auto* src = reinterpret_cast<const uint8_t*>(nsa_addr);
    memcpy(&new_act.handler, src + 0, 8);
    memcpy(&new_act.tramp, src + 8, 8);
    memcpy(&new_act.mask, src + 16, 4);
    memcpy(&new_act.flags, src + 20, 4);
    new_act.mask &= ~kUncatchableDarwinMask;
  }

  {
    SigActHold h;
    old_act = g_guest_actions[dsig];
    if (old_act.handler == 0 && is_deliverable_darwin_sig(dsig)) {
      int lsig = proc::darwin_signal_to_linux(dsig);
      struct sigaction cur {};
      if (lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN)
        old_act.handler = 1;
    }
    if (nsa_addr) {
      g_guest_actions[dsig] = new_act;
      if (is_deliverable_darwin_sig(dsig)) {
        bool caught = (new_act.handler > 1 && new_act.tramp && vm::in_guest(new_act.tramp));
        if (dsig == 20 /*SIGCHLD*/) {
          bool autoreap = (new_act.handler == 1) || ((new_act.flags & kDarwinSaNocldwait) != 0);
          g_sigchld_autoreap.store(autoreap, std::memory_order_release);
          g_sigchld_caught.store(caught, std::memory_order_release);
          if (autoreap) g_need_reap_children.store(1, std::memory_order_release);
          mirror_host_disposition(dsig, new_act, autoreap, caught);
        } else {
          mirror_host_disposition(dsig, new_act, false, caught);
        }
      }
    }
  }

  if (osa_addr) {
    auto* dst = reinterpret_cast<uint8_t*>(osa_addr);
    memset(dst, 0, 16);
    memcpy(dst + 0, &old_act.handler, 8);
    memcpy(dst + 8, &old_act.mask, 4);
    memcpy(dst + 12, &old_act.flags, 4);
  }
  return 0;
}

int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr) {
  // Mirrors signals.cpp:1633-1651.
  if (oset_addr && !vm::range_in_guest(oset_addr, 4)) return d::EFAULT_;
  if (set_addr && !vm::range_in_guest(set_addr, 4)) return d::EFAULT_;
  if (set_addr && how != 1 && how != 2 && how != 3) return d::EINVAL_;
  uint32_t old = th ? th->guest_sigmask : t_fallback_sigmask;
  if (oset_addr) memcpy(reinterpret_cast<void*>(oset_addr), &old, 4);
  if (set_addr) {
    uint32_t dmask = 0;
    memcpy(&dmask, reinterpret_cast<const void*>(set_addr), 4);
    dmask &= ~kUncatchableDarwinMask;
    uint32_t next = old;
    if (how == 1 /*SIG_BLOCK*/) next = old | dmask;
    else if (how == 2 /*SIG_UNBLOCK*/) next = old & ~dmask;
    else next = dmask;
    if (th) th->guest_sigmask = next;
    else t_fallback_sigmask = next;
    sync_host_sigmask(next);
  }
  return 0;
}

int guest_sigsuspend(ThreadHost* th, uint32_t dmask) {
  // Mirrors signals.cpp:1653-1687: block all deliverable host signals before
  // checking pending bits, wait with ::sigsuspend on the temporary mask, and on a
  // pending signal return EINTR with the sigsuspend restore state so the next
  // syscall boundary delivers the handler with the original mask saved.
  dmask &= ~kUncatchableDarwinMask;
  const uint32_t old_dmask = th ? th->guest_sigmask : t_fallback_sigmask;
  sigset_t all_deliv{}, saved_lmask{}, lmask{};
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask);
  lmask = saved_lmask;
  apply_darwin_mask_to_sigset(dmask, &lmask);

  for (;;) {
    if (g_need_reap_children.exchange(0, std::memory_order_acq_rel) ||
        (g_sigchld_autoreap.load(std::memory_order_acquire) &&
         !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
      proc::reap_auto_reaped_children();
    }
    uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
    uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
    if (((th_pend | gl_pend) & ~dmask) != 0) {
      if (th) {
        th->sigsuspend_restore_mask = old_dmask;
        th->sigsuspend_temp_mask = dmask;
        th->has_sigsuspend_restore = 1;
      }
      pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
      return d::EINTR_;
    }
    ::sigsuspend(&lmask);
  }
}

int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr) {
  // Mirrors signals.cpp:1689-1720.
  if (oss_addr && !vm::range_in_guest(oss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (nss_addr && !vm::range_in_guest(nss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (oss_addr) {
    DarwinSigAltStack oss{};
    if (th) {
      oss.ss_sp = th->altstack_sp;
      oss.ss_size = th->altstack_size;
      oss.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
    } else {
      oss.ss_flags = kDarwinSsDisable;
    }
    memcpy(reinterpret_cast<void*>(oss_addr), &oss, sizeof oss);
  }
  if (nss_addr && th) {
    if (th->on_altstack) return d::EPERM_;
    DarwinSigAltStack nss{};
    memcpy(&nss, reinterpret_cast<const void*>(nss_addr), sizeof nss);
    if (nss.ss_flags & ~kDarwinSsDisable) return d::EINVAL_;
    if (nss.ss_flags & kDarwinSsDisable) {
      th->altstack_sp = 0;
      th->altstack_size = 0;
      th->altstack_flags = kDarwinSsDisable;
    } else {
      if (nss.ss_size < 32768) return d::ENOMEM_;
      th->altstack_sp = nss.ss_sp;
      th->altstack_size = nss.ss_size;
      th->altstack_flags = 0;
    }
  }
  return 0;
}

bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle,
                     int* err_out) {
  // Mirrors signals.cpp:1722-1772.
  (void)uc;
  *err_out = 0;
  if (uctx_addr == 0) {
    uint32_t style = static_cast<uint32_t>(infostyle);
    if (th) {
      if (style == kUcSetAltStack) th->on_altstack = 1;
      else if (style == kUcResetAltStack) th->on_altstack = 0;
    }
    return false;
  }
  if (!vm::range_in_guest(uctx_addr, sizeof(DarwinUContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinUContext64 duc{};
  memcpy(&duc, reinterpret_cast<const void*>(uctx_addr), sizeof duc);
  if (!vm::range_in_guest(duc.uc_mcontext, sizeof(DarwinMContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinMContext64 dmc{};
  memcpy(&dmc, reinterpret_cast<const void*>(duc.uc_mcontext), sizeof dmc);
  if (!vm::in_guest(dmc.ss.pc)) {
    *err_out = d::EINVAL_;
    return false;
  }

  require_bound_thread("sigreturn frame restore");
  IdroidExecThread* t = translated_bound_thread();
  for (int i = 0; i < 29; ++i)
    require_shim(idroid_exec_set_x(t, static_cast<uint32_t>(i), dmc.ss.x[i]), "sigreturn x");
  require_shim(idroid_exec_set_x(t, 29, dmc.ss.fp), "sigreturn fp");
  require_shim(idroid_exec_set_x(t, 30, dmc.ss.lr), "sigreturn lr");
  require_shim(idroid_exec_set_sp(t, dmc.ss.sp), "sigreturn sp");
  require_shim(idroid_exec_set_pc(t, dmc.ss.pc), "sigreturn pc");
  uint32_t nzcv = 0;
  require_shim(idroid_exec_get_nzcv(t, &nzcv), "sigreturn get_nzcv");
  nzcv = (nzcv & ~0xf0000000u) | (dmc.ss.cpsr & 0xf0000000u);
  require_shim(idroid_exec_set_nzcv(t, nzcv), "sigreturn nzcv");
  for (uint32_t v = 0; v < 32; ++v)
    require_shim(idroid_exec_set_v(t, v, dmc.ns.v[v * 2], dmc.ns.v[v * 2 + 1]),
                 "sigreturn v");
  require_shim(idroid_exec_set_fpsr(t, dmc.ns.fpsr), "sigreturn fpsr");
  require_shim(idroid_exec_set_fpcr(t, dmc.ns.fpcr), "sigreturn fpcr");

  uint32_t restored_mask = duc.uc_sigmask & ~kUncatchableDarwinMask;
  if (th) {
    th->on_altstack = (duc.uc_onstack != 0) ? 1 : 0;
    th->guest_sigmask = restored_mask;
  } else {
    t_fallback_sigmask = restored_mask;
  }
  sync_host_sigmask(restored_mask);
  return true;
}

bool guest_signal_is_caught(int dsig) {
  // Mirrors signals.cpp:1774-1778.
  if (dsig < 1 || dsig > 31 || !is_deliverable_darwin_sig(dsig)) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler > 1 && g_guest_actions[dsig].tramp != 0;
}

bool guest_signal_has_pending(ThreadHost* th) {
  // Mirrors signals.cpp:1780-1785.
  uint32_t mask = th ? th->guest_sigmask : 0;
  uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
  uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
  return ((th_pend | gl_pend) & ~mask) != 0;
}

bool guest_sigchld_autoreap() {
  return g_sigchld_autoreap.load(std::memory_order_acquire);
}

void guest_signals_set_mask(ThreadHost* th, uint32_t dmask) {
  // Mirrors signals.cpp:1791-1795.
  dmask &= ~kUncatchableDarwinMask;
  if (th) th->guest_sigmask = dmask;
  else t_fallback_sigmask = dmask;
  sync_host_sigmask(dmask);
}

void guest_signals_reset_default(uint32_t dmask) {
  // Mirrors signals.cpp:1797-1809.
  SigActHold h;
  for (int dsig : kDeliverableDarwinSigs) {
    if (!(dmask & (1u << (dsig - 1)))) continue;
    g_guest_actions[dsig] = {};
    if (dsig == 20) {
      g_sigchld_autoreap.store(false, std::memory_order_release);
      g_sigchld_caught.store(false, std::memory_order_release);
    }
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) signal(lsig, SIG_DFL);
  }
}

void guest_signals_on_fork(ThreadHost* th) {
  // Mirrors signals.cpp:1811-1822.
  g_sigact_lock.store(0, std::memory_order_relaxed);
  g_pending_guest_sigs.store(0, std::memory_order_relaxed);
  g_need_reap_children.store(0, std::memory_order_relaxed);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->thread_port_key = 0;
  }
}

void guest_signals_on_exec(ThreadHost* th) {
  // Mirrors signals.cpp:1824-1855.
  g_dispatchqueue_offset.store(0, std::memory_order_relaxed);
  {
    SigActHold h;
    for (int dsig = 1; dsig <= 31; ++dsig) {
      if (g_guest_actions[dsig].handler > 1) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        if (is_deliverable_darwin_sig(dsig)) {
          int lsig = proc::darwin_signal_to_linux(dsig);
          if (lsig > 0) signal(lsig, SIG_DFL);
        }
      }
    }
  }
  g_pending_guest_sigs.store(0, std::memory_order_relaxed);
  g_need_reap_children.store(0, std::memory_order_relaxed);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    th->pending_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->on_altstack = 0;
    th->altstack_sp = 0;
    th->altstack_size = 0;
    th->altstack_flags = kDarwinSsDisable;
    th->thread_port_key = 0;
  }
}

void guest_signal_mark_pending(ThreadHost* th, int dsig, int32_t sender_pid) {
  if (dsig < 1 || dsig > 31) return;
  int lsig = proc::darwin_signal_to_linux(dsig);
  siginfo_t si{};
  si.si_signo = lsig > 0 ? lsig : dsig;
  si.si_code = SI_USER;
  si.si_pid = static_cast<pid_t>(sender_pid);
  si.si_uid = getuid();
  g_pending_siginfo[dsig] = si;
  g_pending_sender_pid[dsig] = sender_pid;
  uint32_t bit = 1u << (dsig - 1);
  if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
  else g_pending_guest_sigs.fetch_or(bit, std::memory_order_release);
}

void set_dispatchqueue_offset(uint64_t off) {
  g_dispatchqueue_offset.store(off, std::memory_order_relaxed);
}

void translated_signal_stop(const char* kind, int dsig) {
  std::fprintf(idroid_x86_diag(), "stop=SIGNAL_DELIVERY kind=%s signal=%d (guest signal delivery is not implemented on the x86_64 translated backend)\n",
               kind, dsig);
  std::fflush(idroid_x86_diag());
  std::abort();
}

}  // namespace idroid
