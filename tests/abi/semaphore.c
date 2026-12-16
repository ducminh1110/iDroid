// SPDX-License-Identifier: GPL-3.0-or-later

// Mach semaphores: the answers of create, wait, signal and destroy, with nobody waiting.
#include <mach/mach.h>
#include <mach/semaphore.h>

#include "abi.h"

int main(void) {
  mach_port_t self = mach_task_self();
  const mach_timespec_t now = {0, 0};
  semaphore_t sem = MACH_PORT_NULL;
  REC("create value -1", "kr=%d", semaphore_create(self, &sem, SYNC_POLICY_FIFO, -1));
  // Which policies there are.
  static const int policies[] = {1, 2, 3, 4, 5, 6, 7, 8, 16, 99, -1};
  for (unsigned i = 0; i < sizeof policies / sizeof policies[0]; ++i) {
    char key[32];
    snprintf(key, sizeof key, "create policy %d", policies[i]);
    semaphore_t s = MACH_PORT_NULL;
    kern_return_t kr = semaphore_create(self, &s, policies[i], 0);
    REC(key, "kr=%d", kr);
    if (!kr) semaphore_destroy(self, s);
  }
  REC("create value 0", "kr=%d", semaphore_create(self, &sem, SYNC_POLICY_FIFO, 0));
  REC("timedwait at 0", "kr=%d", semaphore_timedwait(sem, now));
  REC("signal", "kr=%d", semaphore_signal(sem));
  REC("timedwait at 1", "kr=%d", semaphore_timedwait(sem, now));
  REC("signal_all, nobody waiting", "kr=%d", semaphore_signal_all(sem));
  REC("timedwait after signal_all", "kr=%d", semaphore_timedwait(sem, now));
  // A failed lookup must not change the other semaphore. Use a separate
  // semaphore for each side so the records also show which one was signaled.
  semaphore_t other = MACH_PORT_NULL;
  semaphore_create(self, &other, SYNC_POLICY_FIFO, 0);
  REC("wait_signal invalid wait", "kr=%d", semaphore_wait_signal(self, other));
  REC("after invalid wait", "kr=%d", semaphore_timedwait(other, now));
  REC("wait_signal invalid signal", "kr=%d", semaphore_timedwait_signal(sem, self, now));
  REC("wait_signal both invalid", "kr=%d", semaphore_timedwait_signal(self, MACH_PORT_NULL, now));
  REC("wait_signal poll", "kr=%d", semaphore_timedwait_signal(sem, other, now));
  REC("after wait_signal poll", "kr=%d", semaphore_timedwait(other, now));
  REC("wait_signal poll same", "kr=%d", semaphore_timedwait_signal(sem, sem, now));
  REC("after wait_signal poll same", "kr=%d", semaphore_timedwait(sem, now));
  const mach_timespec_t bad = {0, 1000000000};
  semaphore_signal(sem);
  REC("timedwait bad nanoseconds", "kr=%d", semaphore_timedwait(sem, bad));
  REC("wait_signal bad nanoseconds", "kr=%d", semaphore_timedwait_signal(sem, other, bad));
  REC("bad time before lookup", "kr=%d", semaphore_timedwait_signal(self, MACH_PORT_NULL, bad));
  REC("after bad time wait side", "kr=%d", semaphore_timedwait(sem, now));
  REC("after bad time signal side", "kr=%d", semaphore_timedwait(other, now));
  semaphore_destroy(self, other);

  // Names that are no semaphore, by the right they hold.
  REC("signal a port that is no semaphore", "kr=%d", semaphore_signal(self));
  REC("signal_all a port that is no semaphore", "kr=%d", semaphore_signal_all(self));
  REC("timedwait on a port that is no semaphore", "kr=%d", semaphore_timedwait(self, now));
  mach_port_t recv = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &recv);
  REC("signal a receive right alone", "kr=%d", semaphore_signal(recv));
  REC("signal_all a receive right alone", "kr=%d", semaphore_signal_all(recv));
  REC("timedwait on a receive right alone", "kr=%d", semaphore_timedwait(recv, now));
  mach_port_insert_right(self, recv, recv, MACH_MSG_TYPE_MAKE_SEND);
  REC("signal a receive right with a send right", "kr=%d", semaphore_signal(recv));
  mach_port_t set = MACH_PORT_NULL;
  mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &set);
  REC("signal a port set", "kr=%d", semaphore_signal(set));
  REC("signal no name", "kr=%d", semaphore_signal(MACH_PORT_NULL));
  REC("signal a name that is none", "kr=%d", semaphore_signal(0x7fff03));
  REC("timedwait on a name that is none", "kr=%d", semaphore_timedwait(0x7fff03, now));

  // (What a waiter is woken with, by signal_all and by destroy, is not recorded here: nothing
  // tells this program that a thread has reached its wait. tests/guest/semshare.c checks it.)
  REC("destroy", "kr=%d", semaphore_destroy(self, sem));
  REC("signal a destroyed one", "kr=%d", semaphore_signal(sem));
  REC("destroy again", "kr=%d", semaphore_destroy(self, sem));
  ABI_END();
  return 0;
}
