// SPDX-License-Identifier: GPL-3.0-or-later

// Guest threads: pthreads (bsdthread_create/terminate) and the workqueue
// (workq_kernreturn), each a host thread running guest code natively.
#pragma once
#include <cstdint>
#include <ucontext.h>

#include "trap.h"

namespace idroid::threads {

struct GuestRegs {
  uint64_t x[8];
  uint64_t sp, pc, x18;
};

// Values from bsdthread_register.
struct Registration {
  uint64_t thread_start, wqthread, pthread_size;
  uint64_t dispatchqueue_offset;
  uint32_t tsd_offset;
  uint32_t mach_thread_self_offset;  // the kernel stores the thread port in this TSD slot
};
extern Registration g_reg;

// Publishes a guest thread's port before returning, or returns a host pthread error.
// `suspended`: the thread waits for thread_resume before it runs guest code (PTHREAD_START_SUSPENDED).
int spawn(const GuestRegs& r, uint32_t thread_port, bool suspended = false);

trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a);
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a);
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a);

// In a new process (fork) or after exec: forget the workqueue and workers of
// the old image (their host threads are gone).
void reset_after_fork();
// exec: other guest threads of the process end.
void kill_others();

// iOS's quality of service as the host's niceness (--no-qos-nice: off): a workqueue thread
// serving background or maintenance work runs at nice +6, utility at +2, the rest at the
// process's own; and a thread that sets PRIO_DARWIN_BG on itself goes to +6 until it clears
// it. Under load the screen's threads (backboardd's render server, the apps' main threads)
// then get the processors before iOS's indexers and analysers.
extern bool g_qos_nice;
// main: the niceness the process started with, and whether it may go back to it.
void qos_nice_init();
// The calling thread's niceness for XNU thread QoS `qos` (1 maintenance .. 6 user
// interactive; 0: none, the process's own).
void qos_nice_apply(uint32_t qos);
// The calling thread is background (setpriority PRIO_DARWIN_THREAD, PRIO_DARWIN_BG) or not.
void qos_nice_background(bool background);

// The workqueue kqueue has deliverable events: make sure a worker will collect them.
void kevent_request(bool manager);
// A workloop has events or a thread request: make sure a thread will serve it.
void workloop_request(uint64_t id, int32_t qos);

}  // namespace idroid::threads
