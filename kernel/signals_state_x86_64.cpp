// SPDX-License-Identifier: GPL-3.0-or-later

// Guest POSIX signal *state* for the x86_64 translated backend.
// Delivery (running a guest handler) is not implemented on this backend yet.
// The tables, structures and per-function semantics mirror the portable parts
// of kernel/signals.cpp (guest_sigaction .. guest_signals_on_exec,
// signals.cpp:1549-1856); the Linux signal-handler installation and host
// sigmask synchronization that only exist for native delivery are omitted.

#include "signals.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/types.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "darwin.h"
#include "proc.h"
#include "vm.h"

namespace idroid {
namespace d = darwin;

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

// signals.cpp:84
static constexpr uint32_t kUncatchableDarwinMask = (1u << (9 - 1)) | (1u << (17 - 1));

// signals.cpp:280-291
constexpr int kDarwinSaNocldstop = 0x0008;
constexpr int kDarwinSaNocldwait = 0x0020;
constexpr int kDarwinSsOnstack = 0x0001;
constexpr int kDarwinSsDisable = 0x0004;
constexpr uint32_t kUcSetAltStack = 0x40000000u;
constexpr uint32_t kUcResetAltStack = 0x80000000u;

// signals.cpp:292-298
struct GuestSigAction {
  uint64_t handler;  // 0 = SIG_DFL, 1 = SIG_IGN, else user handler
  uint64_t tramp;    // _sigtramp address from libsystem_platform
  uint32_t mask;     // Darwin 32-bit sa_mask
  int32_t flags;     // Darwin SA_* flags
};

// signals.cpp:217-222
struct DarwinSigAltStack {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t _pad;
};
static_assert(sizeof(DarwinSigAltStack) == 24);

// signals.cpp:300-304
GuestSigAction g_guest_actions[32];
std::atomic<int> g_sigact_lock{0};
std::atomic<bool> g_sigchld_autoreap{false};
std::atomic<bool> g_sigchld_caught{false};

// signals.cpp:44-47 (read by entry.S natively; plain state here).
std::atomic<uint32_t> g_pending_guest_sigs{0};
std::atomic<uint8_t> g_need_reap_children{0};
int32_t g_pending_sender_pid[32];

// signals.cpp:724
std::atomic<uint64_t> g_dispatchqueue_offset{0};

// Fallback for a null ThreadHost: no host sigmask bridge exists on this backend,
// so the state is thread-local plain data instead of the host Linux mask.
thread_local uint32_t t_fallback_sigmask = 0;

// signals.cpp:311-314
struct SigActHold {
  SigActHold() { while (g_sigact_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~SigActHold() { g_sigact_lock.store(0, std::memory_order_release); }
};

// Native guest_sigaction installs Linux handlers (signals.cpp:1568-1617) so the
// host signal entry can deliver them. On this backend delivery does not exist;
// keep the guest-visible host disposition effects for the non-caught cases
// (SIG_DFL/SIG_IGN and the non-caught SIGCHLD rule) and skip installing a host
// handler for caught guest signals.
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
    }
    return;
  }
  if (act.handler == 0 || act.handler == 1) {
    sa.sa_handler = (act.handler == 1) ? SIG_IGN : SIG_DFL;
    sigaction(lsig, &sa, nullptr);
  }
  // Correct tramp in the guest: caught, host handler installation is omitted
  // (signals.cpp:1603-1613 installs idroid_signal_entry).
  (void)autoreap;
}

}  // namespace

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
        if (dsig == 20 /*SIGCHLD*/) {
          bool autoreap = (new_act.handler == 1) || ((new_act.flags & kDarwinSaNocldwait) != 0);
          bool caught = (new_act.handler > 1 && new_act.tramp && vm::in_guest(new_act.tramp));
          g_sigchld_autoreap.store(autoreap, std::memory_order_release);
          g_sigchld_caught.store(caught, std::memory_order_release);
          if (autoreap) g_need_reap_children.store(1, std::memory_order_release);
          mirror_host_disposition(dsig, new_act, autoreap, caught);
        } else {
          mirror_host_disposition(dsig, new_act, false, false);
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
  // Mirrors signals.cpp:1633-1651 without sync_host_sigmask.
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
  }
  return 0;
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

bool guest_signal_is_caught(int dsig) {
  // Mirrors signals.cpp:1774-1778.
  if (dsig < 1 || dsig > 31 || !is_deliverable_darwin_sig(dsig)) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler > 1 && g_guest_actions[dsig].tramp != 0;
}

bool guest_signal_has_pending(ThreadHost* th) {
  // Mirrors signals.cpp:1780-1785; nothing queues guest signals on this backend.
  uint32_t mask = th ? th->guest_sigmask : 0;
  uint32_t th_pend = th ? __atomic_load_n(&th->pending_sigs, __ATOMIC_ACQUIRE) : 0;
  uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
  return ((th_pend | gl_pend) & ~mask) != 0;
}

bool guest_sigchld_autoreap() {
  return g_sigchld_autoreap.load(std::memory_order_acquire);
}

void guest_signals_set_mask(ThreadHost* th, uint32_t dmask) {
  // Mirrors signals.cpp:1791-1795 without sync_host_sigmask.
  dmask &= ~kUncatchableDarwinMask;
  if (th) th->guest_sigmask = dmask;
  else t_fallback_sigmask = dmask;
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

bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle,
                     int* err_out) {
  // Mirrors the non-frame path of signals.cpp:1722-1731: libc calls
  // sigreturn(NULL, UC_SET_ALT_STACK/UC_RESET_ALT_STACK) to mark the
  // alternate-signal-stack state; trap.cpp answers as a successful syscall.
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
  // A real signal frame only exists after guest signal delivery, which is not
  // implemented on this backend; stop honestly instead of faking a restore.
  std::fprintf(stderr, "x86_64 host: idroid::guest_sigreturn frame restore not implemented\n");
  std::fflush(stderr);
  std::abort();
}

void set_dispatchqueue_offset(uint64_t off) {
  g_dispatchqueue_offset.store(off, std::memory_order_relaxed);
}

void translated_signal_stop(const char* kind, int dsig) {
  std::fprintf(stderr, "stop=SIGNAL_DELIVERY kind=%s signal=%d (guest signal delivery is not implemented on the x86_64 translated backend)\n",
               kind, dsig);
  std::fflush(stderr);
  std::abort();
}

}  // namespace idroid
