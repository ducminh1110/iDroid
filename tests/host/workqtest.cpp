// SPDX-License-Identifier: GPL-3.0-or-later

// Native Linux/Android host test for kernel/threads.cpp workqueues (no firmware):
// 1. Fork while the parent's event manager is serving a kevent; child gets its own manager.
// 2. Non-workqueue threads calling WQOPS_THREAD_*_RETURN get EINVAL rather than fatal().
// 3. A worker whose TSD thread port is deallocated and restored by thread_self_trap parks,
//    restores a send right to its kThread object when needed, and restarts on reuse without fatal().
// 4. A workloop servicer whose thread port changes mid-upcall rebinds the workloop servicer
//    and continues draining ready events on WQOPS_THREAD_WORKLOOP_RETURN.
// 5. Repeated drop-and-return cycles (with and without thread_self_trap) reuse the worker's
//    underlying kThread port so processor_set_counts and port-name usage stay bounded.
#include <poll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>

#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/ipc.h"
#include "../../kernel/kevent.h"
#include "../../kernel/log.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/vm.h"

namespace idroid {
char g_exe_path[1024];  // the test replaces kernel/main.cpp
}

namespace {

int events[2];
int ctl_pipe[2];

struct Event {
  uint64_t id;
  int16_t filter;
  uint16_t flags;
  int32_t qos;
  uint64_t udata;
  uint32_t fflags, xflags;
  uint64_t data, ext[4];
};

// Raw Linux syscalls safe to issue from guest upcalls (where TPIDR_EL0 is ThreadHost*).
void linux_write(int fd, const void* buf, size_t n) {
  register long x0 asm("x0") = fd;
  register const void* x1 asm("x1") = buf;
  register size_t x2 asm("x2") = n;
  register long x8 asm("x8") = SYS_write;
  asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}

void linux_read(int fd, void* buf, size_t n) {
  register long x0 asm("x0") = fd;
  register void* x1 asm("x1") = buf;
  register size_t x2 asm("x2") = n;
  register long x8 asm("x8") = SYS_read;
  asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
}

// Invokes a Darwin trap from inside a guest upcall through idroid_fast_svc_entry.
uint64_t guest_darwin_trap(int64_t nr, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
                           uint64_t a3 = 0) {
  static_assert(__builtin_offsetof(idroid::ThreadHost, fast_uc) +
                    __builtin_offsetof(ucontext_t, uc_mcontext) +
                    __builtin_offsetof(mcontext_t, pc) ==
                1048);
  register uint64_t x0 asm("x0") = a0;
  register uint64_t x1 asm("x1") = a1;
  register uint64_t x2 asm("x2") = a2;
  register uint64_t x3 asm("x3") = a3;
  register int64_t x16 asm("x16") = nr;
  asm volatile(
      "mrs x17, tpidr_el0\n"
      "str x15, [x17, #64]\n"
      "str x16, [x17, #72]\n"
      "adr x15, 1f\n"
      "str x15, [x17, #1048]\n"
      "b idroid_fast_svc_entry\n"
      "1:\n"
      : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x16)
      :
      : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x17", "cc",
        "memory");
  return x0;
}

// The workqueue upcall runs as guest code, without host libc's thread pointer.
// Send the event's ident back through the pipe and stay in the upcall.
[[noreturn]] void manager(uint64_t, uint64_t, uint64_t, const uint64_t* list, uint64_t flags,
                          uint64_t n) {
  if (n == 1 && (flags & 0x00100000 /* WQ_FLAG_THREAD_EVENT_MANAGER */)) {
    linux_write(events[1], list, sizeof(*list));
  }
  for (;;) asm volatile("wfe");
}

bool delivered(uint64_t ident) {
  // kevent_qos_s (kernel/kevent.cpp): EVFILT_USER, EV_ADD | EV_ONESHOT,
  // _PTHREAD_PRIORITY_EVENT_MANAGER_FLAG, NOTE_TRIGGER.
  Event ev{ident, -10, 0x11, 0x02000000, 0, 0x01000000, 0, 0, {}};
  idroid::kevent::workq_apply(reinterpret_cast<uint64_t>(&ev), 1);
  pollfd p{events[0], POLLIN, 0};
  uint64_t got = 0;
  if (poll(&p, 1, 2000) == 1 && read(events[0], &got, sizeof got) == sizeof got && got == ident)
    return true;
  fprintf(stderr, "manager event %llu not delivered (pending: %d)\n",
          static_cast<unsigned long long>(ident), idroid::kevent::workq_pending(true));
  return false;
}

