// SPDX-License-Identifier: GPL-3.0-or-later

// A dispatch_once token becomes ~0L, "done for everybody", when it is called again later.
// libdispatch waits for the commpage's CPU quiescent counter to move before it says so, and
// some code trusts only that value: a singleton made on the main queue is made there with
// dispatch_sync when the token is anything else, which hangs while the main thread waits for
// the caller (the keyboard's kbd, typing in Russian).
#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static dispatch_once_t token;
static int made;

static uint64_t counter(void) {
  return *(volatile uint64_t*)0xFFFFFC180;  // _COMM_PAGE_CPU_QUIESCENT_COUNTER
}

static int made_once(void) {
  // Not dispatch_once(): the header's inline form looks at the token before it calls.
  (dispatch_once)(&token, ^{ ++made; });
  return __atomic_load_n(&token, __ATOMIC_ACQUIRE) == ~0L;
}

int main(void) {
  const uint64_t before = counter();
  int done = made_once(), calls = 1;
  while (!done && calls < 200) {
    usleep(5000);
    done = made_once();
    ++calls;
  }
  int bad = 0;
  if (made != 1) { printf("the block ran %d times\n", made); bad = 1; }
  if (!done) { printf("token %#lx after %d calls\n", (long)token, calls); bad = 1; }
  if (counter() == before) { printf("the quiescent counter stays at %llu\n", (unsigned long long)before); bad = 1; }

  // The shape of the hang: the main thread waits for a thread that needs the singleton.
  dispatch_semaphore_t answered = dispatch_semaphore_create(0);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
    if (__atomic_load_n(&token, __ATOMIC_ACQUIRE) != ~0L) dispatch_sync(dispatch_get_main_queue(), ^{ made_once(); });
    dispatch_semaphore_signal(answered);
  });
  if (dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
    printf("the main thread and a singleton's reader wait for each other\n");
    bad = 1;
  }
  if (!bad) printf("done\n");
  return bad;
}
