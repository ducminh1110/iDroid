// SPDX-License-Identifier: GPL-3.0-or-later

// Self-test for the x86_64 translated-execution backend: the five hand-encoded
// ARM64 cases from reports/G.md are run through the idroid-exec C shim, so
// ikernel itself links and executes translated guest code.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <map>
#include <mutex>
#include <pthread.h>
#include <set>
#include <string>
#include <vector>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <ucontext.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <sys/random.h>

#include "battery.h"
#include "commpage.h"
#include "cpu_topo.h"
#include "darwin.h"
#include "fileport.h"
#include "gpu.h"
#include "hostlink.h"
#include "idroid_exec.h"
#include "identity.h"
#include "iokit.h"
#include "sensors.h"
#include "ipc.h"
#include "iosurface.h"
#include "loader.h"
#include "log.h"
#include "macho.h"
#include "memobj.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "torch.h"
#include "trap.h"
#include "vm.h"
#include "wifi.h"

namespace idroid {
extern char g_exe_path[1024];
ThreadHost* thread_prepare_translated_main();
bool guest_signals_deliver_stop(ThreadHost* th, int dsig, uint64_t fault_addr, int si_code,
                                uint64_t pc);
}  // namespace idroid

namespace {
FILE* g_diag_file = nullptr;
}  // namespace
extern "C" FILE* idroid_x86_diag() { return g_diag_file ? g_diag_file : stderr; }
namespace {
FILE* diag() { return idroid_x86_diag(); }
}  // namespace

namespace idroid::proc {
namespace {
bool g_translated_exec_pending = false;
uint64_t g_translated_exec_entry = 0;
uint64_t g_translated_exec_sp = 0;
uint64_t g_translated_exec_exe_mh = 0;
uint64_t g_translated_exec_dyld_mh = 0;
}  // namespace

void translated_exec_begin(uint64_t entry, uint64_t sp, uint64_t exe_mh, uint64_t dyld_mh) {
  g_translated_exec_entry = entry;
  g_translated_exec_sp = sp;
  g_translated_exec_exe_mh = exe_mh;
  g_translated_exec_dyld_mh = dyld_mh;
  g_translated_exec_pending = true;
}

bool translated_exec_take(uint64_t* entry, uint64_t* sp, uint64_t* exe_mh, uint64_t* dyld_mh) {
  if (!g_translated_exec_pending) return false;
  g_translated_exec_pending = false;
  *entry = g_translated_exec_entry;
  *sp = g_translated_exec_sp;
  *exe_mh = g_translated_exec_exe_mh;
  *dyld_mh = g_translated_exec_dyld_mh;
  return true;
}
}  // namespace idroid::proc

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
    std::fprintf(diag(), "CASE %d: check failed at line %d: %s (last_error=%s)\n",
                 case_no, line, expression, idroid_exec_last_error());
  }
  return ok;
}

const char* stop_reason_name(uint32_t reason) {
  switch (reason) {
    case IDROID_EXEC_STOP_ADDRESS: return "ADDRESS";
    case IDROID_EXEC_STOP_SVC: return "SVC";
    case IDROID_EXEC_STOP_BRK: return "BRK";
    case IDROID_EXEC_STOP_BUDGET: return "BUDGET";
    case IDROID_EXEC_STOP_UNSUPPORTED: return "UNSUPPORTED";
    case IDROID_EXEC_STOP_OTHER: return "OTHER";
    case IDROID_EXEC_STOP_SYSTEM: return "SYSTEM";
    case IDROID_EXEC_STOP_PAUTH_REQUIRED: return "PAUTH_REQUIRED";
    case IDROID_EXEC_STOP_UNMAPPED: return "UNMAPPED";
    default: return "UNKNOWN";
  }
}

// Guest-caused translator stops are delivered as Darwin signals on the
// translated backend, matching the native backend's signals.cpp crash path.
// Stop reasons that are harness/translator failures (ERROR rc, unresolved
// UNMAPPED, ADDRESS/stop-pc sentinel, budget, SVC) are not guest signals.
struct GuestStopSignal {
  int dsig = 0;       // Darwin signal number (same numeric value as Linux here)
  int si_code = 0;
  uint64_t fault_addr = 0;
};

bool guest_signal_for_stop(const IdroidExecStop& stop, const char* err, uint64_t pc,
                           GuestStopSignal* out) {
  out->fault_addr = pc;
  switch (stop.reason) {
    case IDROID_EXEC_STOP_BRK:  // Stela SynchronousTrap SoftwareBreakpoint
      out->dsig = SIGTRAP;
      out->si_code = 1;  // TRAP_BRKPT
      return true;
    case IDROID_EXEC_STOP_UNSUPPORTED:  // Stela Unsupported instruction
    case IDROID_EXEC_STOP_PAUTH_REQUIRED:
      out->dsig = SIGILL;
      out->si_code = 1;  // ILL_ILLOPC
      return true;
    case IDROID_EXEC_STOP_SYSTEM:
      // HostSystemDispatcher reports BRK/HLT/undefined/unknown system
      // instructions as SystemFailure; SoftwareBreakpoint is brk #imm
      // (SIGTRAP), every other system failure is an illegal instruction.
      if (stop.trap_kind == IDROID_EXEC_TRAP_BRK ||
          (err && std::strstr(err, "SoftwareBreakpoint") != nullptr)) {
        out->dsig = SIGTRAP;
        out->si_code = 1;
      } else {
        out->dsig = SIGILL;
        out->si_code = 1;
      }
      return true;
    case IDROID_EXEC_STOP_OTHER:
      if (err && std::strstr(err, "FloatingPoint") != nullptr) {
        out->dsig = SIGFPE;
        out->si_code = 1;
      } else if (err && (std::strstr(err, "poisoned") != nullptr ||
                         std::strstr(err, "Noncanonical") != nullptr ||
                         std::strstr(err, "Unaligned") != nullptr)) {
        out->dsig = SIGSEGV;
        out->si_code = 1;
      } else {
        out->dsig = SIGILL;
        out->si_code = 1;
      }
      return true;
    default:
      return false;
  }
}

struct GuestCheckInfo {
  IdroidExecFaultSite site{};
  bool found = false;
};

// Diagnose a host SIGILL inside generated code: the loaded block's recovery
// row names the guest instruction and whether it is a GuestCheck site.
GuestCheckInfo diagnose_guest_check(IdroidExecRuntime* rt, uint64_t host_rip) {
  GuestCheckInfo info;
  if (rt == nullptr || host_rip == 0) return info;
  if (idroid_exec_diagnose_host_fault(rt, host_rip, &info.site) != IDROID_EXEC_OK) return info;
  if (info.site.found == 0) return info;
  info.found = true;
  return info;
}

bool guest_signal_for_host_check(const GuestCheckInfo& info, GuestStopSignal* out) {
  if (!info.found || info.site.site_kind != 2 /* GuestCheck */) return false;
  // A guest-check failure is a guest data/alignment condition (SP alignment
  // or address range), not a translator internal failure: deliver SIGSEGV.
  out->dsig = SIGSEGV;
  out->si_code = 1;  // SEGV_MAPERR
  out->fault_addr = info.site.guest_pc;
  return true;
}

bool guest_signal_for_fault(int host_sig, uint64_t guest_pc, uint64_t fault_addr,
                            GuestStopSignal* out) {
  if (host_sig != SIGSEGV && host_sig != SIGBUS) return false;
  if (!idroid::vm::in_guest(guest_pc)) return false;
  out->dsig = host_sig == SIGBUS ? SIGBUS : SIGSEGV;
  out->si_code = host_sig == SIGBUS ? 2 : 1;  // BUS_ADRERR / SEGV_MAPERR
  out->fault_addr = fault_addr;
  return true;
}

// Fixed caller-supplied test keys, not host randomness: IA, IB, DA, DB words.
constexpr uint64_t kTestPauthKeys[8] = {
    0x1122334455667788ull, 0x99aabbccddeeff00ull,
    0x1122334455667788ull, 0x99aabbccddeeff00ull,
    0x1122334455667788ull, 0x99aabbccddeeff00ull,
    0x1122334455667788ull, 0x99aabbccddeeff00ull,
};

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