struct WorkerReport {
  uint32_t step;
  uint32_t kport;
  uint32_t self_port;
  uint32_t tsd_port;
};

[[noreturn]] void remint_worker_upcall(uint64_t self, uint64_t kport, uint64_t, const uint64_t*,
                                       uint64_t flags, uint64_t) {
  using namespace idroid::gen;
  const uint32_t tsd_port = *reinterpret_cast<const uint32_t*>(self + 16 + 8);
  const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
  if (!(flags & 0x00020000 /* WQ_FLAG_THREAD_REUSE */)) {
    // Drop initial TSD send right, force M_thread_self_trap to mint a new port name (changing
    // th->thread_port while w->port had the old name), then drop that send right too.
    guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
    uint32_t p2 =
        static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
    guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, p2);
    WorkerReport rep{1, static_cast<uint32_t>(kport), p2, tsd_port};
    linux_write(events[1], &rep, sizeof rep);
    guest_darwin_trap(B_workq_kernreturn, 0x004 /* WQOPS_THREAD_RETURN */);
  }
  uint32_t live =
      static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
  WorkerReport rep{2, static_cast<uint32_t>(kport), live, tsd_port};
  linux_write(events[1], &rep, sizeof rep);
  for (;;) asm volatile("wfe");
}

bool test_worker_reminted_port() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(remint_worker_upcall), 16384, 16, 8};
  ThreadHost* th = thread_prepare();
  ucontext_t uc{};
  trap::Ctx ctx{&uc, th};

  // Non-workqueue threads (with a valid ThreadHost*) calling WQOPS_THREAD_*_RETURN get EINVAL
  // rather than fatal().
  const uint64_t ret_ops[] = {0x004, 0x040, 0x100};
  for (uint64_t op : ret_ops) {
    uint64_t a[4] = {op, 0, 0, 0};
    if (threads::workq_kernreturn(ctx, a).err != darwin::EINVAL_) {
      fprintf(stderr, "non-worker workq_kernreturn(%#llx) did not return EINVAL\n",
              static_cast<unsigned long long>(op));
      return false;
    }
  }

  // Request an overcommit worker; after upcall #1 drops/re-mints its port and calls
  // WQOPS_THREAD_RETURN, issue follow-up requests until a parked worker is reused (step 2).
  uint64_t req[4] = {0x020 /* WQOPS_QUEUE_REQTHREADS */, 0, 1, 0x80000400ull};
  if (threads::workq_kernreturn(ctx, req).err != 0) return false;

  pollfd p{events[0], POLLIN, 0};
  bool saw_step1 = false;
  bool saw_step2 = false;
  for (int tries = 0; tries < 64 && !saw_step2; ++tries) {
    if (saw_step1) {
      if (threads::workq_kernreturn(ctx, req).err != 0) return false;
    }
    int pr = poll(&p, 1, saw_step1 ? 50 : 2000);
    if (pr < 0) return false;
    if (pr == 0) {
      if (!saw_step1) {
        fprintf(stderr, "timed out waiting for worker upcall #1\n");
        return false;
      }
      continue;
    }
    WorkerReport rep{};
    if (read(events[0], &rep, sizeof rep) != sizeof rep) return false;
    if (rep.step == 1) {
      if (!rep.kport || rep.tsd_port != rep.kport || !rep.self_port ||
          rep.self_port == rep.kport) {
        fprintf(stderr, "unexpected upcall #1 ports: kport=%#x self=%#x tsd=%#x\n", rep.kport,
                rep.self_port, rep.tsd_port);
        return false;
      }
      saw_step1 = true;
    } else if (rep.step == 2) {
      if (!rep.kport || rep.tsd_port != rep.kport || rep.self_port != rep.kport) {
        fprintf(stderr, "unexpected reused upcall #2 ports: kport=%#x self=%#x tsd=%#x\n",
                rep.kport, rep.self_port, rep.tsd_port);
        return false;
      }
      saw_step2 = true;
    } else {
      return false;
    }
  }
  if (!saw_step1 || !saw_step2) {
    fprintf(stderr, "reused worker upcall #2 never observed (step1=%d step2=%d)\n", saw_step1,
            saw_step2);
    return false;
  }
  return true;
}

