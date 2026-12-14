// SPDX-License-Identifier: GPL-3.0-or-later

// thread_get_state: what flavors 1, 6 and 17 (arm_neon_state64, the FP/SIMD state) answer
// for a suspended thread, and what a buffer short of the flavor's count costs. Flavor 17
// is what a runtime that stops the world asks for (the .NET runtime refuses to run without
// it): 32 value registers, fpsr, fpcr, and two zero words of tail padding.

#include <mach/mach.h>
#include <mach/thread_act.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>

#include "abi.h"

static _Atomic int ready, go;
static thread_act_t g_th;

static void* worker(void* arg) {
  (void)arg;
  g_th = mach_thread_self();
  unsigned v[128];
  for (unsigned n = 0; n < 128; ++n) v[n] = 0x5A0000 + n;
  // Load the pattern into v0..v31, set the status pair, and then spin without a
  // single call or svc until told to go: whatever the suspend signal interrupts
  // is this pure user code, whose NEON state is exactly the pattern (XNU
  // snapshots the registers directly; ikernel has to recover them from the
  // signal frame it builds). FZ is bit 24 of FPCR, a field every Armv8
  // implementation writes back as written; it is the same bit
  // tests/guest/isa.c exercises for its flush-to-zero check.
  register const unsigned* p = v;
  unsigned go_flag;
  __asm__ volatile(
      "ld1 {v0.16b - v3.16b}, [%[p]], #64\n\t"
      "ld1 {v4.16b - v7.16b}, [%[p]], #64\n\t"
      "ld1 {v8.16b - v11.16b}, [%[p]], #64\n\t"
      "ld1 {v12.16b - v15.16b}, [%[p]], #64\n\t"
      "ld1 {v16.16b - v19.16b}, [%[p]], #64\n\t"
      "ld1 {v20.16b - v23.16b}, [%[p]], #64\n\t"
      "ld1 {v24.16b - v27.16b}, [%[p]], #64\n\t"
      "ld1 {v28.16b - v31.16b}, [%[p]]\n\t"
      "msr fpsr, %[fpsr]\n\t"
      "msr fpcr, %[fpcr]\n\t"
      // Leave x0 and x1 deterministic: mach_thread_self() left the port name in
      // x0, and the snapshot the suspend takes must match the kept record, which
      // says 0 0, on every run and every kernel.
      "mov x0, #0\n\t"
      "mov x1, #0\n\t"
      // Publish readiness with release ordering, so g_th is visible before the
      // main thread sees ready and suspends a valid port.
      "stlr %w[one], [%[ready_p]]\n\t"
      "1: ldar %w[go_flag], [%[go_p]]\n\t"
      "cbz %w[go_flag], 1b\n\t"
      : [p] "+r"(p), [go_flag] "=&r"(go_flag)
      : [one] "r"(1), [fpsr] "r"(0x8000000ul), [fpcr] "r"(1ul << 24),
        [ready_p] "r"(&ready), [go_p] "r"(&go)
      : "memory", "x0", "x1", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9",
        "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19",
        "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29",
        "v30", "v31");
  return 0;
}

static void ask(thread_act_t th, uint32_t flavor, uint32_t want) {
  static uint32_t buf[300];
  memset(buf, 0xBE, sizeof buf);
  uint32_t count = want;
  kern_return_t kr = thread_get_state(th, flavor, (thread_state_t)buf, &count);
  char key[40];
  snprintf(key, sizeof key, "flavor %u in %u words", flavor, want);
  REC(key, "kr=%d count=%u first=%#llx", kr, count, *(unsigned long long*)buf);
}

int main(void) {
  pthread_t t;
  pthread_create(&t, 0, worker, 0);
  while (!ready) sched_yield();
  REC("suspend", "kr=%d", thread_suspend(g_th));

  // Flavor 6, the integer state the kernel already answered: head pair, pc, flags.
  static uint32_t st6[80];
  uint32_t c6 = 68;
  kern_return_t kr = thread_get_state(g_th, ARM_THREAD_STATE64, (thread_state_t)st6, &c6);
  REC("flavor 6", "kr=%d count=%u", kr, c6);
  if (!kr) {
    REC("flavor 6 head", "%u %u", st6[0], st6[1]);
    // The PC occupies the 33rd 64-bit slot of the state (after x0..x28, fp, lr
    // and sp), i.e. words 64 and 65 of the uint32_t array; st6[32] would read
    // the low half of x16.
    REC("flavor 6 pc is set", "%d", st6[64] != 0 || st6[65] != 0);
  }

  // Flavor 1, the same state with the flavor/count pair in front.
  static uint32_t st1[80];
  uint32_t c1 = 70;
  kr = thread_get_state(g_th, 1, (thread_state_t)st1, &c1);
  REC("flavor 1", "kr=%d count=%u", kr, c1);
  if (!kr) REC("flavor 1 head", "%u %u", st1[0], st1[1]);

  // Flavor 17: the registers the worker wrote, fpsr/fpcr, and the tail pad.
  static uint32_t st17[136];
  memset(st17, 0xBE, sizeof st17);
  uint32_t c17 = 132;
  kr = thread_get_state(g_th, ARM_NEON_STATE64, (thread_state_t)st17, &c17);
  REC("flavor 17", "kr=%d count=%u", kr, c17);
  if (!kr) {
    REC("flavor 17 v0", "%#llx", *(unsigned long long*)&st17[0]);
    REC("flavor 17 v1", "%#llx", *(unsigned long long*)&st17[4]);
    REC("flavor 17 v8", "%#llx", *(unsigned long long*)&st17[32]);
    REC("flavor 17 v31", "%#llx", *(unsigned long long*)&st17[124]);
    REC("flavor 17 fpsr", "%#x", st17[128]);
    REC("flavor 17 fpcr", "%#x", st17[129]);
    REC("flavor 17 tail", "%u %u", st17[130], st17[131]);
  }

  // A word short is refused, the caller's buffer and count untouched.
  ask(g_th, ARM_NEON_STATE64, 131);
  // Self, one word short: refused alike.
  ask(mach_thread_self(), ARM_NEON_STATE64, 130);
  // More room than the flavor needs: the answer is the flavor's count anyway.
  ask(g_th, ARM_NEON_STATE64, 200);
  // A flavor there is no state for.
  ask(g_th, 99, 70);

  thread_resume(g_th);
  go = 1;
  pthread_join(t, 0);
  ABI_END();
  return 0;
}