bool case7_system_registers(IdroidExecRuntime* rt) {
  bool ok = true;
  // mrs x0, S3_6_C15_C1_5 ; mov x1,#7 ; msr S3_6_C15_C1_5,x1 ; isb ;
  // mrs x2, CNTVCTSS_EL0 ; mrs x3, CNTVCTSS_EL0 ; ret x30
  // Disassembled with llvm-mc/llvm-objdump: see reports/O.md.
  const uint32_t words[] = {0xd53ef1a0u, 0xd28000e1u, 0xd51ef1a1u, 0xd5033fdfu,
                            0xd53be0c2u, 0xd53be0c3u, 0xd65f03c0u};
  int rc = register_words(rt, 0x2000, words, 7);
  ok = check_case(7, rc == IDROID_EXEC_OK, "register system-register guest", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(7, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  ok = check_case(7, idroid_exec_set_x(th.thread, 30, 0x2200) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(7, idroid_exec_set_x(th.thread, 0, 0x1234) == IDROID_EXEC_OK, "seed x0", __LINE__) && ok;
  ok = check_case(7, idroid_exec_set_x(th.thread, 1, 0) == IDROID_EXEC_OK, "seed x1", __LINE__) && ok;
  ok = check_case(7, idroid_exec_set_x(th.thread, 2, 0) == IDROID_EXEC_OK, "seed x2", __LINE__) && ok;
  ok = check_case(7, idroid_exec_set_x(th.thread, 3, 0) == IDROID_EXEC_OK, "seed x3", __LINE__) && ok;
  ok = check_case(7, idroid_exec_set_pc(th.thread, 0x2000) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run_with_system(rt, th.thread, 1, 0x2200, 16, &stop);
  ok = check_case(7, rc == IDROID_EXEC_OK, "run system-register guest", __LINE__) && ok;
  ok = check_case(7, stop.reason == IDROID_EXEC_STOP_ADDRESS, "returned to x30 reason", __LINE__) && ok;
  uint64_t x0 = 0, x1 = 0, x2 = 0, x3 = 0, pc = 0;
  ok = check_case(7, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(7, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(7, idroid_exec_get_x(th.thread, 2, &x2) == IDROID_EXEC_OK, "get x2", __LINE__) && ok;
  ok = check_case(7, idroid_exec_get_x(th.thread, 3, &x3) == IDROID_EXEC_OK, "get x3", __LINE__) && ok;
  ok = check_case(7, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
  ok = check_case(7, x0 == 0, "S3_6_C15_C1_5 read == 0", __LINE__) && ok;
  ok = check_case(7, x1 == 7, "x1 == 7", __LINE__) && ok;
  ok = check_case(7, x3 >= x2, "counter x3 >= x2", __LINE__) && ok;
  ok = check_case(7, pc == 0x2200, "pc == x30", __LINE__) && ok;
  return ok;
}

bool case8_unknown_system_register(IdroidExecRuntime* rt) {
  bool ok = true;
  // mrs x0, S3_3_C4_C0_3 ; mov x1,#1 ; ret x30
  const uint32_t words[] = {0xd53b4060u, 0xd2800021u, 0xd65f03c0u};
  int rc = register_words(rt, 0x2400, words, 3);
  ok = check_case(8, rc == IDROID_EXEC_OK, "register unknown-register guest", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(8, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  ok = check_case(8, idroid_exec_set_x(th.thread, 30, 0x2600) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(8, idroid_exec_set_x(th.thread, 0, 0x1234) == IDROID_EXEC_OK, "seed x0", __LINE__) && ok;
  ok = check_case(8, idroid_exec_set_x(th.thread, 1, 0) == IDROID_EXEC_OK, "seed x1", __LINE__) && ok;
  ok = check_case(8, idroid_exec_set_pc(th.thread, 0x2400) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run_with_system(rt, th.thread, 1, 0x2600, 8, &stop);
  ok = check_case(8, rc == IDROID_EXEC_OK, "run unknown-register guest", __LINE__) && ok;
  ok = check_case(8, stop.reason == IDROID_EXEC_STOP_SYSTEM, "unknown register stop reason", __LINE__) && ok;
  ok = check_case(8, stop.trapping_pc == 0x2400, "unknown register trapping pc", __LINE__) && ok;
  const char* error = idroid_exec_last_error();
  const bool named = error != nullptr &&
                     std::strstr(error, "unknown system register") != nullptr &&
                     std::strstr(error, "S3_3_C4_C0_3") != nullptr;
  ok = check_case(8, named, "unknown register error text", __LINE__) && ok;
  uint64_t x0 = 0, x1 = 0;
  ok = check_case(8, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(8, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(8, x0 == 0x1234, "unknown read did not fabricate x0", __LINE__) && ok;
  ok = check_case(8, x1 == 0, "instruction after unknown did not run", __LINE__) && ok;
  return ok;
}

bool case9_pauth_system(IdroidExecRuntime* rt, const IdroidExecPauthContext* pauth,
                        std::string* report_line) {
  // pacibsp ; mov x0,#5 ; autibsp ; ret x30
  const uint32_t words[] = {0xd503237fu, 0xd28000a0u, 0xd50323ffu, 0xd65f03c0u};
  int rc = register_words(rt, 0x2800, words, 4);
  if (rc != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 9: ERROR register_code rc=") + std::to_string(rc) +
                   " (" + idroid_exec_last_error() + ")";
    return false;
  }
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  if (rc != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 9: ERROR thread_create rc=") + std::to_string(rc) +
                   " (" + idroid_exec_last_error() + ")";
    return false;
  }
  idroid_exec_set_x(th.thread, 30, 0x2a00);
  idroid_exec_set_x(th.thread, 0, 0x99);
  idroid_exec_set_pc(th.thread, 0x2800);
  IdroidExecStop stop{};
  rc = idroid_exec_run_with_system_and_pauth(rt, th.thread, pauth, 1, 0x2a00, 16, &stop);
  if (rc != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 9: ERROR idroid_exec_run_with_system_and_pauth rc=") +
                   std::to_string(rc) + " (" + idroid_exec_last_error() + ")";
    return false;
  }
  uint64_t x0 = 0, pc = 0;
  idroid_exec_get_x(th.thread, 0, &x0);
  idroid_exec_get_pc(th.thread, &pc);
  if (stop.reason == IDROID_EXEC_STOP_ADDRESS && x0 == 5 && pc == 0x2a00) {
    *report_line = "CASE 9: PASS (pacibsp; mov x0,#5; autibsp; ret completed: x0=5 pc=0x2a00)";
    return true;
  }
  char line[768];
  std::snprintf(line, sizeof line,
                "CASE 9: STOP reason=%u (%s) trapping_pc=0x%llx exception_return_pc=0x%llx "
                "blocks=%llu x0=0x%llx pc=0x%llx error=%s",
                stop.reason, stop_reason_name(stop.reason),
                static_cast<unsigned long long>(stop.trapping_pc),
                static_cast<unsigned long long>(stop.exception_return_pc),
                static_cast<unsigned long long>(stop.blocks_executed),
                static_cast<unsigned long long>(x0), static_cast<unsigned long long>(pc),
                idroid_exec_last_error());
  *report_line = line;
  // Either completion or a clean PAuth-required stop is a valid result; an
  // unexpected stop reason or engine error is a failure.
  return stop.reason == IDROID_EXEC_STOP_PAUTH_REQUIRED;
}

bool case10_system_mode_pa(IdroidExecRuntime* rt, const IdroidExecPauthContext* pauth) {
  bool ok = true;
  // mrs x0, S3_6_C15_C1_5 ; mov x1,#7 ; pacibsp ; mov x2,#9 ; autibsp ; ret x30
  const uint32_t words[] = {0xd53ef1a0u, 0xd28000e1u, 0xd503237fu,
                            0xd2800122u, 0xd50323ffu, 0xd65f03c0u};
  int rc = register_words(rt, 0x2c00, words, 6);
  ok = check_case(10, rc == IDROID_EXEC_OK, "register PA+system guest", __LINE__) && ok;
  ThreadGuard th;
  rc = idroid_exec_thread_create(&th.thread);
  ok = check_case(10, rc == IDROID_EXEC_OK, "thread create", __LINE__) && ok;
  if (rc != IDROID_EXEC_OK) return ok;
  ok = check_case(10, idroid_exec_set_x(th.thread, 30, 0x2e00) == IDROID_EXEC_OK, "set x30", __LINE__) && ok;
  ok = check_case(10, idroid_exec_set_sp(th.thread, 0x3000) == IDROID_EXEC_OK, "set sp", __LINE__) && ok;
  ok = check_case(10, idroid_exec_set_pc(th.thread, 0x2c00) == IDROID_EXEC_OK, "set pc", __LINE__) && ok;
  IdroidExecStop stop{};
  rc = idroid_exec_run_with_system_and_pauth(rt, th.thread, pauth, 1, 0x2e00, 32, &stop);
  ok = check_case(10, rc == IDROID_EXEC_OK, "run PA+system guest", __LINE__) && ok;
  ok = check_case(10, stop.reason == IDROID_EXEC_STOP_ADDRESS,
                  "returned to caller x30 reason", __LINE__) && ok;
  uint64_t x0 = 0, x1 = 0, x2 = 0, x30 = 0, pc = 0;
  ok = check_case(10, idroid_exec_get_x(th.thread, 0, &x0) == IDROID_EXEC_OK, "get x0", __LINE__) && ok;
  ok = check_case(10, idroid_exec_get_x(th.thread, 1, &x1) == IDROID_EXEC_OK, "get x1", __LINE__) && ok;
  ok = check_case(10, idroid_exec_get_x(th.thread, 2, &x2) == IDROID_EXEC_OK, "get x2", __LINE__) && ok;
  ok = check_case(10, idroid_exec_get_x(th.thread, 30, &x30) == IDROID_EXEC_OK, "get x30", __LINE__) && ok;
  ok = check_case(10, idroid_exec_get_pc(th.thread, &pc) == IDROID_EXEC_OK, "get pc", __LINE__) && ok;
  ok = check_case(10, x0 == 0, "x0 == 0 (S3_6_C15_C1_5)", __LINE__) && ok;
  ok = check_case(10, x1 == 7, "x1 == 7", __LINE__) && ok;
  ok = check_case(10, x2 == 9, "x2 == 9", __LINE__) && ok;
  ok = check_case(10, x30 == 0x2e00, "x30 restored", __LINE__) && ok;
  ok = check_case(10, pc == 0x2e00, "pc == caller x30", __LINE__) && ok;
  return ok;
}

bool case11_pa_auth_failure(IdroidExecRuntime* rt, const IdroidExecPauthContext* pauth,
                            std::string* report_line) {
  // mov x3,#0x4000 ; mov x4,#0x1000 ; pacia x3,x4 ; mov x5,#1 ;
  // lsl x5,x5,#47 ; eor x3,x3,x5 ; autia x3,x4 ; ret x30
  const uint32_t words[] = {0xd2880003u, 0xd2820004u, 0xdac10083u, 0xd2800025u,
                            0xd35140a5u, 0xca050063u, 0xdac11083u, 0xd65f03c0u};
  const int rc_reg = register_words(rt, 0x3000, words, 8);
  if (rc_reg != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 11: ERROR register_code rc=") +
                   std::to_string(rc_reg) + " (" + idroid_exec_last_error() + ")";
    return false;
  }
  ThreadGuard th;
  int rc = idroid_exec_thread_create(&th.thread);
  if (rc != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 11: ERROR thread_create rc=") + std::to_string(rc) +
                   " (" + idroid_exec_last_error() + ")";
    return false;
  }
  idroid_exec_set_x(th.thread, 30, 0x3200);
  idroid_exec_set_sp(th.thread, 0x3400);
  idroid_exec_set_pc(th.thread, 0x3000);
  IdroidExecStop stop{};
  rc = idroid_exec_run_with_system_and_pauth(rt, th.thread, pauth, 1, 0x3200, 32, &stop);
  if (rc != IDROID_EXEC_OK) {
    *report_line = std::string("CASE 11: ERROR idroid_exec_run_with_system_and_pauth rc=") +
                   std::to_string(rc) + " (" + idroid_exec_last_error() + ")";
    return false;
  }
  uint64_t x3 = 0, x5 = 0, pc = 0;
  idroid_exec_get_x(th.thread, 3, &x3);
  idroid_exec_get_x(th.thread, 5, &x5);
  idroid_exec_get_pc(th.thread, &pc);
  const bool poisoned = (x3 & 0x6000000000000000ull) == 0x2000000000000000ull &&
                        (x3 & 0x00007fffffffffffull) == 0x4000ull;
  const bool completed = stop.reason == IDROID_EXEC_STOP_ADDRESS && pc == 0x3200 && x3 != 0x4000;
  char line[1024];
  std::snprintf(line, sizeof line,
                "CASE 11: %s reason=%u (%s) trapping_pc=0x%llx exception_return_pc=0x%llx "
                "blocks=%llu x3=0x%016llx x5=0x%llx pc=0x%llx error=%s",
                (completed && poisoned) ? "AUTH_FAILED (classic poisoned pointer)"
                                       : (completed ? "UNEXPECTED (not poisoned)" : "UNEXPECTED STOP"),
                stop.reason, stop_reason_name(stop.reason),
                static_cast<unsigned long long>(stop.trapping_pc),
                static_cast<unsigned long long>(stop.exception_return_pc),
                static_cast<unsigned long long>(stop.blocks_executed),
                static_cast<unsigned long long>(x3),
                static_cast<unsigned long long>(x5),
                static_cast<unsigned long long>(pc), idroid_exec_last_error());
  *report_line = line;
  return completed && poisoned;
}

}  // namespace

namespace {

uint32_t probe_read32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

uint64_t probe_read64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

struct DyldSegment {
  uint64_t vmaddr;
  uint64_t vmsize;
  uint64_t fileoff;
  uint64_t filesize;
  uint32_t initprot;
};

bool parse_dyld_segments(const idroid::loader::Image& img, std::vector<DyldSegment>* segments,
                         uint64_t* slide_out, uint64_t* tramp_out) {
  const uint8_t* hdr = reinterpret_cast<const uint8_t*>(img.mh);
  const idroid::macho::Header header = idroid::macho::parse_header(hdr);
  if (header.magic != idroid::macho::kMagic64 ||
      header.cputype != idroid::macho::kCpuTypeArm64) {
    std::fprintf(diag(), "dyld probe: mapped header is not arm64 Mach-O (magic=%#x cputype=%#x)\n",
                 header.magic, header.cputype);
    return false;
  }
  if (!idroid::macho::commands_in_file(header.sizeofcmds, 32 + header.sizeofcmds)) {
    std::fprintf(diag(), "dyld probe: load command table is not bounded\n");
    return false;
  }
  const uint8_t* cmds = hdr + idroid::macho::kHeaderSize;
  std::vector<DyldSegment> raw;
  uint32_t off = 0;
  for (uint32_t i = 0; i < header.ncmds; ++i) {
    uint32_t cmd = 0;
    uint32_t size = idroid::macho::command_at(cmds, header.sizeofcmds, off, &cmd);
    if (!size) {
      std::fprintf(diag(), "dyld probe: bad load command %u at offset %u\n", i, off);
      return false;
    }
    if (cmd == 0x19 && size >= 72) {
      DyldSegment s{};
      s.vmaddr = probe_read64(cmds + off + 24);
      s.vmsize = probe_read64(cmds + off + 32);
      s.fileoff = probe_read64(cmds + off + 40);
      s.filesize = probe_read64(cmds + off + 48);
      s.initprot = probe_read32(cmds + off + 60);
      raw.push_back(s);
    }
    off += size;
  }
  // loader::map_macho (kernel/loader.cpp:1082) records mh as the last fileoff==0
  // segment's slid vmaddr; recover the slide from that segment.
  bool have_slide = false;
  for (const DyldSegment& s : raw) {
    if (s.fileoff == 0 && s.filesize != 0 && img.mh >= s.vmaddr) {
      const uint64_t candidate = img.mh - s.vmaddr;
      if (s.vmaddr + candidate == img.mh) {
        *slide_out = candidate;
        have_slide = true;
      }
    }
  }
  if (!have_slide) {
    std::fprintf(diag(), "dyld probe: no fileoff==0 segment matches mapped header %#llx\n",
                 static_cast<unsigned long long>(img.mh));
    return false;
  }
  // loader::map_macho computes aligned_total = vm::round_up(max(vmaddr+vmsize))
  // over all LC_SEGMENT_64 entries and reserves slide+aligned_total through
  // slide+aligned_total+kPage for the fast-svc trampoline page; emit_svc_trampoline
  // writes kPage bytes there (kernel/loader.cpp:1003-1019,1064-1076).
  uint64_t total = 0;
  for (const DyldSegment& s : raw) {
    const uint64_t seg_end = s.vmaddr + s.vmsize;
    if (seg_end > total) total = seg_end;
  }
  *tramp_out = *slide_out + idroid::vm::round_up(total);
  for (const DyldSegment& s : raw) {
    if (!s.vmsize) continue;
    const uint64_t vmaddr = s.vmaddr + *slide_out;
    if (vmaddr < idroid::vm::kGuestLo) continue;
    DyldSegment m = s;
    m.vmaddr = vmaddr;
    segments->push_back(m);
  }
  return true;
}

// Restore dyld's svc #0x80 sites that loader::map_dylinker rewrote into branches
// to the arm64 fast-svc trampoline page (kernel/loader.cpp:1064-1077): the
// translated backend routes SVC through trap::dispatch instead.
size_t restore_dyld_svc_sites(const std::vector<DyldSegment>& dyld_seg, uint64_t dyld_tramp) {
  if (dyld_tramp == 0) return 0;
  size_t restored = 0;
  constexpr uint32_t kSvcInsn = 0xd4001001u;
  for (const DyldSegment& s : dyld_seg) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    auto* w = reinterpret_cast<const uint32_t*>(s.vmaddr);
    const uint64_t nw = s.filesize / 4;
    for (uint64_t k = 0; k < nw; ++k) {
      const uint32_t word = w[k];
      if ((word & 0xfc000000u) != 0x14000000u) continue;
      const int32_t imm26 = static_cast<int32_t>((word & 0x03ffffffu) << 6) >> 6;
      const uint64_t insn = s.vmaddr + k * 4;
      const uint64_t target = insn + static_cast<uint64_t>(static_cast<int64_t>(imm26) * 4);
      if (target < dyld_tramp + 0x20 || target >= dyld_tramp + idroid::vm::kPage) continue;
      if ((target - (dyld_tramp + 0x20)) % 16 != 0) continue;
      if (!idroid::vm::write_code(insn, &kSvcInsn, sizeof kSvcInsn)) {
        std::fprintf(diag(), "dyld run: restore svc at 0x%llx failed\n",
                     static_cast<unsigned long long>(insn));
        continue;
      }
      ++restored;
    }
  }
  return restored;
}

size_t count_tramp_refs_in(const std::vector<DyldSegment>& dyld_seg, uint64_t dyld_tramp) {
  size_t refs = 0;
  for (const DyldSegment& s : dyld_seg) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(s.vmaddr);
    for (uint64_t off = 0; off + 4 <= s.filesize; off += 4) {
      const uint32_t word = probe_read32(bytes + off);
      if ((word & 0xfc000000u) != 0x14000000u) continue;
      const int32_t imm26 = static_cast<int32_t>((word & 0x03ffffffu) << 6) >> 6;
      const uint64_t target =
          s.vmaddr + off + static_cast<uint64_t>(static_cast<int64_t>(imm26) * 4);
      if (target >= dyld_tramp && target < dyld_tramp + idroid::vm::kPage) ++refs;
    }
  }
  return refs;
}

bool parse_budget(const char* text, size_t* out) {
  if (text == nullptr || *text == '\0') return false;
  size_t value = 0;
  for (const char* p = text; *p != '\0'; ++p) {
    if (*p < '0' || *p > '9') return false;
    const size_t digit = static_cast<size_t>(*p - '0');
    const size_t limit = std::numeric_limits<size_t>::max();
    if (value > (limit - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

const char* feature_names(uint32_t mask, char* buffer, size_t size) {
  // Order and names match stela_compiler::block::Features::NAMES
  // (stela-compiler/src/block/features.rs:60-71).
  static const struct {
    uint32_t bit;
    const char* name;
  } kNames[] = {
      {IDROID_EXEC_FEATURE_CONTEXT, "context"},
      {IDROID_EXEC_FEATURE_POINTER_AUTHENTICATION, "pointer-authentication"},
      {IDROID_EXEC_FEATURE_CLOCK, "clock"},
      {IDROID_EXEC_FEATURE_THREAD_REGISTERS, "thread-registers"},
      {IDROID_EXEC_FEATURE_AMX, "amx"},
      {IDROID_EXEC_FEATURE_SYSTEM, "system"},
      {IDROID_EXEC_FEATURE_SYSTEM_REGISTERS, "system-registers"},
      {IDROID_EXEC_FEATURE_FULL_SYSTEM, "full-system"},
      {IDROID_EXEC_FEATURE_RESIDENT_LOOPS, "resident-loops"},
      {IDROID_EXEC_FEATURE_LEAF, "leaf"},
  };
  buffer[0] = '\0';
  size_t used = 0;
  uint32_t left = mask;
  for (const auto& entry : kNames) {
    if (!(mask & entry.bit)) continue;
    left &= ~entry.bit;
    const size_t need = std::strlen(entry.name) + (used ? 1 : 0);
    if (used + need + 1 > size) break;
    if (used) buffer[used++] = '|';
    std::memcpy(buffer + used, entry.name, std::strlen(entry.name));
    used += std::strlen(entry.name);
    buffer[used] = '\0';
  }
  if (left != 0) {
    const size_t need = 8 + (used ? 1 : 0);
    if (used + need + 1 <= size) {
      if (used) buffer[used++] = '|';
      std::memcpy(buffer + used, "unknown", 7);
      used += 7;
      buffer[used] = '\0';
    }
  }
  if (used == 0) {
    std::strncpy(buffer, "ordinary", size - 1);
    buffer[size - 1] = '\0';
  }
  return buffer;
}

int run_dyld_probe(const char* root, size_t budget, const char* block_cache_dir,
                    uint32_t features) {
  const auto probe_start = std::chrono::steady_clock::now();
  idroid::log_init();
  idroid::path::set_root(root);
  idroid::vm::reserve_all();
  idroid::loader::Image dyld;
  const int err = idroid::loader::map_dylinker("/usr/lib/dyld", &dyld);
  if (err != 0) {
    std::fprintf(diag(), "dyld probe: map_dylinker failed: errno=%d\n", err);
    return 1;
  }
  std::vector<DyldSegment> segments;
  uint64_t slide = 0, tramp = 0;
  if (!parse_dyld_segments(dyld, &segments, &slide, &tramp)) return 1;
  if (segments.empty()) {
    std::fprintf(diag(), "dyld probe: mapped dyld has no segments\n");
    return 1;
  }
  uint64_t base = ~uint64_t(0), end = 0;
  for (const DyldSegment& s : segments) {
    if (s.vmaddr < base) base = s.vmaddr;
    if (s.vmaddr + s.vmsize > end) end = s.vmaddr + s.vmsize;
  }
  std::printf("dyld mapping: guest_base=0x%llx size=0x%llx entry=0x%llx segments=%zu\n",
              static_cast<unsigned long long>(base),
              static_cast<unsigned long long>(end - base),
              static_cast<unsigned long long>(dyld.entry), segments.size());
  // Count the loader's rewritten branches whose targets land in the trampoline
  // page, to confirm the loader actually wrote it for this image.
  size_t tramp_refs = 0;
  for (const DyldSegment& s : segments) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(s.vmaddr);
    for (uint64_t off = 0; off + 4 <= s.filesize; off += 4) {
      const uint32_t word = probe_read32(bytes + off);
      if ((word & 0xfc000000u) != 0x14000000u) continue;
      const int32_t imm26 =
          static_cast<int32_t>(((word & 0x03ffffffu) << 6)) >> 6;
      const int64_t delta = static_cast<int64_t>(imm26) * 4;
      const uint64_t insn = s.vmaddr + off;
      const uint64_t target = insn + static_cast<uint64_t>(delta);
      if (target >= tramp && target < tramp + idroid::vm::kPage) ++tramp_refs;
    }
  }
  std::printf("dyld_trampoline: base=0x%llx size=0x%llx branch_targets=%zu\n",
              static_cast<unsigned long long>(tramp),
              static_cast<unsigned long long>(idroid::vm::kPage), tramp_refs);

  IdroidExecRuntime* rt = nullptr;
  int rc = idroid_exec_runtime_create_with_features(block_cache_dir, features, &rt);
  if (rc != IDROID_EXEC_OK || rt == nullptr) {
    std::fprintf(diag(), "dyld probe: runtime create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    return 1;
  }
  char names[256];
  std::printf("translator_features: 0x%x (%s)\n", features,
              feature_names(features, names, sizeof names));
  int registered = 0;
  for (const DyldSegment& s : segments) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    rc = idroid_exec_register_code(rt, s.vmaddr,
                                   reinterpret_cast<const uint8_t*>(s.vmaddr),
                                   static_cast<size_t>(s.filesize));
    if (rc != IDROID_EXEC_OK) {
      std::fprintf(diag(), "dyld probe: register_code at %#llx+%#llx failed: rc=%d (%s)\n",
                   static_cast<unsigned long long>(s.vmaddr),
                   static_cast<unsigned long long>(s.filesize), rc, idroid_exec_last_error());
      idroid_exec_runtime_destroy(rt);
      return 1;
    }
    ++registered;
  }
  if (tramp_refs != 0) {
    rc = idroid_exec_register_code(rt, tramp, reinterpret_cast<const uint8_t*>(tramp),
                                   static_cast<size_t>(idroid::vm::kPage));
    if (rc != IDROID_EXEC_OK) {
      std::fprintf(diag(), "dyld probe: register_code at trampoline %#llx+%#llx failed: rc=%d (%s)\n",
                   static_cast<unsigned long long>(tramp),
                   static_cast<unsigned long long>(idroid::vm::kPage), rc,
                   idroid_exec_last_error());
      idroid_exec_runtime_destroy(rt);
      return 1;
    }
    ++registered;
  }
  if (registered == 0) {
    std::fprintf(diag(), "dyld probe: no executable ranges to register\n");
    idroid_exec_runtime_destroy(rt);
    return 1;
  }

  struct Failure {
    uint64_t block_pc;
    uint64_t insn_pc;
    uint32_t word;
    bool has_word;
  };
  struct GroupStat {
    size_t count = 0;
    Failure example{};
  };
  std::map<std::string, GroupStat> groups;
  std::deque<uint64_t> queue;
  std::set<uint64_t> seen;
  queue.push_back(dyld.entry);
  seen.insert(dyld.entry);
  size_t attempted = 0, translated = 0, failed = 0, system_exits = 0;
  uint64_t total_instructions = 0;
  while (!queue.empty() && attempted < budget) {
    const uint64_t pc = queue.front();
    queue.pop_front();
    ++attempted;
    IdroidExecBlockInfo info{};
    rc = idroid_exec_translate_block(rt, pc, &info);
    if (rc == IDROID_EXEC_OK) {
      ++translated;
      total_instructions += info.source_bytes / 4;
      if (info.system_exit != 0) ++system_exits;
      // Stela's static_successors include direct/conditional targets, the
      // conditional fallthrough, call targets and (return-address) call
      // continuations; follow every one of them in the BFS.
      for (uint32_t i = 0; i < info.successor_count; ++i) {
        const uint64_t target = info.successors[i];
        if (seen.insert(target).second) queue.push_back(target);
      }
    } else {
      ++failed;
      Failure f{};
      f.block_pc = pc;
      f.insn_pc = info.error_pc;
      f.word = info.error_word;
      f.has_word = info.has_error_word != 0;
      const char* group = idroid_exec_last_error_group();
      GroupStat& stat = groups[group ? group : ""];
      if (stat.count == 0) stat.example = f;
      ++stat.count;
    }
  }
  struct GroupRow {
    std::string group;
    GroupStat stat;
  };
  std::vector<GroupRow> rows;
  rows.reserve(groups.size());
  for (const auto& entry : groups) rows.push_back(GroupRow{entry.first, entry.second});
  std::sort(rows.begin(), rows.end(), [](const GroupRow& a, const GroupRow& b) {
    if (a.stat.count != b.stat.count) return a.stat.count > b.stat.count;
    return a.group < b.group;
  });
  std::printf("blocks_attempted: %zu\n", attempted);
  std::printf("blocks_translated: %zu\n", translated);
  std::printf("blocks_failed: %zu\n", failed);
  std::printf("arm64_instructions: %llu\n", static_cast<unsigned long long>(total_instructions));
  std::printf("translated_blocks_with_system_exit: %zu\n", system_exits);
  std::printf("failure_groups:\n");
  for (const GroupRow& row : rows) {
    std::printf("  %zu  %s\n", row.stat.count, row.group.c_str());
  }
  const size_t top = std::min<size_t>(15, rows.size());
  std::printf("top_failure_groups:\n");
  for (size_t i = 0; i < top; ++i) {
    const GroupRow& row = rows[i];
    const Failure& f = row.stat.example;
    std::printf("  %zu. count=%zu group=%s example_block_pc=0x%llx example_insn_pc=0x%llx word=",
                i + 1, row.stat.count, row.group.c_str(),
                static_cast<unsigned long long>(f.block_pc),
                static_cast<unsigned long long>(f.insn_pc));
    if (f.has_word) {
      std::printf("0x%08x\n", f.word);
    } else {
      std::printf("n/a\n");
    }
  }
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - probe_start)
          .count();
  std::printf("probe_elapsed_ms: %.3f\n", elapsed_ms);
  idroid_exec_runtime_destroy(rt);
  return 0;
}


// ---- --dyld-run: run the firmware root's real dyld on the translated backend ----

struct GuestCodeRange {
  uint64_t lo;
  uint64_t len;
  const char* kind;
};

struct HostMap {
  uint64_t lo, hi;
  char perms[8];
};

uint64_t rss_kb() {
  FILE* f = std::fopen("/proc/self/statm", "r");
  if (!f) return 0;
  unsigned long total = 0, resident = 0;
  const int n = std::fscanf(f, "%lu %lu", &total, &resident);
  std::fclose(f);
  if (n != 2) return 0;
  const long page = sysconf(_SC_PAGESIZE);
  return static_cast<uint64_t>(resident) * static_cast<uint64_t>(page / 1024);
}

std::vector<HostMap> read_host_maps() {
  std::vector<HostMap> out;
  FILE* f = std::fopen("/proc/self/maps", "r");
  if (!f) return out;
  char line[1200];
  while (std::fgets(line, sizeof line, f)) {
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {0};
    if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) == 3) {
      HostMap m{};
      m.lo = lo;
      m.hi = hi;
      std::memcpy(m.perms, perms, 4);
      m.perms[4] = '\0';
      out.push_back(m);
    }
  }
  std::fclose(f);
  return out;
}

bool ranges_overlap(uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
  return alo < bhi && blo < ahi;
}

bool safe_read_guest_word(const std::vector<HostMap>& maps, uint64_t addr, uint32_t* out) {
  for (const HostMap& m : maps) {
    if (addr < m.lo || addr + 4 > m.hi) continue;
    if (m.perms[0] != 'r') return false;
    std::memcpy(out, reinterpret_cast<const void*>(addr), sizeof *out);
    return true;
  }
  return false;
}

bool safe_read_guest_bytes(const std::vector<HostMap>& maps, uint64_t addr, void* out, size_t n) {
  uint8_t* p = static_cast<uint8_t*>(out);
  while (n > 0) {
    const HostMap* hit = nullptr;
    for (const HostMap& m : maps) {
      if (addr >= m.lo && addr < m.hi) {
        hit = &m;
        break;
      }
    }
    if (hit == nullptr || hit->perms[0] != 'r') return false;
    const size_t take = std::min<size_t>(n, hit->hi - addr);
    std::memcpy(p, reinterpret_cast<const void*>(addr), take);
    p += take;
    addr += take;
    n -= take;
  }
  return true;
}

bool guest_cstr(const std::vector<HostMap>& maps, uint64_t addr, char* out, size_t cap) {
  if (addr == 0 || cap == 0) return false;
  for (size_t i = 0; i + 1 < cap; ++i) {
    uint8_t c = 0;
    if (!safe_read_guest_bytes(maps, addr + i, &c, 1)) {
      out[i] = '\0';
      return i > 0;
    }
    if (c == 0) {
      out[i] = '\0';
      return true;
    }
    out[i] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
  }
  out[cap - 1] = '\0';
  return true;
}

const char* darwin_errname(uint64_t e) {
  switch (e) {
    case 1: return "EPERM"; case 2: return "ENOENT"; case 3: return "ESRCH";
    case 4: return "EINTR"; case 5: return "EIO"; case 6: return "ENXIO";
    case 9: return "EBADF"; case 10: return "ECHILD"; case 11: return "EDEADLK";
    case 12: return "ENOMEM"; case 13: return "EACCES"; case 14: return "EFAULT";
    case 16: return "EBUSY"; case 17: return "EEXIST"; case 18: return "EXDEV";
    case 20: return "ENOTDIR"; case 21: return "EISDIR"; case 22: return "EINVAL";
    case 24: return "EMFILE"; case 25: return "ENOTTY"; case 28: return "ENOSPC";
    case 29: return "ESPIPE"; case 30: return "EROFS"; case 32: return "EPIPE";
    case 34: return "ERANGE"; case 35: return "EAGAIN"; case 36: return "EINPROGRESS";
    case 37: return "EALREADY"; case 38: return "ENOTSOCK"; case 42: return "ENOPROTOOPT";
    case 43: return "EPROTONOSUPPORT"; case 45: return "ENOTSUP"; case 47: return "EAFNOSUPPORT";
    case 49: return "EADDRNOTAVAIL"; case 60: return "ETIMEDOUT"; case 61: return "ECONNREFUSED";
    case 62: return "ELOOP"; case 63: return "ENAMETOOLONG"; case 66: return "ENOTEMPTY";
    case 77: return "ENOLCK"; case 78: return "ENOSYS"; case 84: return "EOVERFLOW";
    case 89: return "ECANCELED"; case 93: return "ENOATTR"; case 102: return "EOPNOTSUPP";
    case 105: return "EOWNERDEAD";
    default: return "?";
  }
}

void print_frame_chain(const std::vector<HostMap>& maps, uint64_t fp) {
  std::fprintf(diag(), "stop_frames:");
  for (int i = 0; i < 24 && fp != 0 && (fp & 7) == 0; ++i) {
    uint32_t lo = 0, hi = 0, llo = 0, lhi = 0;
    if (!safe_read_guest_word(maps, fp, &lo) || !safe_read_guest_word(maps, fp + 4, &hi) ||
        !safe_read_guest_word(maps, fp + 8, &llo) || !safe_read_guest_word(maps, fp + 12, &lhi))
      break;
    const uint64_t next = (static_cast<uint64_t>(hi) << 32) | lo;
    const uint64_t lr = (static_cast<uint64_t>(lhi) << 32) | llo;
    std::fprintf(diag(), " [fp=0x%llx lr=0x%llx]", static_cast<unsigned long long>(fp),
                static_cast<unsigned long long>(lr));
    if (next == 0 || next <= fp) break;
    fp = next;
  }
  std::fprintf(diag(), "\n");
}

thread_local volatile sig_atomic_t g_fault_signal = 0;
thread_local volatile uint64_t g_fault_address = 0;
thread_local volatile uint64_t g_fault_host_rip = 0;
thread_local sigjmp_buf g_fault_jmp;

void dyld_fault_handler(int sig, siginfo_t* si, void* context) {
  auto* uc = static_cast<ucontext_t*>(context);
#if defined(__x86_64__)
  const uint64_t host_rip = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
#else
  const uint64_t host_rip = 0;
#endif
  const uint64_t fault_address = reinterpret_cast<uint64_t>(si->si_addr);
  // Mirror the on-demand guest-memory hooks of the native host fault handler
  // (kernel/signals.cpp:1357-1362): these make lazily accessible guest pages
  // (cross-task remote maps, CoW snapshots, ranges held by make_shareable)
  // accessible and let the faulting guest instruction retry. Returning from
  // the handler resumes the translated x86_64 instruction unchanged.
  if (sig == SIGSEGV && idroid::vm::write_held(fault_address)) return;
  if (sig == SIGSEGV && idroid::memobj::on_remote_fault(fault_address)) return;
  if (sig == SIGSEGV &&
      idroid::memobj::handle_write_fault(sig, si->si_code, host_rip, fault_address)) return;
  g_fault_signal = sig;
  g_fault_address = fault_address;
  g_fault_host_rip = host_rip;
  siglongjmp(g_fault_jmp, 1);
}

void print_nearest_mapping(uint64_t addr) {
  const std::vector<HostMap> maps = read_host_maps();
  int containing = -1, below = -1, above = -1;
  for (size_t i = 0; i < maps.size(); ++i) {
    if (addr >= maps[i].lo && addr < maps[i].hi) containing = static_cast<int>(i);
    if (maps[i].hi <= addr && (below < 0 || maps[i].hi > maps[below].hi)) below = static_cast<int>(i);
    if (maps[i].lo > addr && (above < 0 || maps[i].lo < maps[above].lo)) above = static_cast<int>(i);
  }
  if (containing >= 0) {
    const HostMap& m = maps[containing];
    std::fprintf(diag(), "fault_mapping: [0x%llx,0x%llx) perms=%s (contains fault address)\n",
                static_cast<unsigned long long>(m.lo), static_cast<unsigned long long>(m.hi),
                m.perms);
  } else {
    if (below >= 0) {
      const HostMap& m = maps[below];
      std::fprintf(diag(), "fault_nearest_below: [0x%llx,0x%llx) perms=%s gap=0x%llx\n",
                  static_cast<unsigned long long>(m.lo), static_cast<unsigned long long>(m.hi),
                  m.perms, static_cast<unsigned long long>(addr - m.hi));
    }
    if (above >= 0) {
      const HostMap& m = maps[above];
      std::fprintf(diag(), "fault_nearest_above: [0x%llx,0x%llx) perms=%s gap=0x%llx\n",
                  static_cast<unsigned long long>(m.lo), static_cast<unsigned long long>(m.hi),
                  m.perms, static_cast<unsigned long long>(m.lo - addr));
    }
  }
  std::fflush(diag());
}

namespace {
bool g_dyld_run_hook_active = false;
pid_t g_dyld_run_root_host_pid = 0;
void dyld_run_exit_hook(int32_t guest_pid, const char* path, int wait_status) {
  if (!g_dyld_run_hook_active) return;
  const bool root = (getpid() == g_dyld_run_root_host_pid);
  // Every guest process logs its own end (pid, path, exit status or fatal
  // signal). wait_status carries exit(status)<<8 from exit/reboot, or a Darwin
  // signal number in the low byte from a fatal signal path.
  const int sig = wait_status & 0x7f;
  const int code = wait_status >> 8;
  std::fprintf(diag(), "guest_process_exit: pid=%d path=\"%s\" exit=%d signal=%d raw=0x%x\n",
               guest_pid, path ? path : "", sig ? -1 : code, sig, static_cast<unsigned>(wait_status));
  std::fflush(diag());
  if (!root) return;
  // The root guest process also keeps the harness's guest_exit line and waits
  // for host children forked from this root process so their output is flushed.
  for (;;) {
    int st = 0;
    pid_t r = waitpid(-1, &st, 0);
    if (r > 0) continue;
    if (r < 0 && errno == EINTR) continue;
    break;
  }
  std::fprintf(diag(), "guest_exit: status=%d\n", wait_status >> 8);
  std::fflush(diag());
}

}  // namespace

// ---- shared state between the main run loop and spawned guest threads ----

namespace {

// The code registry shared by every host thread's runtime: a mutex-protected
// map of every guest code snapshot registered so far (initial image ranges plus
// pages lazily copied from the guest address space). Each thread's runtime has
// its own Stela code cache, so a thread registers the shared snapshots into its
// own runtime at start and replays a range another thread added when its run
// loop reports UnmappedTarget. Snapshots are kept as bytes (not just ranges) so
// replay works even if the guest later unmaps the source mapping, and every
// thread sees the same immutable code the first thread registered.
std::mutex g_code_registry_mu;
std::map<uint64_t, std::vector<uint8_t>> g_code_registry;  // lo -> snapshot bytes

void shared_code_add(uint64_t lo, const uint8_t* code, size_t len) {
  std::vector<uint8_t> copy(code, code + len);
  std::lock_guard<std::mutex> lk(g_code_registry_mu);
  g_code_registry[lo] = std::move(copy);
}

void shared_code_clear() {
  std::lock_guard<std::mutex> lk(g_code_registry_mu);
  g_code_registry.clear();
}

bool shared_code_covering(uint64_t addr, uint64_t* lo, std::vector<uint8_t>* bytes) {
  std::lock_guard<std::mutex> lk(g_code_registry_mu);
  auto it = g_code_registry.upper_bound(addr);
  if (it == g_code_registry.begin()) return false;
  --it;
  const uint64_t end = it->first + it->second.size();
  if (addr < it->first || addr >= end) return false;
  *lo = it->first;
  *bytes = it->second;
  return true;
}

std::vector<std::pair<uint64_t, std::vector<uint8_t>>> shared_code_snapshot() {
  std::lock_guard<std::mutex> lk(g_code_registry_mu);
  std::vector<std::pair<uint64_t, std::vector<uint8_t>>> out;
  out.reserve(g_code_registry.size());
  for (const auto& entry : g_code_registry) out.emplace_back(entry.first, entry.second);
  return out;
}

// Process-wide translated-backend state established by run_dyld_run before
// any guest code runs: the software PACGA key, the optional shared block cache
// directory, and the harness block budget shared across all guest threads.
uint64_t g_thread_pacga_key[2] = {0, 0};
bool g_thread_pacga_ready = false;
std::string g_thread_cache_dir;
std::atomic<uint64_t> g_shared_blocks{0};
uint64_t g_shared_budget = 0;
volatile sig_atomic_t g_budget_root_requested = 0;
int g_harness_budget_signal = 0;

void harness_budget_root_signal(int) {
  g_budget_root_requested = 1;
}

[[noreturn]] void harness_budget_root_exit(int host_tid) {
  std::fprintf(diag(), "dyld_run_summary: blocks=%llu (block budget exhausted in thread %d)\n",
               static_cast<unsigned long long>(g_shared_blocks.load()), host_tid);
  std::fprintf(diag(), "harness: block budget exhausted\n");
  std::fflush(diag());
  int32_t pids[idroid::proc::kMaxProcs];
  const int n = idroid::proc::host_pids(pids, idroid::proc::kMaxProcs);
  for (int i = 0; i < n; ++i)
    if (pids[i] > 0 && pids[i] != getpid()) kill(pids[i], SIGKILL);
  _exit(3);
}

// Stop the whole harness cleanly when the global translated-block budget is
// exhausted: kill remaining guest host processes and leave with status 3
// instead of letting a secondary thread's budget stop become a host abort.
// A forked guest process that hits the budget first only signals the root
// harness process (pid 1's host process), which does the kill and exits 3.
[[noreturn]] void harness_budget_exit(int host_tid) {
  const pid_t root = g_dyld_run_root_host_pid;
  if (root > 0 && getpid() != root) {
    std::fprintf(diag(),
                 "dyld_run_summary: blocks=%llu (block budget exhausted in thread %d of child %d)\n",
                 static_cast<unsigned long long>(g_shared_blocks.load()), host_tid,
                 static_cast<int>(getpid()));
    std::fprintf(diag(), "harness: block budget exhausted in child, signalling root harness %d\n",
                 static_cast<int>(root));
    std::fflush(diag());
    if (g_harness_budget_signal > 0) kill(root, g_harness_budget_signal);
    for (;;) pause();
  }
  harness_budget_root_exit(host_tid);
}
}  // namespace

struct HarnessDeviceArgs {
  bool init_devices = false;
  const char* panel = nullptr;
  int panel_port = -1;   // -1: keep hostlink's default (27042)
  int refresh_hz = 0;    // 0: keep hostlink's default (60)
  int touch_rotate = -1;
  const char* serial = nullptr;
  const char* gpu_host = nullptr;
  const char* gpu_record = nullptr;
};

int run_dyld_run(const char* root, size_t budget, bool log_trap, bool log_load, const char* block_cache_dir,
                 const char* exe_arg, int guest_argc, char** guest_argv,
                 const HarnessDeviceArgs& dev = HarnessDeviceArgs()) {
  const auto run_start = std::chrono::steady_clock::now();
  idroid::log_init();
  // The guest (launchd as pid 1) points its fd 0-2 at /dev/null; keep the
  // harness's own diagnostics on the kernel log descriptor (kLogFd, a dup of
  // host stderr that guest dup2/close and CLOEXEC_DEFAULT do not touch) so the
  // log survives in the parent and in spawned children.
  {
    g_diag_file = fdopen(idroid::kLogFd, "w");
    if (g_diag_file) setvbuf(g_diag_file, nullptr, _IONBF, 0);
  }
  g_dyld_run_hook_active = true;
  g_dyld_run_root_host_pid = getpid();
  g_harness_budget_signal = SIGRTMIN;
  {
    struct sigaction bsa {};
    bsa.sa_handler = harness_budget_root_signal;
    sigemptyset(&bsa.sa_mask);
    bsa.sa_flags = 0;
    sigaction(g_harness_budget_signal, &bsa, nullptr);
    sigset_t bs;
    sigemptyset(&bs);
    sigaddset(&bs, g_harness_budget_signal);
    pthread_sigmask(SIG_UNBLOCK, &bs, nullptr);
  }
  idroid::proc::set_exit_log_hook(dyld_run_exit_hook);
  if (log_trap) {
    // Like main's --log parser for trap, plus entry lines so each svc's name is logged
    // when it enters trap::dispatch.
    idroid::g_log_mask |= static_cast<uint32_t>(idroid::Log::kTrap) |
                          static_cast<uint32_t>(idroid::Log::kEnter);
  }
  if (log_load) idroid::g_log_mask |= static_cast<uint32_t>(idroid::Log::kLoad);
  idroid::path::set_root(root);
  {
    // A boot starts with no POSIX shared memory objects (kernel/main.cpp:264-277).
    // The harness must do the same: an object left over from a previous run (for
    // example com.apple.featureflags.shm) makes the guest's O_CREAT|O_EXCL
    // shm_open fail with EEXIST instead of creating a fresh object.
    const char* cmd = idroid::path::shm_dir();
    if (DIR* d = opendir(cmd)) {
      while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char f[idroid::path::kMax + 300];
        std::snprintf(f, sizeof f, "%s/%s", cmd, e->d_name);
        unlink(f);
      }
      closedir(d);
    }
  }
  // The portable kernel state that main.cpp initialises before proc::exec_image
  // (kernel/main.cpp:278-310), without the parts that spawn host threads.
  // --init-devices adds the device/registry initialisation native main() does
  // before the first exec; the default keeps the older harness scope so the
  // echo/sh/zsh/id/sw_vers/sysctl runs are unchanged.
  if (dev.init_devices) {
    idroid::darwin::g_macos_ssv = idroid::identity::mac();
    if (dev.panel) {
      unsigned pw = 0, ph = 0, ppi = 0;
      const int n = std::sscanf(dev.panel, "%ux%u@%u", &pw, &ph, &ppi);
      if (n >= 2 && pw >= 320 && pw <= 4096 && ph >= 320 && ph <= 4096) {
        idroid::iokit::g_panel_width = pw;
        idroid::iokit::g_panel_height = ph;
        if (n == 3 && ppi >= 120 && ppi <= 1000) idroid::iokit::g_panel_ppi = ppi;
      }
    }
    if (dev.panel_port >= 0) idroid::hostlink::g_port = dev.panel_port;
    if (dev.refresh_hz >= 10 && dev.refresh_hz <= 240) {
      idroid::hostlink::g_refresh_hz = dev.refresh_hz;
      static char beat[40];
      std::snprintf(beat, sizeof beat, "CA_HEARTBEAT_RATE=%d", dev.refresh_hz);
      idroid::proc::g_panel_env = beat;
    }
    if (dev.touch_rotate == 0 || dev.touch_rotate == 90 || dev.touch_rotate == 180 ||
        dev.touch_rotate == 270)
      idroid::iokit::g_touch_rotate = dev.touch_rotate;
    if (dev.serial) idroid::iokit::set_serial(dev.serial);
    const auto& id = idroid::identity::get();
    std::fprintf(diag(),
                 "init_devices: mac_ssv=%d machine=%s panel=%ux%u@%u rotate=%d port=%d refresh=%d\n",
                 idroid::darwin::g_macos_ssv ? 1 : 0, id.machine,
                 idroid::iokit::g_panel_width ? idroid::iokit::g_panel_width : id.panel_width,
                 idroid::iokit::g_panel_height ? idroid::iokit::g_panel_height : id.panel_height,
                 idroid::iokit::g_panel_ppi ? idroid::iokit::g_panel_ppi : id.panel_ppi,
                 idroid::iokit::g_touch_rotate, idroid::hostlink::g_port,
                 idroid::hostlink::g_refresh_hz);
    std::fflush(diag());
  }
  idroid::shm::init();
  idroid::trap::init_status_lock();
  idroid::trap::init_ino_cache();
  if (dev.init_devices) {
    idroid::cpu_topo::init();
    idroid::iokit::init_panel_power();
    idroid::battery::init();
    idroid::sensors::init();
    idroid::wifi::init();
    idroid::iokit::init();
    idroid::torch::init();
  }
  // main.cpp:296-300 starts launchd as pid 1 and every other first program
  // as pid 100; launchd refuses to run with any other pid.
  const int first_pid = (exe_arg != nullptr && std::strcmp(exe_arg, "/sbin/launchd") == 0) ? 1 : 100;
  idroid::ipc::init(first_pid);
  idroid::proc::init_first(first_pid);
  if (dev.init_devices) idroid::fileport::init();
  idroid::memobj::init();
  idroid::iosurface::init();
  if (dev.init_devices) {
    idroid::iokit::init_input();
    if (dev.gpu_host ? !idroid::gpu::use_host(dev.gpu_host)
                     : dev.gpu_record && !idroid::gpu::use_record(dev.gpu_record)) {
      std::fprintf(diag(), "dyld run: GPU device setup failed (degrading without a GPU)\n");
      std::fflush(diag());
    }
    if (first_pid == 1) idroid::gpu::write_corevideo_alignment();
    // Omitted on the translated backend: install_signal_handlers() installs the native
    // arm64 idroid_signal_entry/isa_compat handlers that are not built for x86_64 (their
    // stubs abort); guest signals are installed per guest sigaction by
    // signals_state_x86_64.cpp (translated_host_signal_handler) and the harness installs
    // dyld_fault_handler for SIGSEGV/SIGBUS below. install_seccomp() must not be called:
    // its filter traps syscalls whose pc is in the guest address range, but translated
    // guest code executes host x86_64 text, so the filter would not distinguish guest
    // syscalls and its x86_64 stub aborts.
  }
  idroid::vm::reserve_all();

  // The native backend gives the guest's PACGA (generic key) instructions a
  // random per-process software key (kernel/isa_compat.cpp:373); the guest
  // only ever sees the opaque 32-bit codes it computes, never the key. Model
  // the same with a host-random generic key supplied to the translated
  // software PA context (address keys stay disabled, as on native).
  uint64_t generic_pacga_key[2] = {0, 0};
  if (getrandom(generic_pacga_key, sizeof generic_pacga_key, 0) !=
      static_cast<ssize_t>(sizeof generic_pacga_key)) {
    std::fprintf(diag(), "dyld run: cannot initialize software PACGA key\n");
    return 1;
  }
  g_thread_cache_dir = block_cache_dir ? block_cache_dir : "";
  shared_code_clear();
  g_shared_blocks.store(0);
  g_shared_budget = budget;
  g_thread_pacga_key[0] = generic_pacga_key[0];
  g_thread_pacga_key[1] = generic_pacga_key[1];
  g_thread_pacga_ready = true;

  const char* exe_path = exe_arg;
  if (exe_path == nullptr || exe_path[0] != '/') {
    std::fprintf(diag(), "dyld run: --exe needs an absolute path inside the root\n");
    return 2;
  }
  // State that proc::exec_image establishes before mapping the image
  // (kernel/proc.cpp:422-430): the process path, p_comm, g_exe_path and the
  // embedded code-signature image of the executable.
  char resolved_exe[idroid::path::kMax];
  idroid::proc::record_exec_image(exe_path, resolved_exe, sizeof resolved_exe);
  std::snprintf(idroid::g_exe_path, 1024, "%s", resolved_exe);

  // Map the firmware's shared cache as proc::exec_image does
  // (kernel/proc.cpp:437). The loader mmaps the subcache files at their guest
  // addresses; nothing is copied into the translator's code snapshots here.
  const char* cache_dir = idroid::loader::shared_cache_dir();
  const uint64_t cache_rss_before = rss_kb();
  const auto cache_start = std::chrono::steady_clock::now();
  idroid::loader::reset_and_map_shared_cache(cache_dir);
  const double cache_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cache_start)
          .count();
  const uint64_t cache_rss_after = rss_kb();
  size_t cache_exec_maps = 0;
  uint64_t cache_exec_bytes = 0;
  for (const HostMap& m : read_host_maps()) {
    if (m.perms[2] != 'x') continue;
    if (m.lo < idroid::vm::kGuestLo || m.hi > idroid::vm::guest_hi()) continue;
    ++cache_exec_maps;
    cache_exec_bytes += m.hi - m.lo;
  }
  std::fprintf(diag(), "shared_cache: dir=%s base=0x%llx size=0x%llx dyn_off=0x%llx dyn_size=0x%llx mapped=1 elapsed_ms=%.3f "
              "rss_before_kb=%llu rss_after_kb=%llu exec_maps=%zu exec_bytes=%llu\n",
              cache_dir, static_cast<unsigned long long>(idroid::loader::g_cache.base),
              static_cast<unsigned long long>(idroid::loader::g_cache.size),
              static_cast<unsigned long long>(idroid::loader::g_cache.dynamic_offset),
              static_cast<unsigned long long>(idroid::loader::g_cache.dynamic_size), cache_ms,
              static_cast<unsigned long long>(cache_rss_before),
              static_cast<unsigned long long>(cache_rss_after), cache_exec_maps,
              static_cast<unsigned long long>(cache_exec_bytes));
  std::fflush(diag());

  // Same order as proc::exec_image (kernel/proc.cpp:437-440): after the shared
  // cache step and before map_executable.
  idroid::commpage::install();

  idroid::loader::Image exe;
  int err = idroid::loader::map_executable(resolved_exe, &exe);
  if (err != 0) {
    std::fprintf(diag(), "dyld run: map_executable %s failed: errno=%d\n", exe_path, err);
    return 1;
  }
  std::fprintf(diag(), "executable: path=%s mh=0x%llx entry=0x%llx platform=%u\n", exe_path,
              static_cast<unsigned long long>(exe.mh),
              static_cast<unsigned long long>(exe.entry), exe.platform);

  idroid::loader::Image dyld;
  err = idroid::loader::map_dylinker("/usr/lib/dyld", &dyld);
  if (err != 0) {
    std::fprintf(diag(), "dyld run: map_dylinker /usr/lib/dyld failed: errno=%d\n", err);
    return 1;
  }
  std::fprintf(diag(), "dyld: mh=0x%llx entry=0x%llx\n", static_cast<unsigned long long>(dyld.mh),
              static_cast<unsigned long long>(dyld.entry));
  // proc::exec_image records dyld_all_image_infos here (kernel/proc.cpp:503-506).
  idroid::proc::update_dyld_info(dyld.all_image_info_addr, dyld.all_image_info_size);

  // Per-thread state proc::exec_image sets up (kernel/proc.cpp:482-497): the
  // main thread's real Mach thread port, not a dummy name on the stack. The
  // port names this kernel allocates are (index << 8) | 3 (kernel/ipc.cpp:320),
  // so they carry bit 0 as libplatform's owner checks expect.
  idroid::ThreadHost* host_thread = idroid::thread_prepare_translated_main();
  host_thread->host_tid = static_cast<int32_t>(gettid());
  host_thread->thread_port = idroid::ipc::kobject_port(idroid::mig::Kobj::kThread, 0);
  host_thread->reply_port = 0;

  // Guest argv/envp on the stack, as proc::exec_image passes them
  // (kernel/proc.cpp:414-421,499). argv[0] is the path given with --exe; the
  // arguments after -- follow. Environment is main.cpp's fixed set
  // (kernel/main.cpp:115-117).
  std::vector<const char*> argv;
  argv.push_back(exe_path);
  for (int k = 0; k < guest_argc; ++k) argv.push_back(guest_argv[k]);
  argv.push_back(nullptr);
  const char* const envp[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root",
                              "TMPDIR=/tmp/", nullptr};
  uint64_t stack_lo = 0, stack_hi = 0;
  const uint64_t sp = idroid::loader::build_stack(exe, resolved_exe,
                                                  static_cast<int>(argv.size() - 1), argv.data(),
                                                  envp, &stack_lo, &stack_hi,
                                                  host_thread->thread_port);
  std::fprintf(diag(), "stack: sp=0x%llx lo=0x%llx hi=0x%llx main_thread_port=0x%x\n",
              static_cast<unsigned long long>(sp), static_cast<unsigned long long>(stack_lo),
              static_cast<unsigned long long>(stack_hi), host_thread->thread_port);

  std::vector<DyldSegment> dyld_seg, exe_seg;
  uint64_t dyld_slide = 0, dyld_tramp = 0, exe_slide = 0, exe_tramp = 0;
  if (!parse_dyld_segments(dyld, &dyld_seg, &dyld_slide, &dyld_tramp)) return 1;
  if (!parse_dyld_segments(exe, &exe_seg, &exe_slide, &exe_tramp)) return 1;
  // loader::map_dylinker rewrote dyld's svc #0x80 sites into branches to
  // per-site thunks in the trampoline page. Those thunks read TPIDR_EL0 as a
  // native ThreadHost pointer and branch to arm64 entry.S idroid_fast_svc_entry
  // (kernel/loader.cpp:457-465), which cannot run through the translator. Put
  // the original svc #0x80 word back so SVC reaches trap::dispatch.
  size_t restored_svc = restore_dyld_svc_sites(dyld_seg, dyld_tramp);
  if (dyld_tramp != 0) {
    std::fprintf(diag(), "dyld_fast_svc_restored: sites=%zu\n", restored_svc);
    std::fflush(diag());
  }
  size_t tramp_refs = count_tramp_refs_in(dyld_seg, dyld_tramp);
  std::fprintf(diag(), "dyld_trampoline: base=0x%llx size=0x%llx branch_targets=%zu\n",
              static_cast<unsigned long long>(dyld_tramp),
              static_cast<unsigned long long>(idroid::vm::kPage), tramp_refs);

  std::vector<GuestCodeRange> ranges;
  size_t n_dyld = 0, n_exe = 0, n_tramp = 0, n_cache = 0;
  for (const DyldSegment& s : dyld_seg) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    ranges.push_back({s.vmaddr, s.filesize, "dyld"});
    ++n_dyld;
  }
  for (const DyldSegment& s : exe_seg) {
    if (!(s.initprot & 4) || !s.filesize) continue;
    ranges.push_back({s.vmaddr, s.filesize, "executable"});
    ++n_exe;
  }
  if (tramp_refs != 0) {
    ranges.push_back({dyld_tramp, idroid::vm::kPage, "trampoline"});
    ++n_tramp;
  }
  {
    const std::vector<HostMap> maps = read_host_maps();
    for (const HostMap& m : maps) {
      if (m.perms[2] != 'x') continue;
      if (m.lo < idroid::vm::kGuestLo || m.hi > idroid::vm::guest_hi()) continue;
      bool overlaps = false;
      for (const GuestCodeRange& r : ranges)
        if (ranges_overlap(r.lo, r.lo + r.len, m.lo, m.hi)) {
          overlaps = true;
          break;
        }
      if (overlaps) continue;
      // Counted only: the cache's executable pages are registered lazily when
      // execution reaches them (see the run loop).
      ++n_cache;
    }
  }

  std::fprintf(diag(), "code_range_counts: dyld=%zu executable=%zu trampoline=%zu shared-cache=%zu\n", n_dyld,
              n_exe, n_tramp, n_cache);

  // Every range registered with Stela is recorded here so a code page is
  // copied into a Stela snapshot at most once.
  std::map<uint64_t, uint64_t> registered_ranges;
  auto is_registered = [&registered_ranges](uint64_t addr) {
    auto it = registered_ranges.upper_bound(addr);
    if (it == registered_ranges.begin()) return false;
    --it;
    return addr >= it->first && addr < it->second;
  };

  IdroidExecRuntime* rt = nullptr;
  int rc = idroid_exec_runtime_create_with_features(block_cache_dir, IDROID_EXEC_FEATURE_SYSTEM_MODE, &rt);
  if (rc != IDROID_EXEC_OK || rt == nullptr) {
    std::fprintf(diag(), "dyld run: runtime create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    return 1;
  }
  char names[256];
  std::fprintf(diag(), "translator_features: 0x%x (%s)\n", IDROID_EXEC_FEATURE_SYSTEM_MODE,
              feature_names(IDROID_EXEC_FEATURE_SYSTEM_MODE, names, sizeof names));

  uint64_t registered_bytes = 0;
  const uint64_t rss_before = rss_kb();
  const auto reg0 = std::chrono::steady_clock::now();
  for (const GuestCodeRange& r : ranges) {
    rc = idroid_exec_register_code_runtime(rt, r.lo, reinterpret_cast<const uint8_t*>(r.lo),
                                           static_cast<size_t>(r.len));
    if (rc != IDROID_EXEC_OK) {
      std::fprintf(diag(), "dyld run: register_code %s at 0x%llx+0x%llx failed: rc=%d (%s)\n",
                   r.kind, static_cast<unsigned long long>(r.lo),
                   static_cast<unsigned long long>(r.len), rc, idroid_exec_last_error());
      idroid_exec_runtime_destroy(rt);
      return 1;
    }
    registered_bytes += r.len;
    registered_ranges[r.lo] = r.lo + r.len;
    shared_code_add(r.lo, reinterpret_cast<const uint8_t*>(r.lo), static_cast<size_t>(r.len));
  }
  const double reg_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - reg0).count();
  const uint64_t rss_after = rss_kb();
  std::fprintf(diag(), "code_registration: ranges=%zu bytes=%llu elapsed_ms=%.3f rss_before_kb=%llu "
              "rss_after_kb=%llu\n",
              ranges.size(), static_cast<unsigned long long>(registered_bytes), reg_ms,
              static_cast<unsigned long long>(rss_before),
              static_cast<unsigned long long>(rss_after));
  std::fflush(diag());

  // The cache and the arm64e system are prepared for a host without pointer
  // authentication: fwprep applies slide info with no signatures and rewrites
  // the cache's PAC instructions to plain forms (tools/fwprep/cache.go), and
  // the native backend either disables the address keys (signals.cpp) or
  // emulates the remaining instructions as plain forms (isa_compat.cpp).
  // Model the same keys-off regime for translated code; the fixed test keys
  // are still used by --exec-selftest's PA check cases.
  IdroidExecPauthContext* pauth = nullptr;
  rc = idroid_exec_pauth_context_create_disabled_with_generic_key(
      IDROID_EXEC_ADDRESS_SPACE, generic_pacga_key, &pauth);
  if (rc != IDROID_EXEC_OK || pauth == nullptr) {
    std::fprintf(diag(), "dyld run: disabled PA context create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    idroid_exec_runtime_destroy(rt);
    return 1;
  }
  std::fprintf(diag(), "pauth_model: address-keys-disabled (native keys-off/isa_compat semantics)\n");
  IdroidExecThread* th = nullptr;
  rc = idroid_exec_thread_create(&th);
  if (rc != IDROID_EXEC_OK || th == nullptr) {
    std::fprintf(diag(), "dyld run: thread create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    idroid_exec_pauth_context_destroy(pauth);
    idroid_exec_runtime_destroy(rt);
    return 1;
  }
  idroid_exec_set_x(th, 30, 0);
  idroid_exec_set_sp(th, sp);
  idroid_exec_set_pc(th, dyld.entry);
  std::fprintf(diag(), "initial_thread: pc=0x%llx sp=0x%llx x30=0\n",
              static_cast<unsigned long long>(dyld.entry),
              static_cast<unsigned long long>(sp));
  std::fflush(diag());

  struct sigaction sa {};
  sa.sa_sigaction = dyld_fault_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
  sigaction(SIGILL, &sa, nullptr);

  size_t total_blocks = 0, svc_total = 0;
  size_t lazy_regions = 0, lazy_copies = 0;
  uint64_t lazy_bytes = 0;
  double lazy_ms = 0;
  bool stopped = false;
  bool budget_stopped = false;

  // Execve on the translated backend: proc::exec_image has mapped the new
  // executable and dyld, rebuilt the stack, updated the process/thread state
  // and called guest_signals_on_exec, then proc::execve returned through
  // trap::dispatch. Replace the translator runtime, thread context and code
  // registration (the old image's ranges are gone) and continue at the new
  // dyld entry, as native exec_image re-enters with a fresh register frame.
  auto restart_after_exec = [&](uint64_t entry, uint64_t new_sp, uint64_t exe_mh,
                                uint64_t dyld_mh) -> bool {
    std::fprintf(diag(),
                 "translated_exec: new image entry=0x%llx sp=0x%llx exe_mh=0x%llx dyld_mh=0x%llx\n",
                 static_cast<unsigned long long>(entry), static_cast<unsigned long long>(new_sp),
                 static_cast<unsigned long long>(exe_mh), static_cast<unsigned long long>(dyld_mh));
    std::fflush(diag());
    idroid::loader::Image new_exe, new_dyld;
    new_exe.mh = exe_mh;
    new_dyld.mh = dyld_mh;
    std::vector<DyldSegment> new_dyld_seg, new_exe_seg;
    uint64_t new_dyld_slide = 0, new_dyld_tramp = 0, new_exe_slide = 0, new_exe_tramp = 0;
    if (!parse_dyld_segments(new_dyld, &new_dyld_seg, &new_dyld_slide, &new_dyld_tramp) ||
        !parse_dyld_segments(new_exe, &new_exe_seg, &new_exe_slide, &new_exe_tramp)) {
      std::fprintf(diag(), "stop=ERROR error=cannot parse new image segments after exec\n");
      std::fflush(diag());
      return false;
    }
    size_t new_restored = restore_dyld_svc_sites(new_dyld_seg, new_dyld_tramp);
    size_t new_tramp_refs = count_tramp_refs_in(new_dyld_seg, new_dyld_tramp);
    std::vector<GuestCodeRange> new_ranges;
    for (const DyldSegment& seg : new_dyld_seg)
      if ((seg.initprot & 4) && seg.filesize) new_ranges.push_back({seg.vmaddr, seg.filesize, "dyld"});
    for (const DyldSegment& seg : new_exe_seg)
      if ((seg.initprot & 4) && seg.filesize) new_ranges.push_back({seg.vmaddr, seg.filesize, "executable"});
    if (new_tramp_refs != 0)
      new_ranges.push_back({new_dyld_tramp, idroid::vm::kPage, "trampoline"});
    std::fprintf(diag(),
                 "translated_exec: ranges=%zu restored_svc=%zu tramp_refs=%zu trampoline=0x%llx\n",
                 new_ranges.size(), new_restored, new_tramp_refs,
                 static_cast<unsigned long long>(new_dyld_tramp));
    std::fflush(diag());

    if (th != nullptr) { idroid_exec_thread_destroy(th); th = nullptr; }
    if (pauth != nullptr) { idroid_exec_pauth_context_destroy(pauth); pauth = nullptr; }
    if (rt != nullptr) { idroid_exec_runtime_destroy(rt); rt = nullptr; }
    registered_ranges.clear();
    shared_code_clear();

    rc = idroid_exec_runtime_create_with_features(block_cache_dir, IDROID_EXEC_FEATURE_SYSTEM_MODE, &rt);
    if (rc != IDROID_EXEC_OK || rt == nullptr) {
      std::fprintf(diag(), "stop=ERROR rc=%d error=exec runtime create failed: %s\n", rc,
                   idroid_exec_last_error());
      std::fflush(diag());
      rt = nullptr;
      return false;
    }
    for (const GuestCodeRange& r : new_ranges) {
      rc = idroid_exec_register_code_runtime(rt, r.lo, reinterpret_cast<const uint8_t*>(r.lo),
                                             static_cast<size_t>(r.len));
      if (rc != IDROID_EXEC_OK) {
        std::fprintf(diag(),
                     "stop=ERROR rc=%d error=exec register_code %s at 0x%llx+0x%llx failed: %s\n",
                     rc, r.kind, static_cast<unsigned long long>(r.lo),
                     static_cast<unsigned long long>(r.len), idroid_exec_last_error());
        std::fflush(diag());
        return false;
      }
      registered_ranges[r.lo] = r.lo + r.len;
      shared_code_add(r.lo, reinterpret_cast<const uint8_t*>(r.lo), static_cast<size_t>(r.len));
    }
    rc = idroid_exec_pauth_context_create_disabled_with_generic_key(
        IDROID_EXEC_ADDRESS_SPACE, generic_pacga_key, &pauth);
    if (rc != IDROID_EXEC_OK || pauth == nullptr) {
      std::fprintf(diag(), "stop=ERROR rc=%d error=exec pauth context create failed: %s\n", rc,
                   idroid_exec_last_error());
      std::fflush(diag());
      pauth = nullptr;
      return false;
    }
    rc = idroid_exec_thread_create(&th);
    if (rc != IDROID_EXEC_OK || th == nullptr) {
      std::fprintf(diag(), "stop=ERROR rc=%d error=exec thread create failed: %s\n", rc,
                   idroid_exec_last_error());
      std::fflush(diag());
      th = nullptr;
      return false;
    }
    idroid_exec_set_x(th, 30, 0);
    idroid_exec_set_sp(th, new_sp);
    idroid_exec_set_pc(th, entry);
    std::fprintf(diag(), "translated_exec: resumed with fresh thread pc=0x%llx sp=0x%llx x30=0\n",
                 static_cast<unsigned long long>(entry), static_cast<unsigned long long>(new_sp));
    std::fflush(diag());
    return true;
  };

  while (!stopped) {
    if (g_budget_root_requested)
      harness_budget_root_exit(static_cast<int>(gettid()));
    if (g_shared_blocks.load() >= budget) {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      const std::vector<HostMap> maps = read_host_maps();
      uint32_t word = 0;
      const bool have_word = safe_read_guest_word(maps, pc, &word);
      std::fprintf(diag(), "stop=BUDGET reason=%u pc=0x%llx word=", IDROID_EXEC_STOP_BUDGET,
                  static_cast<unsigned long long>(pc));
      if (have_word) std::fprintf(diag(), "0x%08x", word);
      else std::fprintf(diag(), "n/a");
      std::fprintf(diag(), " blocks=%zu svcs=%zu error=%s\n", total_blocks, svc_total,
                  idroid_exec_last_error());
      std::fflush(diag());
      budget_stopped = true;
      break;
    }
    {
      idroid_exec_bind_thread(th);
      idroid::guest_signals_deliver_pending(host_thread);
      idroid_exec_bind_thread(nullptr);
    }
    const uint64_t used_blocks = g_shared_blocks.load();
    const size_t remaining = used_blocks < budget ? budget - static_cast<size_t>(used_blocks) : 0;
    IdroidExecStop stop{};
    rc = IDROID_EXEC_OK;
    g_fault_signal = 0;
    const bool jumped = sigsetjmp(g_fault_jmp, 1) != 0;
    if (!jumped) {
      rc = idroid_exec_run_with_system_and_pauth(rt, th, pauth, 0, 0, remaining, &stop);
    } else {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      GuestCheckInfo check = diagnose_guest_check(rt, g_fault_host_rip);
      uint64_t sp = 0, fxv[4] = {};
      idroid_exec_get_sp(th, &sp);
      for (int r = 0; r < 4; ++r) idroid_exec_get_x(th, static_cast<uint32_t>(r), &fxv[r]);
      std::fprintf(diag(), "stop=FAULT signal=%d address=0x%llx host_rip=0x%llx guest_pc=0x%llx blocks=%zu "
                  "svcs=%zu error=%s\n",
                  static_cast<int>(g_fault_signal),
                  static_cast<unsigned long long>(g_fault_address),
                  static_cast<unsigned long long>(g_fault_host_rip),
                  static_cast<unsigned long long>(pc), total_blocks, svc_total,
                  idroid_exec_last_error());
      std::fprintf(diag(), "stop=FAULT regs: sp=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
                   static_cast<unsigned long long>(sp),
                   static_cast<unsigned long long>(fxv[0]),
                   static_cast<unsigned long long>(fxv[1]),
                   static_cast<unsigned long long>(fxv[2]),
                   static_cast<unsigned long long>(fxv[3]));
      if (check.found && check.site.site_kind != 2)
        std::fprintf(diag(),
                     "stop=FAULT site: block_pc=0x%llx guest_pc=0x%llx word=0x%08x site=%u offset=0x%llx\n",
                     static_cast<unsigned long long>(check.site.block_pc),
                     static_cast<unsigned long long>(check.site.guest_pc),
                     check.site.instruction_word, check.site.site_kind,
                     static_cast<unsigned long long>(check.site.native_offset));
      print_nearest_mapping(g_fault_address);
      if (check.found && check.site.site_kind == 2) {
        std::fprintf(diag(),
                     "stop=GUEST_CHECK host_rip=0x%llx block_pc=0x%llx guest_pc=0x%llx word=0x%08x "
                     "site=%u offset=0x%llx blocks=%zu svcs=%zu\n",
                     static_cast<unsigned long long>(g_fault_host_rip),
                     static_cast<unsigned long long>(check.site.block_pc),
                     static_cast<unsigned long long>(check.site.guest_pc),
                     check.site.instruction_word, check.site.site_kind,
                     static_cast<unsigned long long>(check.site.native_offset), total_blocks,
                     svc_total);
      }
      std::fflush(diag());
      GuestStopSignal gs{};
      bool have_signal = guest_signal_for_host_check(check, &gs);
      if (!have_signal)
        have_signal = guest_signal_for_fault(static_cast<int>(g_fault_signal), pc,
                                             g_fault_address, &gs);
      uint64_t deliver_pc = check.found ? check.site.guest_pc : pc;
      if (have_signal) {
        if (check.found) idroid_exec_set_pc(th, check.site.guest_pc);
        idroid_exec_bind_thread(th);
        idroid::guest_signals_deliver_stop(host_thread, gs.dsig, gs.fault_addr, gs.si_code, deliver_pc);
        idroid_exec_bind_thread(nullptr);
        continue;
      }
      break;
    }
    if (stop.reason == IDROID_EXEC_STOP_BUDGET) budget_stopped = true;
    if (rc != IDROID_EXEC_OK && stop.reason != IDROID_EXEC_STOP_BUDGET) {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      const std::vector<HostMap> maps = read_host_maps();
      uint32_t word = 0;
      const bool have_word = safe_read_guest_word(maps, pc, &word);
      std::fprintf(diag(), "stop=ERROR rc=%d pc=0x%llx word=", rc, static_cast<unsigned long long>(pc));
      if (have_word) std::fprintf(diag(), "0x%08x", word);
      else std::fprintf(diag(), "n/a");
      std::fprintf(diag(), " blocks=%zu svcs=%zu error=%s\n", total_blocks, svc_total,
                  idroid_exec_last_error());
      std::fflush(diag());
      break;
    }
    total_blocks += static_cast<size_t>(stop.blocks_executed);
    g_shared_blocks.fetch_add(stop.blocks_executed);
    if (stop.reason == IDROID_EXEC_STOP_SVC) {
      ++svc_total;
      uint64_t x16 = 0, xv[8] = {};
      idroid_exec_get_x(th, 16, &x16);
      for (int r = 0; r < 8; ++r) idroid_exec_get_x(th, static_cast<uint32_t>(r), &xv[r]);
      const uint64_t x0 = xv[0], x1 = xv[1], x2 = xv[2], x3 = xv[3];
      const char* kind = "?";
      const char* name = "?";
      long long number = 0;
      // Classification mirrors trap.cpp:69-110: platform, then the 32-bit
      // ARM time traps (-3/-4), then negative Mach traps, then BSD.
      if (x16 == 0x80000000ull) {
        kind = "platform";
        name = "platform";
        number = static_cast<long long>(static_cast<int32_t>(x3));
      } else if (static_cast<int32_t>(x16) == -3 || static_cast<int32_t>(x16) == -4) {
        kind = "arm_time";
        number = static_cast<long long>(static_cast<int32_t>(x16));
        name = number == -3 ? "MACH_ARM_TRAP_ABSTIME" : "MACH_ARM_TRAP_CONTTIME";
      } else if (static_cast<int64_t>(x16) < 0) {
        kind = "mach";
        number = -static_cast<long long>(static_cast<int64_t>(x16));
        name = idroid::trap::mach_name(static_cast<int>(number));
      } else if (x16 == 0) {
        kind = "bsd_indirect";
        number = static_cast<long long>(x0);
        name = idroid::trap::bsd_name(static_cast<int>(number));
      } else {
        kind = "bsd";
        number = static_cast<long long>(x16);
        name = idroid::trap::bsd_name(static_cast<int>(number));
      }
      std::fprintf(diag(), "svc #%zu: pc=0x%llx imm=0x%x x16=0x%llx kind=%s number=%lld name=%s "
                  "x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx "
                  "blocks=%zu\n",
                  svc_total, static_cast<unsigned long long>(stop.trapping_pc), stop.svc_immediate,
                  static_cast<unsigned long long>(x16), kind, number, name,
                  static_cast<unsigned long long>(xv[0]), static_cast<unsigned long long>(xv[1]),
                  static_cast<unsigned long long>(xv[2]), static_cast<unsigned long long>(xv[3]),
                  static_cast<unsigned long long>(xv[4]), static_cast<unsigned long long>(xv[5]),
                  static_cast<unsigned long long>(xv[6]), static_cast<unsigned long long>(xv[7]),
                  total_blocks);
      {
        const std::vector<HostMap> maps = read_host_maps();
        char s[512], s2[512];
        auto is = [name](const char* n) { return std::strcmp(name, n) == 0; };
        if (is("open") || is("open_nocancel")) {
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: path=\"%s\" flags=0x%llx mode=0x%llx\n", svc_total, s,
                        static_cast<unsigned long long>(xv[1]),
                        static_cast<unsigned long long>(xv[2]));
        } else if (is("openat") || is("openat_nocancel")) {
          if (guest_cstr(maps, xv[1], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: dirfd=%lld path=\"%s\" flags=0x%llx mode=0x%llx\n",
                        svc_total, static_cast<long long>(static_cast<int64_t>(xv[0])), s,
                        static_cast<unsigned long long>(xv[2]),
                        static_cast<unsigned long long>(xv[3]));
        } else if (is("stat64") || is("lstat64") || is("stat64_extended") ||
                   is("lstat64_extended") || is("access") || is("chdir") || is("unlink") ||
                   is("mkdir") || is("rmdir") || is("readlink")) {
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: path=\"%s\" a1=0x%llx a2=0x%llx\n", svc_total, s,
                        static_cast<unsigned long long>(xv[1]),
                        static_cast<unsigned long long>(xv[2]));
        } else if (is("fstatat64") || is("faccessat")) {
          if (guest_cstr(maps, xv[1], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: dirfd=%lld path=\"%s\" a2=0x%llx a3=0x%llx\n", svc_total,
                        static_cast<long long>(static_cast<int64_t>(xv[0])), s,
                        static_cast<unsigned long long>(xv[2]),
                        static_cast<unsigned long long>(xv[3]));
        } else if (is("fsgetpath") || is("fsgetpath_ext")) {
          uint32_t fsid = 0;
          safe_read_guest_word(maps, xv[2], &fsid);
          std::fprintf(diag(), "svc #%zu args: out=0x%llx size=0x%llx fsid=0x%x objid=0x%llx\n", svc_total,
                      static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[1]), fsid,
                      static_cast<unsigned long long>(xv[3]));
        } else if (is("shm_open") || is("shm_unlink") || is("sem_open") || is("sem_unlink")) {
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: name=\"%s\" flags=0x%llx mode=0x%llx\n", svc_total, s,
                        static_cast<unsigned long long>(xv[1]),
                        static_cast<unsigned long long>(xv[2]));
        } else if (is("__mac_syscall")) {
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: policy=\"%s\" call=%llu arg=0x%llx\n", svc_total, s,
                        static_cast<unsigned long long>(xv[1]),
                        static_cast<unsigned long long>(xv[2]));
        } else if (is("sysctl")) {
          uint32_t mib[4] = {};
          const size_t n = std::min<size_t>(static_cast<size_t>(xv[1]), 4);
          for (size_t k = 0; k < n; ++k) safe_read_guest_word(maps, xv[0] + k * 4, &mib[k]);
          std::fprintf(diag(), "svc #%zu args: mib=[%u,%u,%u,%u] namelen=%llu oldp=0x%llx oldlenp=0x%llx "
                      "newp=0x%llx newlen=%llu",
                      svc_total, mib[0], mib[1], mib[2], mib[3],
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]),
                      static_cast<unsigned long long>(xv[3]),
                      static_cast<unsigned long long>(xv[4]),
                      static_cast<unsigned long long>(xv[5]));
          if (xv[1] >= 2 && mib[0] == 0 && mib[1] == 3 && xv[4] != 0 &&
              guest_cstr(maps, xv[4], s, sizeof s))
            std::fprintf(diag(), " name=\"%s\"", s);
          std::fprintf(diag(), "\n");
        } else if (is("sysctlbyname")) {
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: name=\"%s\" oldp=0x%llx oldlenp=0x%llx newp=0x%llx "
                        "newlen=%llu\n",
                        svc_total, s, static_cast<unsigned long long>(xv[1]),
                        static_cast<unsigned long long>(xv[2]),
                        static_cast<unsigned long long>(xv[3]),
                        static_cast<unsigned long long>(xv[4]));
        } else if (is("ioctl")) {
          std::fprintf(diag(), "svc #%zu args: fd=%lld req=0x%llx arg=0x%llx\n", svc_total,
                      static_cast<long long>(static_cast<int64_t>(xv[0])),
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]));
        } else if (is("fcntl") || is("fcntl_nocancel")) {
          std::fprintf(diag(), "svc #%zu args: fd=%lld cmd=%llu arg=0x%llx\n", svc_total,
                      static_cast<long long>(static_cast<int64_t>(xv[0])),
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]));
        } else if (is("close") || is("dup") || is("dup2")) {
          std::fprintf(diag(), "svc #%zu args: fd=%lld a1=%lld\n", svc_total,
                      static_cast<long long>(static_cast<int64_t>(xv[0])),
                      static_cast<long long>(static_cast<int64_t>(xv[1])));
        } else if (is("bsdthread_register")) {
          std::fprintf(diag(), "svc #%zu args: thread_start=0x%llx wqthread=0x%llx pthread_size=0x%llx "
                      "tsd=0x%llx tsd_size=0x%llx dispatchq=0x%llx\n",
                      svc_total, static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]),
                      static_cast<unsigned long long>(xv[3]),
                      static_cast<unsigned long long>(xv[4]),
                      static_cast<unsigned long long>(xv[5]));
        } else if (is("mach_msg2_trap")) {
          std::fprintf(diag(), "svc #%zu args2: x0..x7 = 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n",
                      svc_total, static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]),
                      static_cast<unsigned long long>(xv[3]),
                      static_cast<unsigned long long>(xv[4]),
                      static_cast<unsigned long long>(xv[5]),
                      static_cast<unsigned long long>(xv[6]),
                      static_cast<unsigned long long>(xv[7]));
        } else if (is("platform")) {
          std::fprintf(diag(), "svc #%zu args: x0=0x%llx x3=%llu\n", svc_total,
                      static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[3]));
        } else if (is("gettimeofday")) {
          std::fprintf(diag(), "svc #%zu args: tv=0x%llx tz=0x%llx mach_abs=0x%llx\n", svc_total,
                      static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[1]),
                      static_cast<unsigned long long>(xv[2]));
        } else if (is("getentropy")) {
          std::fprintf(diag(), "svc #%zu args: buf=0x%llx len=%llu\n", svc_total,
                      static_cast<unsigned long long>(xv[0]),
                      static_cast<unsigned long long>(xv[1]));
        } else if (is("write") || is("write_nocancel")) {
          const size_t n = static_cast<size_t>(std::min<uint64_t>(xv[2], 200));
          std::vector<uint8_t> buf(n);
          if (n && safe_read_guest_bytes(maps, xv[1], buf.data(), n)) {
            std::fprintf(diag(), "svc #%zu args: fd=%lld buf=\"", svc_total,
                         static_cast<long long>(static_cast<int64_t>(xv[0])));
            for (size_t k = 0; k < n; ++k) {
              const uint8_t c = buf[k];
              if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') std::fputc(c, diag());
              else if (c == '\n') std::fputs("\\n", diag());
              else std::fprintf(diag(), "\\x%02x", c);
            }
            std::fprintf(diag(), "\"\n");
          }
        } else if (is("posix_spawn")) {
          if (guest_cstr(maps, xv[1], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: path=\"%s\"\n", svc_total, s);
        } else if (is("abort_with_payload") || is("terminate_with_payload")) {
          const bool abort_call = is("abort_with_payload");
          if (guest_cstr(maps, xv[abort_call ? 4 : 5], s, sizeof s))
            std::fprintf(diag(), "svc #%zu args: namespace=%llu code=0x%llx reason=\"%s\"\n",
                        svc_total, static_cast<unsigned long long>(xv[abort_call ? 0 : 1]),
                        static_cast<unsigned long long>(xv[abort_call ? 1 : 2]), s);
        }
        (void)s2;
      }
      std::fflush(diag());
      idroid_exec_set_pc(th, stop.exception_return_pc);
      idroid_exec_bind_thread(th);
      ucontext_t uc{};
      g_fault_signal = 0;
      const bool trap_jumped = sigsetjmp(g_fault_jmp, 1) != 0;
      if (!trap_jumped) {
        idroid::trap::dispatch(&uc);
        idroid_exec_bind_thread(nullptr);
        uint64_t rx0 = 0, rx1 = 0, rpc = 0;
        uint32_t nzcv = 0;
        idroid_exec_get_x(th, 0, &rx0);
        idroid_exec_get_x(th, 1, &rx1);
        idroid_exec_get_nzcv(th, &nzcv);
        idroid_exec_get_pc(th, &rpc);
        std::fprintf(diag(), "svc #%zu result: x0=0x%llx x1=0x%llx carry=%u nzcv=0x%08x pc=0x%llx",
                    svc_total, static_cast<unsigned long long>(rx0),
                    static_cast<unsigned long long>(rx1),
                    static_cast<unsigned>((nzcv >> 29) & 1u), nzcv,
                    static_cast<unsigned long long>(rpc));
        if ((nzcv >> 29) & 1u) {
          if (std::strcmp(kind, "bsd") == 0 || std::strcmp(kind, "bsd_indirect") == 0)
            std::fprintf(diag(), " errno=%llu(%s)", static_cast<unsigned long long>(rx0),
                        darwin_errname(rx0));
        }
        if (std::strcmp(name, "fsgetpath") == 0 || std::strcmp(name, "fsgetpath_ext") == 0) {
          const std::vector<HostMap> maps = read_host_maps();
          char s[512];
          if (guest_cstr(maps, xv[0], s, sizeof s))
            std::fprintf(diag(), " out=\"%s\"", s);
        }
        if (std::strcmp(name, "open") == 0 || std::strcmp(name, "openat") == 0 ||
            std::strcmp(name, "open_nocancel") == 0 || std::strcmp(name, "openat_nocancel") == 0)
          std::fprintf(diag(), " ret_fd=%lld", static_cast<long long>(rx0));
        std::fprintf(diag(), "\n");
        std::fflush(diag());
      } else {
        idroid_exec_bind_thread(nullptr);
        uint64_t pc = 0;
        idroid_exec_get_pc(th, &pc);
        std::fprintf(diag(), "stop=FAULT_IN_TRAP signal=%d address=0x%llx host_rip=0x%llx guest_pc=0x%llx "
                    "blocks=%zu svcs=%zu error=%s\n",
                    static_cast<int>(g_fault_signal),
                    static_cast<unsigned long long>(g_fault_address),
                    static_cast<unsigned long long>(g_fault_host_rip),
                    static_cast<unsigned long long>(pc), total_blocks, svc_total,
                    idroid_exec_last_error());
        print_nearest_mapping(g_fault_address);
        std::fflush(diag());
        break;
      }
      uint64_t exec_entry = 0, exec_sp = 0, exec_exe_mh = 0, exec_dyld_mh = 0;
      if (idroid::proc::translated_exec_take(&exec_entry, &exec_sp, &exec_exe_mh, &exec_dyld_mh)) {
        if (!restart_after_exec(exec_entry, exec_sp, exec_exe_mh, exec_dyld_mh)) break;
      }
      continue;
    }
    if (stop.reason == IDROID_EXEC_STOP_UNMAPPED) {
      // Stela fetches from immutable registered snapshots only. Register the
      // 16 KiB guest page holding pc from the mapped guest memory on demand;
      // a page already covered by a registered range is never copied again.
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      if (is_registered(pc)) {
        std::fprintf(diag(), "stop=ERROR reason=%u pc=0x%llx error=pc already inside a registered range "
                    "but runtime reported UnmappedTarget\n",
                    IDROID_EXEC_STOP_UNMAPPED, static_cast<unsigned long long>(pc));
        std::fflush(diag());
        break;
      }
      uint64_t shared_lo = 0;
      std::vector<uint8_t> shared_bytes;
      if (shared_code_covering(pc, &shared_lo, &shared_bytes)) {
        // Another thread registered this range lazily in its own runtime;
        // replay its code snapshot into this runtime's code cache.
        const auto lazy0 = std::chrono::steady_clock::now();
        rc = idroid_exec_register_code_runtime(rt, shared_lo, shared_bytes.data(),
                                               shared_bytes.size());
        lazy_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lazy0)
                .count();
        if (rc != IDROID_EXEC_OK) {
          std::fprintf(diag(), "stop=ERROR rc=%d pc=0x%llx error=lazy shared register_code at "
                      "0x%llx+0x%llx failed: %s\n",
                      rc, static_cast<unsigned long long>(pc),
                      static_cast<unsigned long long>(shared_lo),
                      static_cast<unsigned long long>(shared_bytes.size()),
                      idroid_exec_last_error());
          std::fflush(diag());
          break;
        }
        registered_ranges[shared_lo] = shared_lo + shared_bytes.size();
        ++lazy_regions;
        ++lazy_copies;
        lazy_bytes += shared_bytes.size();
        continue;
      }
      const std::vector<HostMap> maps = read_host_maps();
      const HostMap* holder = nullptr;
      for (const HostMap& m : maps) {
        if (pc >= m.lo && pc < m.hi) {
          holder = &m;
          break;
        }
      }
      if (holder == nullptr || holder->perms[0] != 'r' || pc + 4 > holder->hi) {
        std::fprintf(diag(), "stop=UNMAPPED reason=%u pc=0x%llx error=guest pc is not in a readable host "
                    "mapping\n",
                    IDROID_EXEC_STOP_UNMAPPED, static_cast<unsigned long long>(pc));
        std::fflush(diag());
        break;
      }
      const uint64_t page_base = idroid::vm::round_down(pc);
      uint64_t base = std::max(page_base, holder->lo) & ~3ull;
      const uint64_t end = std::min(page_base + idroid::vm::kPage, holder->hi);
      if (base > pc || end < pc + 4 || end - base < 4) {
        std::fprintf(diag(), "stop=UNMAPPED reason=%u pc=0x%llx error=cannot form a readable window "
                    "[0x%llx,0x%llx)\n",
                    IDROID_EXEC_STOP_UNMAPPED, static_cast<unsigned long long>(pc),
                    static_cast<unsigned long long>(base), static_cast<unsigned long long>(end));
        std::fflush(diag());
        break;
      }
      const auto lazy0 = std::chrono::steady_clock::now();
      rc = idroid_exec_register_code_runtime(rt, base, reinterpret_cast<const uint8_t*>(base),
                                             static_cast<size_t>(end - base));
      lazy_ms +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lazy0)
              .count();
      if (rc != IDROID_EXEC_OK) {
        std::fprintf(diag(), "stop=ERROR rc=%d pc=0x%llx error=lazy register_code at 0x%llx+0x%llx failed: "
                    "%s\n",
                    rc, static_cast<unsigned long long>(pc), static_cast<unsigned long long>(base),
                    static_cast<unsigned long long>(end - base), idroid_exec_last_error());
        std::fflush(diag());
        break;
      }
      registered_ranges[base] = end;
      shared_code_add(base, reinterpret_cast<const uint8_t*>(base),
                      static_cast<size_t>(end - base));
      ++lazy_regions;
      ++lazy_copies;
      lazy_bytes += end - base;
      continue;
    }
    uint64_t pc = 0;
    idroid_exec_get_pc(th, &pc);
    const std::vector<HostMap> maps = read_host_maps();
    uint32_t word = 0;
    const bool have_word = safe_read_guest_word(maps, pc, &word);
    std::fprintf(diag(), "stop=%s reason=%u pc=0x%llx word=", stop_reason_name(stop.reason), stop.reason,
                static_cast<unsigned long long>(pc));
    if (have_word) std::fprintf(diag(), "0x%08x", word);
    else std::fprintf(diag(), "n/a");
    std::fprintf(diag(), " trapping_pc=0x%llx return_pc=0x%llx blocks=%zu svcs=%zu error=%s\n",
                static_cast<unsigned long long>(stop.trapping_pc),
                static_cast<unsigned long long>(stop.exception_return_pc), total_blocks, svc_total,
                idroid_exec_last_error());
    {
      uint64_t rx[31] = {};
      for (int r = 0; r < 31; ++r) idroid_exec_get_x(th, static_cast<uint32_t>(r), &rx[r]);
      std::fprintf(diag(), "stop_regs:");
      for (int r = 0; r < 31; ++r)
        std::fprintf(diag(), " x%d=0x%llx", r, static_cast<unsigned long long>(rx[r]));
      std::fprintf(diag(), "\n");
      print_frame_chain(maps, rx[29]);
      for (int base_reg : {18, 21}) {
        const uint64_t base = rx[base_reg];
        std::fprintf(diag(), "stop_x%d_q:", base_reg);
        for (int k = 0; k < 8; ++k) {
          uint32_t lo = 0, hi = 0;
          const uint64_t a = base + static_cast<uint64_t>(k) * 8;
          if (safe_read_guest_word(maps, a, &lo) && safe_read_guest_word(maps, a + 4, &hi))
            std::fprintf(diag(), " [%d]=0x%llx", k * 8,
                        static_cast<unsigned long long>((static_cast<uint64_t>(hi) << 32) | lo));
        }
        std::fprintf(diag(), "\n");
      }
      {
        uint32_t lo = 0, hi = 0;
        if (safe_read_guest_word(maps, rx[21] + 24, &lo) &&
            safe_read_guest_word(maps, rx[21] + 28, &hi)) {
          const uint64_t ptr = (static_cast<uint64_t>(hi) << 32) | lo;
          uint32_t w = 0;
          std::fprintf(diag(), "stop_x21_p24: ptr=0x%llx", static_cast<unsigned long long>(ptr));
          if (safe_read_guest_word(maps, ptr, &w)) std::fprintf(diag(), " word=0x%x", w);
          std::fprintf(diag(), "\n");
        }
      }
      {
        uint64_t ipc = stop.trapping_pc;
        uint32_t iw[7] = {};
        int nw = 0;
        for (int k = -3; k <= 3; ++k) {
          const uint64_t a = ipc + static_cast<uint64_t>(k * 4);
          if (a < 4 || !safe_read_guest_word(maps, a, &iw[k + 3])) continue;
          ++nw;
        }
        if (nw > 0) {
          std::fprintf(diag(), "stop_ipc_words: pc=0x%llx", static_cast<unsigned long long>(ipc));
          for (int k = -3; k <= 3; ++k)
            if (safe_read_guest_word(maps, ipc + static_cast<uint64_t>(k * 4), &iw[k + 3]))
              std::fprintf(diag(), " [%+d]=0x%08x", k * 4, iw[k + 3]);
          std::fprintf(diag(), "\n");
        }
        const uint64_t retpc = stop.exception_return_pc;
        uint32_t rw = 0;
        if (retpc != 0 && safe_read_guest_word(maps, retpc, &rw))
          std::fprintf(diag(), "stop_poisoned_target_words: pc=0x%llx word0=0x%08x\n",
                      static_cast<unsigned long long>(retpc), rw);
      }
      uint32_t w = 0;
      uint64_t q = 0;
      const uint64_t a20 = rx[20] + 16;
      if (safe_read_guest_word(maps, a20, &w) && safe_read_guest_word(maps, a20 + 4, &w)) {
        uint32_t lo = 0, hi = 0;
        safe_read_guest_word(maps, a20, &lo);
        safe_read_guest_word(maps, a20 + 4, &hi);
        q = (static_cast<uint64_t>(hi) << 32) | lo;
        std::fprintf(diag(), "stop_mem: [x20+16]=0x%llx\n", static_cast<unsigned long long>(q));
      }
      for (const HostMap& m : maps) {
        if (rx[20] >= m.lo && rx[20] < m.hi)
          std::fprintf(diag(), "stop_map20: [0x%llx,0x%llx) perms=%s\n",
                      static_cast<unsigned long long>(m.lo),
                      static_cast<unsigned long long>(m.hi), m.perms);
      }
      for (int k = 0; k < 8; ++k) {
        uint64_t a = rx[20] + static_cast<uint64_t>(k) * 8;
        uint32_t lo = 0, hi = 0;
        if (safe_read_guest_word(maps, a, &lo) && safe_read_guest_word(maps, a + 4, &hi))
          std::fprintf(diag(), "stop_q20[%d]: 0x%llx\n", k,
                      static_cast<unsigned long long>((static_cast<uint64_t>(hi) << 32) | lo));
      }
      {
        uint64_t target = rx[8] & 0x0000ffffffffffffull;
        uint32_t lo = 0, hi = 0;
        if (safe_read_guest_word(maps, target, &lo) && safe_read_guest_word(maps, target + 4, &hi))
          std::fprintf(diag(), "stop_target: [0x%llx]=0x%08x 0x%08x\n",
                      static_cast<unsigned long long>(target), lo, hi);
      }
    }
    std::fflush(diag());
    GuestStopSignal gs{};
    if (guest_signal_for_stop(stop, idroid_exec_last_error(), pc, &gs)) {
      if (stop.trapping_pc != 0) idroid_exec_set_pc(th, stop.trapping_pc);
      idroid_exec_bind_thread(th);
      idroid::guest_signals_deliver_stop(host_thread, gs.dsig, gs.fault_addr, gs.si_code, pc);
      idroid_exec_bind_thread(nullptr);
      continue;
    }
    break;
  }

  const double run_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_start)
          .count();
  std::fprintf(diag(), "lazy_code_registration: regions=%zu bytes=%llu copies=%zu elapsed_ms=%.3f "
              "rss_kb=%llu\n",
              lazy_regions, static_cast<unsigned long long>(lazy_bytes), lazy_copies, lazy_ms,
              static_cast<unsigned long long>(rss_kb()));
  std::fprintf(diag(), "dyld_run_summary: blocks=%zu svcs=%zu elapsed_ms=%.3f\n", total_blocks, svc_total,
              run_ms);
  std::fflush(diag());
  if (budget_stopped) harness_budget_exit(static_cast<int>(gettid()));
  if (th != nullptr) idroid_exec_thread_destroy(th);
  if (pauth != nullptr) idroid_exec_pauth_context_destroy(pauth);
  if (rt != nullptr) idroid_exec_runtime_destroy(rt);
  return 0;
}

}  // namespace