[[noreturn]] void workloop_rebind_upcall(uint64_t, uint64_t kport, uint64_t, const uint64_t* list,
                                         uint64_t flags, uint64_t n) {
  using namespace idroid::gen;
  if (n >= 1 && (flags & 0x00400000 /* WQ_FLAG_THREAD_WORKLOOP */)) {
    uint64_t ident = list[0];
    if (ident == 10) {
      const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
      guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
      (void)guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap));
      linux_write(events[1], &ident, sizeof ident);
      char go = 0;
      linux_read(ctl_pipe[0], &go, 1);
      guest_darwin_trap(B_workq_kernreturn, 0x100 /* WQOPS_THREAD_WORKLOOP_RETURN */, 0, 0);
    }
    linux_write(events[1], &ident, sizeof ident);
  }
  for (;;) asm volatile("wfe");
}

bool test_workloop_servicer_rebind() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(workloop_rebind_upcall), 16384, 16, 8};
  ucontext_t uc{};
  trap::Ctx ctx{&uc, current_thread()};

  constexpr uint64_t kWlId = 0x7777;
  Event ev10{10, -10 /* EVFILT_USER */, 0x11 /* EV_ADD|EV_ONESHOT */, 0x400, 0,
             0x01000000 /* NOTE_TRIGGER */, 0, 0, {}};
  uint64_t ka1[8] = {kWlId, reinterpret_cast<uint64_t>(&ev10), 1, 0, 0, 0, 0, 0};
  if (kevent::kevent(ctx, 375, ka1).err != 0) return false;

  pollfd p{events[0], POLLIN, 0};
  uint64_t got = 0;
  if (poll(&p, 1, 2000) != 1 || read(events[0], &got, sizeof got) != sizeof got || got != 10) {
    fprintf(stderr, "workloop event 10 not delivered (got %llu)\n",
            static_cast<unsigned long long>(got));
    return false;
  }

  // Queue event 20 on the same workloop while the servicer (with a re-minted thread port) is
  // still active, then let it return via WQOPS_THREAD_WORKLOOP_RETURN to drain event 20.
  Event ev20{20, -10, 0x11, 0x400, 0, 0x01000000, 0, 0, {}};
  uint64_t ka2[8] = {kWlId, reinterpret_cast<uint64_t>(&ev20), 1, 0, 0, 0, 0, 0};
  if (kevent::kevent(ctx, 375, ka2).err != 0) return false;
  char go = 1;
  if (write(ctl_pipe[1], &go, 1) != 1) return false;

  got = 0;
  if (poll(&p, 1, 2000) != 1 || read(events[0], &got, sizeof got) != sizeof got || got != 20) {
    fprintf(stderr, "workloop event 20 not drained after servicer port rebind (got %llu)\n",
            static_cast<unsigned long long>(got));
    return false;
  }
  return true;
}

constexpr uint32_t kDropCycles = 16;

[[noreturn]] void bounded_drop_upcall(uint64_t self, uint64_t kport, uint64_t, const uint64_t* list,
                                      uint64_t flags, uint64_t n) {
  using namespace idroid::gen;
  if (n >= 1 && (flags & 0x00400000 /* WQ_FLAG_THREAD_WORKLOOP */)) {
    const uint32_t step = static_cast<uint32_t>(list[0]);
    const uint32_t tsd_port = *reinterpret_cast<const uint32_t*>(self + 16 + 8);
    const uint32_t reused = (flags & 0x00020000 /* WQ_FLAG_THREAD_REUSE */) ? 1u : 0u;
    WorkerReport rep{step, static_cast<uint32_t>(kport), reused, tsd_port};
    linux_write(events[1], &rep, sizeof rep);
    if (step < kDropCycles) {
      char go = 0;
      linux_read(ctl_pipe[0], &go, 1);
      const uint64_t task = guest_darwin_trap(-static_cast<int64_t>(M_task_self_trap));
      guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, kport);
      if ((step & 1u) == 0) {
        // Alternate pure drop-and-return with drop + thread_self_trap + drop.
        uint32_t p2 =
            static_cast<uint32_t>(guest_darwin_trap(-static_cast<int64_t>(M_thread_self_trap)));
        guest_darwin_trap(-static_cast<int64_t>(M__kernelrpc_mach_port_deallocate_trap), task, p2);
      }
      guest_darwin_trap(B_workq_kernreturn, 0x100 /* WQOPS_THREAD_WORKLOOP_RETURN */, 0, 0);
    }
  }
  for (;;) asm volatile("wfe");
}

