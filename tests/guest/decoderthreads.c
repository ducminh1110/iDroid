// SPDX-License-Identifier: GPL-3.0-or-later

// Video decoders ask for a worker's scheduling info immediately after pthread_create.
#include <mach/mach.h>
#include <mach/policy.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static void* worker(void* arg) {
  atomic_int* stop = arg;
  while (!atomic_load(stop)) usleep(1000);
  return NULL;
}

static int query(thread_t port, int flavor, mach_msg_type_number_t count) {
  thread_info_data_t info;
  return thread_info(port, flavor, info, &count);
}

int main(void) {
  for (int i = 0; i < 64; ++i) {
    atomic_int stop = 0;
    pthread_t t;
    if (pthread_create(&t, NULL, worker, &stop)) return 1;
    // Deliberately no worker handshake: the creator must already have a live port.
    thread_t port = pthread_mach_thread_np(t);
    thread_basic_info_data_t basic = {0};
    policy_timeshare_info_data_t share = {0};
    mach_msg_type_number_t nb = THREAD_BASIC_INFO_COUNT, ns = POLICY_TIMESHARE_INFO_COUNT;
    int br = thread_info(port, THREAD_BASIC_INFO, (thread_info_t)&basic, &nb);
    int sr = thread_info(port, THREAD_SCHED_TIMESHARE_INFO, (thread_info_t)&share, &ns);
    int valid = !br && !sr && nb == THREAD_BASIC_INFO_COUNT && ns == POLICY_TIMESHARE_INFO_COUNT &&
                basic.policy == POLICY_TIMESHARE && !basic.suspend_count &&
                share.base_priority > 0 && share.max_priority >= share.base_priority;
    if (!i) {
      valid = valid &&
          query(port, THREAD_BASIC_INFO, THREAD_BASIC_INFO_COUNT - 1) == KERN_INVALID_ARGUMENT &&
          query(port, THREAD_SCHED_TIMESHARE_INFO, POLICY_TIMESHARE_INFO_COUNT - 1) == KERN_INVALID_ARGUMENT &&
          query(port, -1, THREAD_INFO_MAX) == KERN_INVALID_ARGUMENT;
    }
    atomic_store(&stop, 1);
    if (pthread_join(t, NULL)) return 1;
    if (!valid) {
      printf("iteration %d: basic %d/%u timeshare %d/%u\n", i, br, nb, sr, ns);
      return 1;
    }
  }
  puts("done");
  return 0;
}