namespace {

struct TranslatedThreadResources {
  IdroidExecRuntime* rt = nullptr;
  IdroidExecThread* th = nullptr;
  IdroidExecPauthContext* pauth = nullptr;
};

void cleanup_translated_thread(void* arg) {
  auto* res = static_cast<TranslatedThreadResources*>(arg);
  if (res->th != nullptr) { idroid_exec_thread_destroy(res->th); res->th = nullptr; }
  if (res->pauth != nullptr) { idroid_exec_pauth_context_destroy(res->pauth); res->pauth = nullptr; }
  if (res->rt != nullptr) { idroid_exec_runtime_destroy(res->rt); res->rt = nullptr; }
}

const char* classify_svc(const uint64_t xv[4], uint64_t x16, const char* kind, long long* number) {
  *number = 0;
  const char* name = "?";
  if (x16 == 0x80000000ull) {
    kind = "platform";
    name = "platform";
    *number = static_cast<long long>(static_cast<int32_t>(xv[3]));
  } else if (static_cast<int32_t>(x16) == -3 || static_cast<int32_t>(x16) == -4) {
    kind = "arm_time";
    *number = static_cast<long long>(static_cast<int32_t>(x16));
    name = *number == -3 ? "MACH_ARM_TRAP_ABSTIME" : "MACH_ARM_TRAP_CONTTIME";
  } else if (static_cast<int64_t>(x16) < 0) {
    kind = "mach";
    *number = -static_cast<long long>(static_cast<int64_t>(x16));
    name = idroid::trap::mach_name(static_cast<int>(*number));
  } else if (x16 == 0) {
    kind = "bsd_indirect";
    *number = static_cast<long long>(xv[0]);
    name = idroid::trap::bsd_name(static_cast<int>(*number));
  } else {
    kind = "bsd";
    *number = static_cast<long long>(x16);
    name = idroid::trap::bsd_name(static_cast<int>(*number));
  }
  (void)kind;
  return name;
}

void translated_guest_thread_body(const uint64_t* regs, TranslatedThreadResources* res) {
  const int host_tid = static_cast<int>(gettid());
  if (idroid::current_thread() == nullptr) idroid::thread_prepare();
  if (!g_thread_pacga_ready) {
    std::fprintf(diag(), "translated_thread: stopped: software PACGA key is not initialized\n");
    std::fflush(diag());
    std::abort();
  }
  IdroidExecRuntime* rt = nullptr;
  int rc = idroid_exec_runtime_create_with_features(
      g_thread_cache_dir.empty() ? nullptr : g_thread_cache_dir.c_str(),
      IDROID_EXEC_FEATURE_SYSTEM_MODE, &rt);
  if (rc != IDROID_EXEC_OK || rt == nullptr) {
    std::fprintf(diag(), "translated_thread: runtime create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    std::fflush(diag());
    std::abort();
  }
  res->rt = rt;

  std::map<uint64_t, uint64_t> own;
  {
    const auto ranges = shared_code_snapshot();
    for (const auto& range : ranges) {
      rc = idroid_exec_register_code_runtime(rt, range.first, range.second.data(),
                                             range.second.size());
      if (rc != IDROID_EXEC_OK) {
        std::fprintf(diag(),
                     "translated_thread: register_code at 0x%llx+0x%llx failed: rc=%d (%s)\n",
                     static_cast<unsigned long long>(range.first),
                     static_cast<unsigned long long>(range.second.size()), rc,
                     idroid_exec_last_error());
        std::fflush(diag());
        std::abort();
      }
      own[range.first] = range.first + range.second.size();
    }
  }
  auto is_registered = [&own](uint64_t addr) {
    auto it = own.upper_bound(addr);
    if (it == own.begin()) return false;
    --it;
    return addr >= it->first && addr < it->second;
  };

  IdroidExecPauthContext* pauth = nullptr;
  rc = idroid_exec_pauth_context_create_disabled_with_generic_key(
      IDROID_EXEC_ADDRESS_SPACE, g_thread_pacga_key, &pauth);
  if (rc != IDROID_EXEC_OK || pauth == nullptr) {
    std::fprintf(diag(), "translated_thread: PA context create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    std::fflush(diag());
    std::abort();
  }
  res->pauth = pauth;

  IdroidExecThread* th = nullptr;
  rc = idroid_exec_thread_create(&th);
  if (rc != IDROID_EXEC_OK || th == nullptr) {
    std::fprintf(diag(), "translated_thread: thread create failed: rc=%d (%s)\n", rc,
                 idroid_exec_last_error());
    std::fflush(diag());
    std::abort();
  }
  res->th = th;

  // entry.S idroid_enter_guest_regs: regs[0..7] = x0..x7, regs[8] = sp,
  // regs[9] = pc, regs[10] = x18; x8..x17 and x19..x30 start at zero.
  for (int r = 0; r < 8; ++r) idroid_exec_set_x(th, static_cast<uint32_t>(r), regs[r]);
  for (int r = 8; r < 31; ++r)
    if (r != 18) idroid_exec_set_x(th, static_cast<uint32_t>(r), 0);
  idroid_exec_set_x(th, 18, regs[10]);
  idroid_exec_set_sp(th, regs[8]);
  idroid_exec_set_pc(th, regs[9]);
  std::fprintf(diag(),
               "translated_thread: tid=%d pc=0x%llx sp=0x%llx x18=0x%llx ranges=%zu\n", host_tid,
               static_cast<unsigned long long>(regs[9]),
               static_cast<unsigned long long>(regs[8]),
               static_cast<unsigned long long>(regs[10]), own.size());
  std::fflush(diag());

  auto report_thread_stop = [host_tid](const char* what, uint64_t pc, const IdroidExecStop& stop) {
    std::fprintf(diag(),
                 "translated_thread stop=%s tid=%d pc=0x%llx trapping_pc=0x%llx blocks=%llu "
                 "error=%s\n",
                 what, host_tid, static_cast<unsigned long long>(pc),
                 static_cast<unsigned long long>(stop.trapping_pc),
                 static_cast<unsigned long long>(stop.blocks_executed),
                 idroid_exec_last_error());
    std::fflush(diag());
  };
  auto abort_thread_stop = [&](const char* what, uint64_t pc, const IdroidExecStop& stop) {
    report_thread_stop(what, pc, stop);
    std::abort();
  };

  for (;;) {
    if (g_budget_root_requested)
      harness_budget_root_exit(host_tid);
    const uint64_t used = g_shared_blocks.load();
    if (used >= g_shared_budget) {
      std::fprintf(diag(), "translated_thread stop=BUDGET tid=%d blocks_used=%llu\n", host_tid,
                   static_cast<unsigned long long>(used));
      std::fflush(diag());
      harness_budget_exit(host_tid);
    }
    {
      idroid_exec_bind_thread(th);
      idroid::guest_signals_deliver_pending(idroid::current_thread());
      idroid_exec_bind_thread(nullptr);
    }
    const uint64_t remaining = g_shared_budget - used;
    IdroidExecStop stop{};
    rc = IDROID_EXEC_OK;
    g_fault_signal = 0;
    const bool jumped = sigsetjmp(g_fault_jmp, 1) != 0;
    if (jumped) {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      GuestCheckInfo check = diagnose_guest_check(rt, g_fault_host_rip);
      uint64_t sp = 0, fxv[4] = {};
      idroid_exec_get_sp(th, &sp);
      for (int r = 0; r < 4; ++r) idroid_exec_get_x(th, static_cast<uint32_t>(r), &fxv[r]);
      std::fprintf(diag(),
                   "translated_thread stop=FAULT tid=%d signal=%d address=0x%llx host_rip=0x%llx "
                   "guest_pc=0x%llx error=%s\n",
                   host_tid, static_cast<int>(g_fault_signal),
                   static_cast<unsigned long long>(g_fault_address),
                   static_cast<unsigned long long>(g_fault_host_rip),
                   static_cast<unsigned long long>(pc), idroid_exec_last_error());
      std::fprintf(diag(),
                   "translated_thread stop=FAULT regs: tid=%d sp=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx\n",
                   host_tid, static_cast<unsigned long long>(sp),
                   static_cast<unsigned long long>(fxv[0]),
                   static_cast<unsigned long long>(fxv[1]),
                   static_cast<unsigned long long>(fxv[2]),
                   static_cast<unsigned long long>(fxv[3]));
      if (check.found && check.site.site_kind != 2)
        std::fprintf(diag(),
                     "translated_thread stop=FAULT site: tid=%d block_pc=0x%llx guest_pc=0x%llx word=0x%08x site=%u offset=0x%llx\n",
                     host_tid, static_cast<unsigned long long>(check.site.block_pc),
                     static_cast<unsigned long long>(check.site.guest_pc),
                     check.site.instruction_word, check.site.site_kind,
                     static_cast<unsigned long long>(check.site.native_offset));
      print_nearest_mapping(g_fault_address);
      if (check.found && check.site.site_kind == 2) {
        std::fprintf(diag(),
                     "translated_thread stop=GUEST_CHECK tid=%d host_rip=0x%llx "
                     "block_pc=0x%llx guest_pc=0x%llx word=0x%08x site=%u offset=0x%llx\n",
                     host_tid, static_cast<unsigned long long>(g_fault_host_rip),
                     static_cast<unsigned long long>(check.site.block_pc),
                     static_cast<unsigned long long>(check.site.guest_pc),
                     check.site.instruction_word, check.site.site_kind,
                     static_cast<unsigned long long>(check.site.native_offset));
      }
      std::fflush(diag());
      GuestStopSignal gs{};
      bool have_signal = guest_signal_for_host_check(check, &gs);
      if (!have_signal)
        have_signal = guest_signal_for_fault(static_cast<int>(g_fault_signal), pc,
                                             g_fault_address, &gs);
      if (have_signal) {
        uint64_t deliver_pc = check.found ? check.site.guest_pc : pc;
        if (check.found) idroid_exec_set_pc(th, check.site.guest_pc);
        idroid_exec_bind_thread(th);
        idroid::guest_signals_deliver_stop(idroid::current_thread(), gs.dsig, gs.fault_addr,
                                           gs.si_code, deliver_pc);
        idroid_exec_bind_thread(nullptr);
        continue;
      }
      std::fprintf(diag(), "translated_thread abort: unhandled host signal %d rip=0x%llx\n",
                   static_cast<int>(g_fault_signal),
                   static_cast<unsigned long long>(g_fault_host_rip));
      std::fflush(diag());
      std::abort();
    }
    rc = idroid_exec_run_with_system_and_pauth(rt, th, pauth, 0, 0, remaining, &stop);
    g_shared_blocks.fetch_add(stop.blocks_executed);
    if (rc == IDROID_EXEC_OK && stop.reason == IDROID_EXEC_STOP_BUDGET) {
      std::fprintf(diag(), "translated_thread stop=BUDGET tid=%d blocks_used=%llu\n", host_tid,
                   static_cast<unsigned long long>(g_shared_blocks.load()));
      std::fflush(diag());
      harness_budget_exit(host_tid);
    }
    if (rc != IDROID_EXEC_OK) {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      abort_thread_stop("ERROR", pc, stop);
    }
    if (stop.reason == IDROID_EXEC_STOP_SVC) {
      uint64_t x16 = 0, xv[4] = {};
      idroid_exec_get_x(th, 16, &x16);
      for (int r = 0; r < 4; ++r) idroid_exec_get_x(th, static_cast<uint32_t>(r), &xv[r]);
      const char* kind = "?";
      long long number = 0;
      const char* name = classify_svc(xv, x16, kind, &number);
      std::fprintf(diag(),
                   "translated_thread svc: tid=%d x16=0x%llx number=%lld name=%s pc=0x%llx "
                   "blocks=%llu",
                   host_tid, static_cast<unsigned long long>(x16), number, name,
                   static_cast<unsigned long long>(stop.trapping_pc),
                   static_cast<unsigned long long>(stop.blocks_executed));
      const bool log_shm = std::strcmp(name, "shm_open") == 0 ||
                           std::strcmp(name, "shm_unlink") == 0 ||
                           std::strcmp(name, "sem_open") == 0 ||
                           std::strcmp(name, "sem_unlink") == 0;
      if (log_shm) {
        const std::vector<HostMap> maps = read_host_maps();
        char nm[512];
        if (guest_cstr(maps, xv[0], nm, sizeof nm))
          std::fprintf(diag(),
                       "translated_thread svc args: tid=%d name=%s path=\"%s\" flags=0x%llx "
                       "mode=0x%llx\n",
                       host_tid, name, nm, static_cast<unsigned long long>(xv[1]),
                       static_cast<unsigned long long>(xv[2]));
      }
      if (std::strcmp(name, "posix_spawn") == 0) {
        const std::vector<HostMap> maps = read_host_maps();
        uint64_t x1 = 0;
        idroid_exec_get_x(th, 1, &x1);
        char spath[512];
        if (guest_cstr(maps, x1, spath, sizeof spath))
          std::fprintf(diag(), " path=\"%s\"", spath);
      } else if (std::strcmp(name, "reboot") == 0) {
        uint64_t x1 = 0;
        idroid_exec_get_x(th, 1, &x1);
        std::fprintf(diag(), " x0=0x%llx x1=0x%llx",
                     static_cast<unsigned long long>(xv[0]),
                     static_cast<unsigned long long>(x1));
      }
      std::fprintf(diag(), "\n");
      std::fflush(diag());
      idroid_exec_set_pc(th, stop.exception_return_pc);
      idroid_exec_bind_thread(th);
      ucontext_t uc{};
      g_fault_signal = 0;
      const bool trap_jumped = sigsetjmp(g_fault_jmp, 1) != 0;
      if (!trap_jumped) {
        idroid::trap::dispatch(&uc);
        if (log_shm) {
          uint64_t rx0 = 0;
          uint32_t nzcv = 0;
          idroid_exec_get_x(th, 0, &rx0);
          idroid_exec_get_nzcv(th, &nzcv);
          std::fprintf(diag(),
                       "translated_thread svc result: tid=%d name=%s x0=0x%llx carry=%u\n",
                       host_tid, name, static_cast<unsigned long long>(rx0),
                       static_cast<unsigned>((nzcv >> 29) & 1u));
          std::fflush(diag());
        }
        idroid_exec_bind_thread(nullptr);
        std::fflush(diag());
      } else {
        idroid_exec_bind_thread(nullptr);
        uint64_t pc = 0;
        idroid_exec_get_pc(th, &pc);
        std::fprintf(diag(),
                     "translated_thread stop=FAULT_IN_TRAP tid=%d signal=%d address=0x%llx "
                     "host_rip=0x%llx guest_pc=0x%llx error=%s\n",
                     host_tid, static_cast<int>(g_fault_signal),
                     static_cast<unsigned long long>(g_fault_address),
                     static_cast<unsigned long long>(g_fault_host_rip),
                     static_cast<unsigned long long>(pc), idroid_exec_last_error());
        print_nearest_mapping(g_fault_address);
        std::fflush(diag());
        std::abort();
      }
      uint64_t exec_entry = 0, exec_sp = 0, exec_exe_mh = 0, exec_dyld_mh = 0;
      if (idroid::proc::translated_exec_take(&exec_entry, &exec_sp, &exec_exe_mh, &exec_dyld_mh)) {
        // posix_spawn/execve in a secondary translated thread (and its forked child
        // process): proc::exec_image has mapped the new image and dyld and recorded
        // the entry. Replace this thread's translator runtime with the new image,
        // as the main run loop's restart_after_exec does for pid-level execs.
        std::fprintf(diag(),
                     "translated_thread: exec tid=%d entry=0x%llx sp=0x%llx exe_mh=0x%llx "
                     "dyld_mh=0x%llx\n",
                     host_tid, static_cast<unsigned long long>(exec_entry),
                     static_cast<unsigned long long>(exec_sp),
                     static_cast<unsigned long long>(exec_exe_mh),
                     static_cast<unsigned long long>(exec_dyld_mh));
        std::fflush(diag());
        idroid::loader::Image new_exe, new_dyld;
        new_exe.mh = exec_exe_mh;
        new_dyld.mh = exec_dyld_mh;
        std::vector<DyldSegment> new_dyld_seg, new_exe_seg;
        uint64_t new_dyld_slide = 0, new_dyld_tramp = 0, new_exe_slide = 0, new_exe_tramp = 0;
        if (!parse_dyld_segments(new_dyld, &new_dyld_seg, &new_dyld_slide, &new_dyld_tramp) ||
            !parse_dyld_segments(new_exe, &new_exe_seg, &new_exe_slide, &new_exe_tramp)) {
          std::fprintf(diag(),
                       "translated_thread: cannot parse new image segments after exec tid=%d\n",
                       host_tid);
          std::fflush(diag());
          std::abort();
        }
        size_t new_restored = restore_dyld_svc_sites(new_dyld_seg, new_dyld_tramp);
        size_t new_tramp_refs = count_tramp_refs_in(new_dyld_seg, new_dyld_tramp);
        std::vector<GuestCodeRange> new_ranges;
        for (const DyldSegment& seg : new_dyld_seg)
          if ((seg.initprot & 4) && seg.filesize)
            new_ranges.push_back({seg.vmaddr, seg.filesize, "dyld"});
        for (const DyldSegment& seg : new_exe_seg)
          if ((seg.initprot & 4) && seg.filesize)
            new_ranges.push_back({seg.vmaddr, seg.filesize, "executable"});
        if (new_tramp_refs != 0)
          new_ranges.push_back({new_dyld_tramp, idroid::vm::kPage, "trampoline"});
        std::fprintf(diag(),
                     "translated_thread: exec ranges=%zu restored_svc=%zu tramp_refs=%zu "
                     "trampoline=0x%llx\n",
                     new_ranges.size(), new_restored, new_tramp_refs,
                     static_cast<unsigned long long>(new_dyld_tramp));
        std::fflush(diag());
        if (res->th != nullptr) { idroid_exec_thread_destroy(res->th); res->th = nullptr; }
        if (res->pauth != nullptr) {
          idroid_exec_pauth_context_destroy(res->pauth);
          res->pauth = nullptr;
        }
        if (res->rt != nullptr) {
          idroid_exec_runtime_destroy(res->rt);
          res->rt = nullptr;
        }
        th = nullptr;
        pauth = nullptr;
        rt = nullptr;
        own.clear();
        shared_code_clear();
        rc = idroid_exec_runtime_create_with_features(
            g_thread_cache_dir.empty() ? nullptr : g_thread_cache_dir.c_str(),
            IDROID_EXEC_FEATURE_SYSTEM_MODE, &rt);
        if (rc != IDROID_EXEC_OK || rt == nullptr) {
          std::fprintf(diag(),
                       "translated_thread: exec runtime create failed: tid=%d rc=%d (%s)\n",
                       host_tid, rc, idroid_exec_last_error());
          std::fflush(diag());
          std::abort();
        }
        res->rt = rt;
        for (const GuestCodeRange& r : new_ranges) {
          rc = idroid_exec_register_code_runtime(rt, r.lo,
                                                 reinterpret_cast<const uint8_t*>(r.lo),
                                                 static_cast<size_t>(r.len));
          if (rc != IDROID_EXEC_OK) {
            std::fprintf(diag(),
                         "translated_thread: exec register_code %s at 0x%llx+0x%llx failed: "
                         "tid=%d rc=%d (%s)\n",
                         r.kind, static_cast<unsigned long long>(r.lo),
                         static_cast<unsigned long long>(r.len), host_tid, rc,
                         idroid_exec_last_error());
            std::fflush(diag());
            std::abort();
          }
          own[r.lo] = r.lo + r.len;
          shared_code_add(r.lo, reinterpret_cast<const uint8_t*>(r.lo),
                          static_cast<size_t>(r.len));
        }
        rc = idroid_exec_pauth_context_create_disabled_with_generic_key(
            IDROID_EXEC_ADDRESS_SPACE, g_thread_pacga_key, &pauth);
        if (rc != IDROID_EXEC_OK || pauth == nullptr) {
          std::fprintf(diag(),
                       "translated_thread: exec PA context create failed: tid=%d rc=%d (%s)\n",
                       host_tid, rc, idroid_exec_last_error());
          std::fflush(diag());
          std::abort();
        }
        res->pauth = pauth;
        rc = idroid_exec_thread_create(&th);
        if (rc != IDROID_EXEC_OK || th == nullptr) {
          std::fprintf(diag(),
                       "translated_thread: exec thread create failed: tid=%d rc=%d (%s)\n",
                       host_tid, rc, idroid_exec_last_error());
          std::fflush(diag());
          std::abort();
        }
        res->th = th;
        idroid_exec_set_x(th, 30, 0);
        idroid_exec_set_sp(th, exec_sp);
        idroid_exec_set_pc(th, exec_entry);
        std::fprintf(diag(),
                     "translated_thread: exec resumed tid=%d pc=0x%llx sp=0x%llx x30=0\n",
                     host_tid, static_cast<unsigned long long>(exec_entry),
                     static_cast<unsigned long long>(exec_sp));
        std::fflush(diag());
      }
      continue;
    }
    if (stop.reason == IDROID_EXEC_STOP_UNMAPPED) {
      uint64_t pc = 0;
      idroid_exec_get_pc(th, &pc);
      if (is_registered(pc)) {
        std::fprintf(diag(),
                     "translated_thread stop=ERROR tid=%d pc=0x%llx error=pc already inside a "
                     "registered range but runtime reported UnmappedTarget\n",
                     host_tid, static_cast<unsigned long long>(pc));
        std::fflush(diag());
        std::abort();
      }
      uint64_t shared_lo = 0;
      std::vector<uint8_t> shared_bytes;
      if (shared_code_covering(pc, &shared_lo, &shared_bytes)) {
        rc = idroid_exec_register_code_runtime(rt, shared_lo, shared_bytes.data(),
                                               shared_bytes.size());
        if (rc != IDROID_EXEC_OK) {
          std::fprintf(diag(),
                       "translated_thread stop=ERROR tid=%d rc=%d pc=0x%llx error=lazy shared "
                       "register_code at 0x%llx+0x%llx failed: %s\n",
                       host_tid, rc, static_cast<unsigned long long>(pc),
                       static_cast<unsigned long long>(shared_lo),
                       static_cast<unsigned long long>(shared_bytes.size()),
                       idroid_exec_last_error());
          std::fflush(diag());
          std::abort();
        }
        own[shared_lo] = shared_lo + shared_bytes.size();
        continue;
      }
      const std::vector<HostMap> maps = read_host_maps();
      const HostMap* holder = nullptr;
      for (const HostMap& m : maps) {
        if (pc >= m.lo && pc < m.hi) {
          holder = &m;
          break;
        }
      }
      if (holder == nullptr || holder->perms[0] != 'r' || pc + 4 > holder->hi) {
        std::fprintf(diag(),
                     "translated_thread stop=UNMAPPED tid=%d reason=%u pc=0x%llx error=guest pc "
                     "is not in a readable host mapping\n",
                     host_tid, IDROID_EXEC_STOP_UNMAPPED, static_cast<unsigned long long>(pc));
        std::fflush(diag());
        std::abort();
      }
      const uint64_t page_base = idroid::vm::round_down(pc);
      uint64_t base = std::max(page_base, holder->lo) & ~3ull;
      const uint64_t end = std::min(page_base + idroid::vm::kPage, holder->hi);
      if (base > pc || end < pc + 4 || end - base < 4) {
        std::fprintf(diag(),
                     "translated_thread stop=UNMAPPED tid=%d reason=%u pc=0x%llx error=cannot form "
                     "a readable window [0x%llx,0x%llx)\n",
                     host_tid, IDROID_EXEC_STOP_UNMAPPED, static_cast<unsigned long long>(pc),
                     static_cast<unsigned long long>(base), static_cast<unsigned long long>(end));
        std::fflush(diag());
        std::abort();
      }
      rc = idroid_exec_register_code_runtime(rt, base, reinterpret_cast<const uint8_t*>(base),
                                             static_cast<size_t>(end - base));
      if (rc != IDROID_EXEC_OK) {
        std::fprintf(diag(),
                     "translated_thread stop=ERROR tid=%d rc=%d pc=0x%llx error=lazy "
                     "register_code at 0x%llx+0x%llx failed: %s\n",
                     host_tid, rc, static_cast<unsigned long long>(pc),
                     static_cast<unsigned long long>(base),
                     static_cast<unsigned long long>(end - base), idroid_exec_last_error());
        std::fflush(diag());
        std::abort();
      }
      own[base] = end;
      shared_code_add(base, reinterpret_cast<const uint8_t*>(base),
                      static_cast<size_t>(end - base));
      continue;
    }
    uint64_t pc = 0;
    idroid_exec_get_pc(th, &pc);
    report_thread_stop(stop_reason_name(stop.reason), pc, stop);
    GuestStopSignal gs{};
    if (guest_signal_for_stop(stop, idroid_exec_last_error(), pc, &gs)) {
      if (stop.trapping_pc != 0) idroid_exec_set_pc(th, stop.trapping_pc);
      idroid_exec_bind_thread(th);
      idroid::guest_signals_deliver_stop(idroid::current_thread(), gs.dsig, gs.fault_addr,
                                         gs.si_code, pc);
      idroid_exec_bind_thread(nullptr);
      continue;
    }
    std::abort();
  }
}

}  // namespace

extern "C" void idroid_translated_guest_thread_enter(const uint64_t* regs) {
  TranslatedThreadResources res{};
  pthread_cleanup_push(cleanup_translated_thread, &res);
  translated_guest_thread_body(regs, &res);
  pthread_cleanup_pop(1);
  pthread_exit(nullptr);
}

int idroid_exec_selftest_main(int argc, char** argv) {
  bool requested = false;
  const char* probe_root = nullptr;
  const char* run_root = nullptr;
  const char* run_exe = "/usr/bin/true";
  int run_argc = 0;
  char** run_argv = nullptr;
  bool log_trap = false;
  bool log_load = false;
  HarnessDeviceArgs dev_args;
  const char* cache_dir = nullptr;
  uint32_t probe_features = IDROID_EXEC_FEATURE_SYSTEM_MODE;
  size_t dyld_budget = 5000;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--exec-selftest") == 0) {
      requested = true;
    } else if (std::strcmp(argv[i], "--dyld-probe") == 0) {
      if (i + 1 >= argc) {
        std::fprintf(diag(), "ikernel: --dyld-probe needs a firmware root directory\n");
        return 2;
      }
      probe_root = argv[++i];
    } else if (std::strcmp(argv[i], "--dyld-run") == 0) {
      if (i + 1 >= argc) {
        std::fprintf(diag(), "ikernel: --dyld-run needs a firmware root directory\n");
        return 2;
      }
      run_root = argv[++i];
    } else if (std::strcmp(argv[i], "--log") == 0) {
      if (i + 1 >= argc) {
        std::fprintf(diag(), "ikernel: --log needs a value\n");
        return 2;
      }
      const char* value = argv[++i];
      char buf[256];
      std::snprintf(buf, sizeof buf, "%s", value);
      for (char* tok = std::strtok(buf, ","); tok; tok = std::strtok(nullptr, ",")) {
        if (std::strcmp(tok, "trap") == 0) log_trap = true;
        if (std::strcmp(tok, "load") == 0) log_load = true;
      }
    } else if (std::strcmp(argv[i], "--budget") == 0) {
      if (i + 1 >= argc || !parse_budget(argv[i + 1], &dyld_budget)) {
        std::fprintf(diag(), "ikernel: --budget needs a non-negative integer block count\n");
        return 2;
      }
      ++i;
    } else if (std::strcmp(argv[i], "--cache-dir") == 0) {
      if (i + 1 >= argc || argv[i + 1][0] == '\0') {
        std::fprintf(diag(), "ikernel: --cache-dir needs a directory path\n");
        return 2;
      }
      cache_dir = argv[++i];
    } else if (std::strcmp(argv[i], "--exe") == 0) {
      if (i + 1 >= argc || argv[i + 1][0] != '/') {
        std::fprintf(diag(), "ikernel: --exe needs an absolute guest path\n");
        return 2;
      }
      run_exe = argv[++i];
    } else if (std::strcmp(argv[i], "--init-devices") == 0) {
      dev_args.init_devices = true;
    } else if (std::strcmp(argv[i], "--panel") == 0 && i + 1 < argc) {
      dev_args.panel = argv[++i];
    } else if (std::strcmp(argv[i], "--panel-port") == 0 && i + 1 < argc) {
      dev_args.panel_port = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--refresh") == 0 && i + 1 < argc) {
      dev_args.refresh_hz = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--touch-rotate") == 0 && i + 1 < argc) {
      dev_args.touch_rotate = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
      dev_args.serial = argv[++i];
    } else if (std::strcmp(argv[i], "--gpu") == 0 && i + 1 < argc) {
      dev_args.gpu_host = argv[++i];
    } else if (std::strcmp(argv[i], "--gpu-record") == 0 && i + 1 < argc) {
      dev_args.gpu_record = argv[++i];
    } else if (std::strcmp(argv[i], "--") == 0) {
      run_argv = argv + i + 1;
      run_argc = argc - i - 1;
      break;
    } else if (std::strcmp(argv[i], "--features") == 0) {
      if (i + 1 >= argc) {
        std::fprintf(diag(), "ikernel: --features needs a feature mask\n");
        return 2;
      }
      char* end = nullptr;
      const unsigned long mask = std::strtoul(argv[++i], &end, 0);
      if (end == argv[i] || *end != '\0' || mask > 0xfffffffful) {
        std::fprintf(diag(), "ikernel: invalid --features mask\n");
        return 2;
      }
      probe_features = static_cast<uint32_t>(mask);
    }
  }
  if (run_root != nullptr)
    return run_dyld_run(run_root, dyld_budget, log_trap, log_load, cache_dir, run_exe, run_argc, run_argv,
                        dev_args);
  if (probe_root != nullptr) return run_dyld_probe(probe_root, dyld_budget, cache_dir, probe_features);
  if (!requested) return -1;