bool test_repeated_drop_bounded_ports() {
  using namespace idroid;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(bounded_drop_upcall), 16384, 16, 8};
  ucontext_t uc{};
  trap::Ctx ctx{&uc, current_thread()};

  constexpr uint64_t kWlId = 0x8888;
  auto trigger = [&](uint64_t ident) {
    Event ev{ident, -10 /* EVFILT_USER */, 0x11 /* EV_ADD|EV_ONESHOT */, 0x400, 0,
             0x01000000 /* NOTE_TRIGGER */, 0, 0, {}};
    uint64_t ka[8] = {kWlId, reinterpret_cast<uint64_t>(&ev), 1, 0, 0, 0, 0, 0};
    return kevent::kevent(ctx, 375, ka).err == 0;
  };
  if (!trigger(1)) return false;

  pollfd p{events[0], POLLIN, 0};
  WorkerReport rep{};
  if (poll(&p, 1, 2000) != 1 || read(events[0], &rep, sizeof rep) != sizeof rep || rep.step != 1 ||
      !rep.kport || rep.tsd_port != rep.kport) {
    fprintf(stderr, "bounded-drop step 1 failed: step=%u kport=%#x tsd=%#x\n", rep.step, rep.kport,
            rep.tsd_port);
    return false;
  }

  const uint64_t orig_key = ipc::kobject_key(rep.kport, mig::Kobj::kThread);
  if (!orig_key) {
    fprintf(stderr, "bounded-drop step 1 kport %#x has no kThread key\n", rep.kport);
    return false;
  }
  uint32_t tasks0 = 0, threads0 = 0, tsize0 = 0, inuse0 = 0;
  ipc::processor_set_counts(tasks0, threads0);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize0, inuse0)) return false;

  uint32_t prev_kport = rep.kport;
  for (uint32_t step = 2; step <= kDropCycles; ++step) {
    if (!trigger(step)) return false;
    char go = 1;
    if (write(ctl_pipe[1], &go, 1) != 1) return false;
    rep = {};
    if (poll(&p, 1, 2000) != 1 || read(events[0], &rep, sizeof rep) != sizeof rep) {
      fprintf(stderr, "bounded-drop timed out at step %u\n", step);
      return false;
    }
    if (rep.step != step || !rep.kport || rep.tsd_port != rep.kport || rep.self_port != 1 ||
        rep.kport == prev_kport) {
      fprintf(stderr, "bounded-drop step %u mismatch: kport=%#x prev=%#x tsd=%#x reused=%u\n", step,
              rep.kport, prev_kport, rep.tsd_port, rep.self_port);
      return false;
    }
    if (ipc::kobject_key(rep.kport, mig::Kobj::kThread) != orig_key) {
      fprintf(stderr, "bounded-drop step %u allocated a different kThread object\n", step);
      return false;
    }
    prev_kport = rep.kport;
  }

  uint32_t tasks1 = 0, threads1 = 0, tsize1 = 0, inuse1 = 0;
  ipc::processor_set_counts(tasks1, threads1);
  if (!ipc::port_space_basic_info(ipc::current_task(), tsize1, inuse1)) return false;
  if (threads1 != threads0 || inuse1 != inuse0) {
    fprintf(stderr, "bounded-drop leaked ports: threads %u->%u inuse %u->%u\n", threads0, threads1,
            inuse0, inuse1);
    return false;
  }
  return true;
}

bool run_in_fork(bool (*fn)()) {
  auto child = idroid::proc::fork();
  if (child.err) return false;
  if (child.v1) _exit(fn() ? 0 : 1);
  int status = 0;
  return wait(&status) >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

int main() {
  using namespace idroid;
  if (pipe(events) != 0 || pipe(ctl_pipe) != 0) return 1;
  log_init();
  shm::init();
  ipc::init(1);
  proc::init_first(1);
  vm::reserve_all();
  commpage::install();
  if (!run_in_fork(test_worker_reminted_port)) return 1;
  if (!run_in_fork(test_workloop_servicer_rebind)) return 1;
  if (!run_in_fork(test_repeated_drop_bounded_ports)) return 1;
  threads::g_reg = {0, reinterpret_cast<uint64_t>(manager), 16384, 16, 8};
  if (!delivered(1)) return 1;
  auto child = proc::fork();
  if (child.err) return 1;
  if (child.v1) _exit(delivered(2) ? 0 : 1);
  int status;
  if (wait(&status) < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
  puts("workqueue: parent and child both received their manager event");
  return 0;
}
