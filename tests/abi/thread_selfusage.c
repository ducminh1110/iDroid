// SPDX-License-Identifier: GPL-3.0-or-later

// BSD thread_selfusage (syscall 482) and Darwin's CLOCK_THREAD_CPUTIME_ID wrappers:
// __thread_selfusage() returns the calling thread's CPU time in Mach timebase ticks
// (never 0, which libsystem_c treats as failure and turns into -1 from clock_gettime).
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <time.h>

#include "abi.h"

typedef uint64_t (*selfusage_fn)(void);

struct PeerResult {
  selfusage_fn fn;
  int gettime_ret;
  int gettime_valid;
  int nsec_nonzero;
  int selfusage_nonzero;
  int selfusage_advances;
};

static uint64_t burn_thread_cpu(uint64_t target_ns) {
  uint64_t start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  uint64_t now = start;
  volatile uint64_t sink = 0;
  for (int i = 0; i < 80000000 && now - start < target_ns; i++) {
    sink += (uint64_t)i * 3ULL + 1ULL;
    if ((i & 0x3FFF) == 0) now = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  }
  return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static void* peer_main(void* arg) {
  struct PeerResult* r = (struct PeerResult*)arg;
  uint64_t u1 = r->fn ? r->fn() : 0;
  struct timespec ts = {0, 0};
  errno = 0;
  r->gettime_ret = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  r->gettime_valid = (r->gettime_ret == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0 &&
                      ts.tv_nsec < 1000000000L && (ts.tv_sec > 0 || ts.tv_nsec > 0));
  uint64_t n1 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  r->nsec_nonzero = n1 > 0;
  r->selfusage_nonzero = u1 > 0;
  (void)burn_thread_cpu(5000000ULL);
  uint64_t u2 = r->fn ? r->fn() : 0;
  r->selfusage_advances = u2 > u1;
  return NULL;
}

int main(void) {
  selfusage_fn selfusage = (selfusage_fn)dlsym(RTLD_DEFAULT, "__thread_selfusage");
  REC("symbol present", "%d", selfusage != NULL);

  mach_timebase_info_data_t tb = {0, 0};
  kern_return_t tb_kr = mach_timebase_info(&tb);
  REC("timebase ok", "%d", tb_kr == KERN_SUCCESS && tb.numer > 0 && tb.denom > 0);

  struct timespec ts1 = {0, 0};
  errno = 0;
  int r1 = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts1);
  REC("clock_gettime self", "r=%d errno=%d", r1, r1 == 0 ? 0 : errno);
  REC("clock_gettime self valid and nonzero", "%d",
      r1 == 0 && ts1.tv_sec >= 0 && ts1.tv_nsec >= 0 && ts1.tv_nsec < 1000000000L &&
          (ts1.tv_sec > 0 || ts1.tv_nsec > 0));

  uint64_t u1 = selfusage ? selfusage() : 0;
  uint64_t n1 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
  REC("selfusage nonzero", "%d", u1 > 0);
  REC("nsec_np nonzero", "%d", n1 > 0);

  uint64_t n2 = burn_thread_cpu(10000000ULL);
  uint64_t u2 = selfusage ? selfusage() : 0;

  struct timespec ts2 = {0, 0};
  errno = 0;
  int r2 = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts2);
  uint64_t ts1_ns = (uint64_t)ts1.tv_sec * 1000000000ULL + (uint64_t)ts1.tv_nsec;
  uint64_t ts2_ns = (uint64_t)ts2.tv_sec * 1000000000ULL + (uint64_t)ts2.tv_nsec;

  REC("selfusage advances", "%d", u2 > u1);
  REC("nsec_np advances", "%d", n2 > n1);
  REC("clock_gettime advances", "%d", r2 == 0 && ts2_ns > ts1_ns);

  uint64_t dn = n2 > n1 ? n2 - n1 : 0;
  uint64_t du = u2 > u1 ? u2 - u1 : 0;
  uint64_t du_ns = tb.denom ? (uint64_t)((__uint128_t)du * tb.numer / tb.denom) : 0;
  REC("selfusage matches timebase", "%d", dn > 0 && du_ns >= dn / 2 && du_ns <= dn * 2);

  struct PeerResult pr = {.fn = selfusage};
  pthread_t th;
  int created = pthread_create(&th, NULL, peer_main, &pr) == 0;
  if (created) pthread_join(th, NULL);
  REC("peer created", "%d", created);
  REC("peer clock_gettime ok", "%d", created && pr.gettime_ret == 0);
  REC("peer clock_gettime valid and nonzero", "%d", created && pr.gettime_valid);
  REC("peer nsec_np nonzero", "%d", created && pr.nsec_nonzero);
  REC("peer selfusage nonzero", "%d", created && pr.selfusage_nonzero);
  REC("peer selfusage advances", "%d", created && pr.selfusage_advances);

  ABI_END();
  return 0;
}