  IdroidExecRuntime* rt = nullptr;
  int rc = idroid_exec_runtime_create(nullptr, &rt);
  if (rc != IDROID_EXEC_OK) {
    std::fprintf(diag(), "exec selftest: runtime create failed: rc=%d (%s)\n",
                 rc, idroid_exec_last_error());
  }

  bool result[11] = {false, false, false, false, false, false,
                     false, false, false, false, false};
  std::string case9_line;
  std::string case11_line;
  if (rt != nullptr) {
    result[0] = case1_mov_ret(rt);
    result[1] = case2_sum_loop(rt);
    result[2] = case3_store_load(rt);
    result[3] = case4_svc(rt);
    result[4] = case5_mul_neon(rt);
    result[5] = case6_trap_dispatch(rt);
    idroid_exec_runtime_destroy(rt);
  }

  IdroidExecRuntime* system_mode_rt = nullptr;
  rc = idroid_exec_runtime_create_with_features(nullptr, IDROID_EXEC_FEATURE_SYSTEM_MODE,
                                                &system_mode_rt);
  if (rc != IDROID_EXEC_OK || system_mode_rt == nullptr) {
    std::fprintf(diag(), "exec selftest: SYSTEM_MODE runtime create failed: rc=%d (%s)\n",
                 rc, idroid_exec_last_error());
    case9_line = std::string("CASE 9: ERROR SYSTEM_MODE runtime create failed: ") +
                 idroid_exec_last_error();
  } else {
    // CASE 7 and 8 run through idroid_exec_run_with_system under the exact
    // SYSTEM_MODE (0x79) profile; CASE 9-11 also supply the PA context.
    result[6] = case7_system_registers(system_mode_rt);
    result[7] = case8_unknown_system_register(system_mode_rt);
    IdroidExecPauthContext* pauth = nullptr;
    rc = idroid_exec_pauth_context_create(IDROID_EXEC_ADDRESS_SPACE, kTestPauthKeys, &pauth);
    if (rc != IDROID_EXEC_OK || pauth == nullptr) {
      std::fprintf(diag(), "exec selftest: PA context create failed: rc=%d (%s)\n",
                   rc, idroid_exec_last_error());
      case9_line = std::string("CASE 9: ERROR PA context create failed: ") +
                   idroid_exec_last_error();
      case11_line = std::string("CASE 11: ERROR PA context create failed: ") +
                    idroid_exec_last_error();
    } else {
      result[8] = case9_pauth_system(system_mode_rt, pauth, &case9_line);
      result[9] = case10_system_mode_pa(system_mode_rt, pauth);
      result[10] = case11_pa_auth_failure(system_mode_rt, pauth, &case11_line);
      idroid_exec_pauth_context_destroy(pauth);
    }
    idroid_exec_runtime_destroy(system_mode_rt);
  }

  bool all = true;
  for (int i = 0; i < 11; ++i) {
    if (i == 8 && !case9_line.empty()) {
      std::printf("%s\n", case9_line.c_str());
    } else if (i == 10 && !case11_line.empty()) {
      std::printf("%s\n", case11_line.c_str());
    } else {
      std::printf("CASE %d: %s\n", i + 1, result[i] ? "PASS" : "FAIL");
    }
    all = all && result[i];
  }
  return all ? 0 : 1;
}
