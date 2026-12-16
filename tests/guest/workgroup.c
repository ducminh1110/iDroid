// SPDX-License-Identifier: GPL-3.0-or-later

// Work groups and thread policies, as CoreAudio uses them when the audio server starts:
// a work group is a work interval in the kernel with a port that names it (libdispatch
// traps if the port does not answer as one), and thread_policy_get's "default" flag tells
// a real-time thread from an ordinary one (the HAL asks before changing an I/O context).
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <os/workgroup.h>
#include <pthread.h>
#include <stdio.h>

// Not in the iOS SDK's headers.
extern int wg_copy_port(os_workgroup_t wg, mach_port_t* out) __asm("_os_workgroup_copy_port");
extern os_workgroup_t wg_create_with_port(const char* name, mach_port_t port) __asm("_os_workgroup_create_with_port");
extern os_workgroup_t os_workgroup_interval_create_with_workload_id(const char* name, const char* workload_id,
                                                                    os_clockid_t clock, os_workgroup_attr_t attr);

static int bad;
static void check(int ok, const char* what) {
  printf("  %s: %s\n", what, ok ? "ok" : "WRONG");
  bad += !ok;
}

static void* member(void* p) {
  os_workgroup_join_token_s token;
  int r = os_workgroup_join((os_workgroup_t)p, &token);
  check(r == 0, "a thread joins the work group");
  if (r == 0) os_workgroup_leave((os_workgroup_t)p, &token);
  return NULL;
}

int main(void) {
  os_workgroup_t wg = os_workgroup_interval_create_with_workload_id("test", "com.apple.coreaudio.hal.iothread",
                                                                    OS_CLOCK_MACH_ABSOLUTE_TIME, NULL);
  check(wg != NULL, "work group with a workload id");
  if (wg) {
    check(os_workgroup_max_parallel_threads(wg, NULL) >= 1, "max parallel threads");
    mach_port_t port = MACH_PORT_NULL;
    check(wg_copy_port(wg, &port) == 0 && MACH_PORT_VALID(port), "its port");
    check(wg_create_with_port("copy", port) != NULL, "a work group from the port");
    check(wg_create_with_port("not one", mach_task_self()) == NULL, "none from a port that is no work interval");
    pthread_t t;
    pthread_create(&t, NULL, member, wg);
    pthread_join(t, NULL);
  }

  // An ordinary thread: timeshare, and not "the default" (which THREAD_EXTENDED_POLICY
  // reports only for real-time threads); its time constraint is the default one.
  mach_port_t self = mach_thread_self();
  boolean_t is_default = FALSE;
  mach_msg_type_number_t n = THREAD_EXTENDED_POLICY_COUNT;
  thread_extended_policy_data_t ex = {9};
  kern_return_t kr = thread_policy_get(self, THREAD_EXTENDED_POLICY, (thread_policy_t)&ex, &n, &is_default);
  check(kr == KERN_SUCCESS && n == THREAD_EXTENDED_POLICY_COUNT && ex.timeshare == 1 && !is_default,
        "extended policy: timeshare, not default");
  is_default = FALSE;
  n = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
  thread_time_constraint_policy_data_t tc = {9, 9, 9, 9};
  kr = thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc, &n, &is_default);
  check(kr == KERN_SUCCESS && n == THREAD_TIME_CONSTRAINT_POLICY_COUNT && is_default && tc.period == 0 && tc.preemptible == 1,
        "time constraint: the default");
  n = 4;
  int words[4];
  check(thread_policy_get(self, 99, (thread_policy_t)words, &n, &is_default) == KERN_INVALID_ARGUMENT, "unknown flavor refused");

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
