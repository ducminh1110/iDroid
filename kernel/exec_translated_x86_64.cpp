// SPDX-License-Identifier: GPL-3.0-or-later

// Self-test for the x86_64 translated-execution backend: the five hand-encoded
// ARM64 cases from reports/G.md are run through the idroid-exec C shim, so
// ikernel itself links and executes translated guest code.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ucontext.h>

#include "idroid_exec.h"
#include "trap.h"

namespace {

void le_words(const uint32_t* words, size_t count, uint8_t* out) {
  for (size_t i = 0; i < count; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>(words[i]);
    out[i * 4 + 1] = static_cast<uint8_t>(words[i] >> 8);
    out[i * 4 + 2] = static_cast<uint8_t>(words[i] >> 16);
    out[i * 4 + 3] = static_cast<uint8_t>(words[i] >> 24);
  }
}

int register_words(IdroidExecRuntime* rt, uint64_t base, const uint32_t* words, size_t count) {
  uint8_t bytes[64];
  if (count * 4 > sizeof bytes) return IDROID_EXEC_ERR_INVALID;
  le_words(words, count, bytes);
  return idroid_exec_register_code(rt, base, bytes, count * 4);
}

struct ThreadGuard {
  IdroidExecThread* thread = nullptr;
  ~ThreadGuard() {
    if (thread) idroid_exec_thread_destroy(thread);
  }
};

bool check_case(int case_no, bool ok, const char* expression, int line) {
  if (!ok) {
    std::fprintf(stderr, "CASE %d: check failed at line %d: %s (last_error=%s)\n",
                 case_no, line, expression, idroid_exec_last_error());
  }
  return ok;
}

bool case1_mov_ret(IdroidExecRuntime* rt) {
  bool ok = true;
  // 0xd2800540 = mov x0, #42 ; 0xd65f03c0 = ret x30
  const uint32_t ret_words[] = {0xd2800540u, 0xd65f03c0u};
  int rc = register_words(rt, 0x1000, ret_words, 2);
  ok = check_case(1, rc == IDROID_EXEC_OK, "register ret form", __LINE__) && ok;
  ThreadGuard a;
  rc = idroid_exec_thread_create(&a.thread);
  ok = check_case(1, rc == IDROID_EXEC_OK, "thread create a", __LINE__) && ok;
  uint64_t x0 = 0, pc = 0;
  if (rc == IDROID_EXEC_OK) {
    ok = check_case(1, idroid_exec_set_x(a.thread, 30, 0x2000) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
    ok = check_case(1, idroid_exec_set_pc(a.thread, 0x1000) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
    IdroidExecStop stop{};
    rc = idroid_exec_run(rt, a.thread, 1, 0x2000, 4, &stop);
    ok = check_case(1, rc == IDROID_EXEC_OK, "run ret form", __LINE__) && ok;
    ok = check_case(1, stop.reason == IDROID_EXEC_STOP_ADDRESS, "ret reason", __LINE__) && ok;
    ok = check_case(1, stop.svc_immediate == 0, "ret no svc", __LINE__) && ok;
    ok = check_case(1, idroid_exec_get_x(a.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
    ok = check_case(1, idroid_exec_get_pc(a.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
    ok = check_case(1, x0 == 42, "x0 == 42", __LINE__) && ok;
    ok = check_case(1, pc == 0x2000, "pc == x30", __LINE__) && ok;
  }

  // One instruction with no terminator ends at the input boundary.
  const uint32_t boundary_words[] = {0xd2800540u};
  rc = register_words(rt, 0x1100, boundary_words, 1);
  ok = check_case(1, rc == IDROID_EXEC_OK, "register boundary form", __LINE__) && ok;
  ThreadGuard b;
  rc = idroid_exec_thread_create(&b.thread);
  ok = check_case(1, rc == IDROID_EXEC_OK, "thread create b", __LINE__) && ok;
  if (rc == IDROID_EXEC_OK) {
    ok = check_case(1, idroid_exec_set_pc(b.thread, 0x1100) == IDROID_EXEC_OK, "set pc b", __LINE__) && ok;
    IdroidExecStop stop{};
    rc = idroid_exec_run(rt, b.thread, 1, 0x1104, 4, &stop);
    ok = check_case(1, rc == IDROID_EXEC_OK, "run boundary form", __LINE__) && ok;
    ok = check_case(1, stop.reason == IDROID_EXEC_STOP_ADDRESS, "boundary reason", __LINE__) && ok;
    ok = check_case(1, idroid_exec_get_x(b.thread, 0, &x0) == IDROID_EXEC_OK, "get x0 b", __LINE__) && ok;
    ok = check_case(1, idroid_exec_get_pc(b.thread, &pc) == IDROID_EXEC_OK, "get pc b", __LINE__) && ok;
    ok = check_case(1, x0 == 42 && pc == 0x1104, "boundary x0/pc", __LINE__) && ok;
  }
  return ok;
}

bool case2_sum_loop(IdroidExecRuntime* rt) {
  bool ok = true;
  // mov x0,#0 ; mov x1,#10 ; add x0,x0,x1 ; subs x1,x1,#1 ; b.ne -8
  const uint32_t words[] = {0xd2800000u, 0xd2800141u, 0x8b010000u, 0xf1000421u, 0x54ffffc1u};
  int rc = register_words(rt, 0x1200, words, 5);
  ok = check_case(2, rc == IDROID_EXEC_OK, "register loop", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(2, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return false;
  ok = check_case(2, idroid_exec_set_pc(th.thread, 0x1200) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1214, 1000, &stop);
  ok = check_case(2, rc == IDROID_EXEC_OK, "run loop", __LINE__) && ok;
  ok = check_case(2, stop.reason == IDROID_EXEC_STOP_ADDRESS, "loop reason", __LINE__) && ok;
  uint64_t x0 = 0, x1 = 0, pc = 0;
  uint32_t nzcv = 0;
  ok = check_case(2, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(2, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(2, idroid_exec_get_nzcv(th.thread, &nzcv) == IDROID_EXEC_OK, "get nzcv", __LINE__) && ok;
  ok = check_case(2, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
  ok = check_case(2, x0 == 55 && x1 == 0, "loop x0/x1", __LINE__) && ok;
  ok = check_case(2, (nzcv & (1u << 30)) != 0, "loop Z flag", __LINE__) && ok;
  ok = check_case(2, pc == 0x1214, "loop pc", __LINE__) && ok;
  return ok;
}

bool case3_store_load(IdroidExecRuntime* rt) {
  bool ok = true;
  int rc = idroid_exec_map_memory(rt, 0x10000000u, 0x4000u, nullptr, 0,
                                  IDROID_EXEC_MEM_READ | IDROID_EXEC_MEM_WRITE);
  ok = check_case(3, rc == IDROID_EXEC_OK, "map guest memory", __LINE__) && ok;
  // str x1,[x2] ; ldr x0,[x2] ; ret x30
  const uint32_t words[] = {0xf9000041u, 0xf9400040u, 0xd65f03c0u};
  rc = register_words(rt, 0x1400, words, 3);
  ok = check_case(3, rc == IDROID_EXEC_OK, "register store/load", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(3, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  const uint64_t value = 0x0123456789abcdefull;
  ok = check_case(3, idroid_exec_set_x(th.thread, 30, 0x3000) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(3, idroid_exec_set_x(th.thread, 1, value) == IDROID_EXEC_OK, "set x1", __LINE__) && ok;
  ok = check_case(3, idroid_exec_set_x(th.thread, 2, 0x10000000u) == IDROID_EXEC_OK, "set x2", __LINE__) && ok;
  ok = check_case(3, idroid_exec_set_pc(th.thread, 0x1400) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x3000, 4, &stop);
  ok = check_case(3, rc == IDROID_EXEC_OK, "run store/load", __LINE__) && ok;
  ok = check_case(3, stop.reason == IDROID_EXEC_STOP_ADDRESS, "store/load reason", __LINE__) && ok;
  uint64_t x0 = 0, x1 = 0, pc = 0;
  ok = check_case(3, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(3, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(3, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
  ok = check_case(3, x0 == value && x1 == value, "store/load value", __LINE__) && ok;
  ok = check_case(3, pc == 0x3000, "store/load pc", __LINE__) && ok;
  return ok;
}

bool case4_svc(IdroidExecRuntime* rt) {
  bool ok = true;
  // mov x16,#4 ; mov x0,#7 ; svc #0x80 ; add x2,x0,#1 ; ret x30
  const uint32_t words[] = {0xd2800090u, 0xd28000e0u, 0xd4001001u, 0x91000402u, 0xd65f03c0u};
  int rc = register_words(rt, 0x1600, words, 5);
  ok = check_case(4, rc == IDROID_EXEC_OK, "register svc", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(4, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  ok = check_case(4, idroid_exec_set_x(th.thread, 30, 0x1800) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(4, idroid_exec_set_pc(th.thread, 0x1600) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1800, 8, &stop);
  ok = check_case(4, rc == IDROID_EXEC_OK, "run to svc", __LINE__) && ok;
  ok = check_case(4, stop.reason == IDROID_EXEC_STOP_SVC, "svc reason", __LINE__) && ok;
  ok = check_case(4, stop.trap_kind == IDROID_EXEC_TRAP_SVC, "svc trap kind", __LINE__) && ok;
  ok = check_case(4, stop.svc_immediate == 0x80, "svc immediate", __LINE__) && ok;
  ok = check_case(4, stop.trapping_pc == 0x1608, "svc trapping pc", __LINE__) && ok;
  ok = check_case(4, stop.exception_return_pc == 0x160c, "svc return pc", __LINE__) && ok;
  uint64_t nr = 0, a0 = 0, pc = 0;
  ok = check_case(4, idroid_exec_get_x(th.thread, 16, &nr) == IDROID_EXEC_OK, "get x16", __LINE__) && ok;
  ok = check_case(4, idroid_exec_get_x(th.thread, 0, &a0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(4, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc at svc", __LINE__) && ok;
  ok = check_case(4, nr == 4 && a0 == 7, "svc x16/x0 args", __LINE__) && ok;
  ok = check_case(4, pc == 0x1608, "pc left at svc", __LINE__) && ok;

  // Host BSD syscall dispatcher: syscall 4 returns 42 in x0 and resumes.
  if (nr == 4 && a0 == 7) {
    ok = check_case(4, idroid_exec_set_x(th.thread, 0, 42) == IDROID_EXEC_OK, "dispatcher set x0", __LINE__) && ok;
  }
  ok = check_case(4, idroid_exec_set_pc(th.thread, stop.exception_return_pc) == IDROID_EXEC_OK,
                  "dispatcher resume pc", __LINE__) && ok;
  IdroidExecStop stop2{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1800, 8, &stop2);
  ok = check_case(4, rc == IDROID_EXEC_OK, "run resumed", __LINE__) && ok;
  ok = check_case(4, stop2.reason == IDROID_EXEC_STOP_ADDRESS, "resumed reason", __LINE__) && ok;
  uint64_t x2 = 0;
  ok = check_case(4, idroid_exec_get_x(th.thread, 0, &a0) == IDROID_EXEC_OK, "get x0 resumed", __LINE__) && ok;
  ok = check_case(4, idroid_exec_get_x(th.thread, 2, &x2) == IDROID_EXEC_OK, "get x2", __LINE__) && ok;
  ok = check_case(4, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc resumed", __LINE__) && ok;
  ok = check_case(4, a0 == 42 && x2 == 43 && pc == 0x1800, "resumed results", __LINE__) && ok;
  return ok;
}

bool case5_mul_neon(IdroidExecRuntime* rt) {
  bool ok = true;
  // mul x0,x1,x2 ; add v0.4s,v1.4s,v2.4s ; ret x30
  const uint32_t words[] = {0x9b027c20u, 0x4ea28420u, 0xd65f03c0u};
  int rc = register_words(rt, 0x1800, words, 3);
  ok = check_case(5, rc == IDROID_EXEC_OK, "register mul/neon", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(5, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  const uint64_t a = 0x0000000123456789ull;
  const uint64_t b = 0x0000000098765432ull;
  ok = check_case(5, idroid_exec_set_x(th.thread, 30, 0x1a00) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(5, idroid_exec_set_x(th.thread, 1, a) == IDROID_EXEC_OK, "set x1", __LINE__) && ok;
  ok = check_case(5, idroid_exec_set_x(th.thread, 2, b) == IDROID_EXEC_OK, "set x2", __LINE__) && ok;
  // v1.4s = [1,2,3,4], v2.4s = [10,20,30,40]
  ok = check_case(5, idroid_exec_set_v(th.thread, 1, 0x0000000200000001ull, 0x0000000400000003ull) == IDROID_EXEC_OK,
                  "set v1", __LINE__) && ok;
  ok = check_case(5, idroid_exec_set_v(th.thread, 2, 0x000000140000000aull, 0x000000280000001eull) == IDROID_EXEC_OK,
                  "set v2", __LINE__) && ok;
  ok = check_case(5, idroid_exec_set_pc(th.thread, 0x1800) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1a00, 4, &stop);
  ok = check_case(5, rc == IDROID_EXEC_OK, "run mul/neon", __LINE__) && ok;
  ok = check_case(5, stop.reason == IDROID_EXEC_STOP_ADDRESS, "mul/neon reason", __LINE__) && ok;
  uint64_t x0 = 0, lo = 0, hi = 0, pc = 0;
  ok = check_case(5, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(5, idroid_exec_get_v(th.thread, 0, &lo, &hi) == IDROID_EXEC_OK, "get v0", __LINE__) && ok;
  ok = check_case(5, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
  ok = check_case(5, x0 == 0xad77d742baad2cc2ull, "mul result", __LINE__) && ok;
  ok = check_case(5, lo == 0x000000160000000bull && hi == 0x0000002c00000021ull,
                  "neon add v0.4s", __LINE__) && ok;
  ok = check_case(5, pc == 0x1a00, "mul/neon pc", __LINE__) && ok;
  return ok;
}

struct TranslatedThreadBind {
  explicit TranslatedThreadBind(IdroidExecThread* thread) { idroid_exec_bind_thread(thread); }
  ~TranslatedThreadBind() { idroid_exec_bind_thread(nullptr); }
};

bool case6_trap_dispatch(IdroidExecRuntime* rt) {
  bool ok = true;
  // BSD syscall 89 = getdtablesize (kernel/gen/trap_names.inc:738).
  // ikernel's bsd_fs.cpp:1394 answers it with the constant 1000 and no kernel state.
  constexpr uint32_t kGetdtablesize = 89;
  constexpr uint64_t kExpected = 1000;
  // mov x16,#89 ; svc #0x80 ; add x2,x0,#1 ; ret x30
  const uint32_t words[] = {0xd2800b30u, 0xd4001001u, 0x91000402u, 0xd65f03c0u};
  int rc = register_words(rt, 0x1c00, words, 4);
  ok = check_case(6, rc == IDROID_EXEC_OK, "register trap guest", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(6, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  ok = check_case(6, idroid_exec_set_x(th.thread, 30, 0x1e00) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(6, idroid_exec_set_pc(th.thread, 0x1c00) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  // Start with NZCV all set so the dispatcher's success path must clear only carry.
  ok = check_case(6, idroid_exec_set_nzcv(th.thread, 0xf0000000u) == IDROID_EXEC_OK, "set nzcv", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1e00, 8, &stop);
  ok = check_case(6, rc == IDROID_EXEC_OK, "run to svc", __LINE__) && ok;
  ok = check_case(6, stop.reason == IDROID_EXEC_STOP_SVC, "svc reason", __LINE__) && ok;
  ok = check_case(6, stop.trap_kind == IDROID_EXEC_TRAP_SVC, "svc trap kind", __LINE__) && ok;
  ok = check_case(6, stop.svc_immediate == 0x80, "svc immediate", __LINE__) && ok;
  ok = check_case(6, stop.trapping_pc == 0x1c04, "svc trapping pc", __LINE__) && ok;
  ok = check_case(6, stop.exception_return_pc == 0x1c08, "svc return pc", __LINE__) && ok;
  uint64_t nr = 0, pc = 0;
  uint32_t nzcv = 0;
  ok = check_case(6, idroid_exec_get_x(th.thread, 16, &nr) == IDROID_EXEC_OK, "get x16", __LINE__) && ok;
  ok = check_case(6, nr == kGetdtablesize, "x16 == B_getdtablesize", __LINE__) && ok;
  // As in the native SIGSYS path, the dispatcher sees pc after the svc instruction.
  ok = check_case(6, idroid_exec_set_pc(th.thread, stop.exception_return_pc) == IDROID_EXEC_OK,
                  "pc after svc", __LINE__) && ok;

  {
    TranslatedThreadBind bind(th.thread);
    ucontext_t uc{};
    idroid::trap::dispatch(&uc);
  }

  uint64_t x0 = 0, x1 = 0, x2 = 0;
  ok = check_case(6, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_nzcv(th.thread, &nzcv) == IDROID_EXEC_OK, "get nzcv", __LINE__) && ok;
  ok = check_case(6, x0 == kExpected, "dispatcher x0 == getdtablesize", __LINE__) && ok;
  ok = check_case(6, x1 == 0, "dispatcher x1 == 0", __LINE__) && ok;
  ok = check_case(6, (nzcv & (1u << 29)) == 0, "dispatcher cleared carry", __LINE__) && ok;
  ok = check_case(6, nzcv == 0xd0000000u, "dispatcher preserved N/Z/V", __LINE__) && ok;

  IdroidExecStop stop2{};
  rc = idroid_exec_run(rt, th.thread, 1, 0x1e00, 8, &stop2);
  ok = check_case(6, rc == IDROID_EXEC_OK, "run resumed", __LINE__) && ok;
  ok = check_case(6, stop2.reason == IDROID_EXEC_STOP_ADDRESS, "resumed reason", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0 resumed", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_x(th.thread, 2, &x2) == IDROID_EXEC_OK, "get x2", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc resumed", __LINE__) && ok;
  ok = check_case(6, idroid_exec_get_nzcv(th.thread, &nzcv) == IDROID_EXEC_OK, "get nzcv resumed", __LINE__) && ok;
  ok = check_case(6, x0 == kExpected && x2 == kExpected + 1 && pc == 0x1e00 && nzcv == 0xd0000000u,
                  "resumed results", __LINE__) && ok;
  return ok;
}

}  // namespace

int idroid_exec_selftest_main(int argc, char** argv) {
  bool requested = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--exec-selftest") == 0) {
      requested = true;
      break;
    }
  }
  if (!requested) return -1;

  IdroidExecRuntime* rt = nullptr;
  int rc = idroid_exec_runtime_create(nullptr, &rt);
  if (rc != IDROID_EXEC_OK) {
    std::fprintf(stderr, "exec selftest: runtime create failed: rc=%d (%s)\n",
                 rc, idroid_exec_last_error());
  }

  bool result[6] = {false, false, false, false, false, false};
  if (rt != nullptr) {
    result[0] = case1_mov_ret(rt);
    result[1] = case2_sum_loop(rt);
    result[2] = case3_store_load(rt);
    result[3] = case4_svc(rt);
    result[4] = case5_mul_neon(rt);
    result[5] = case6_trap_dispatch(rt);
    idroid_exec_runtime_destroy(rt);
  }

  bool all = true;
  for (int i = 0; i < 6; ++i) {
    std::printf("CASE %d: %s\n", i + 1, result[i] ? "PASS" : "FAIL");
    all = all && result[i];
  }
  return all ? 0 : 1;
}
