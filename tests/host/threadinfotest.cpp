// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Mach thread_info (MIG_thread_info = 3612, kernel/mig.cpp + kernel/signals.cpp):
// verifies THREAD_BASIC_INFO (3), THREAD_IDENTIFIER_INFO (4), and THREAD_EXTENDED_INFO (5)
// on both the calling thread (RUSAGE_THREAD fast path) and a peer thread (/proc/self/task/<tid>),
// plus short-buffer, unknown-flavor, retired-thread, and invalid-kobject error handling.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/ipc.h"
#include "../../kernel/iokit.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

namespace idroid {

uint32_t g_log_mask = 0;
char g_exe_path[1024] = "threadinfotest";

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

// Stubs for unused subsystems referenced by other switch arms in mig.cpp / signals.cpp.
namespace vm {
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { return 1; }
int protect(uint64_t, uint64_t, int) { return 0; }
int deallocate(uint64_t, uint64_t) { return 0; }
bool write_held(uint64_t) { return false; }
uint64_t mapped_bytes() { return 0; }
}  // namespace vm

namespace ipc {
int current_task() { return 0; }
int32_t pid_of_task(int) { return getpid(); }
uint32_t task_port_name(int, int32_t) { return 0; }
int host_special_get(int, uint32_t*) { return 4; }
int host_special_set(int, uint32_t) { return 0; }
int special_port_get(int, int, uint32_t*) { return 4; }
int special_port_set(int, int, uint32_t) { return 0; }
uint32_t semaphore_create(int32_t) { return 0; }
uint64_t semaphore_destroy(uint32_t) { return 0; }
void eventlink_create(uint32_t[2]) {}
uint64_t eventlink_destroy(uint32_t) { return 0; }
uint64_t eventlink_associate(uint32_t, uint8_t) { return 0; }
int registered_get(int, int, uint32_t*) { return 4; }
int registered_set(int, int, uint32_t) { return 0; }
int port_deallocate(uint32_t) { return 0; }
int port_get_refs(int, uint32_t, uint32_t, uint32_t*) { return 4; }
int port_get_context(uint32_t, uint64_t*) { return 4; }
int port_set_context(uint32_t, uint64_t) { return 0; }
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
void processor_set_counts(uint32_t& tasks, uint32_t& threads) { tasks = 1; threads = 1; }
bool port_space_basic_info(int, uint32_t& table_size, uint32_t& inuse) { table_size = 0; inuse = 0; return false; }
}  // namespace ipc

namespace proc {
int32_t self_pid() { return getpid(); }
void stay_if_ending() {}
int32_t asid_of_pid(int32_t) { return 100000; }
bool cred_of_pid(int32_t, Cred*) { return false; }
Cred& cred() { static Cred c{}; return c; }
int32_t host_pid_of(int32_t) { return -1; }
int task_of_pid(int32_t) { return -1; }
int32_t memorystatus_level() { return 0; }
bool host_mem_available_bytes(uint64_t*) { return false; }
int task_suspend_resume(int, bool) { return 0; }
bool crash_report(int, int, uint64_t, uint64_t, uint64_t, uint64_t) { return false; }
int darwin_signal_to_linux(int s) { return s; }
void note_exit(int) {}
}  // namespace proc

namespace memobj {
int make_entry(uint64_t*, uint64_t, uint32_t, uint32_t, uint32_t*) { return 4; }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int map_entry_remote(int, uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int remap_remote(int, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int remap(uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int vm_copy(uint64_t, uint64_t, uint64_t) { return 4; }
Ledger ledger_of(uint64_t) { return Ledger::kNone; }
int logical_prot(uint64_t, int p) { return p; }
bool cow_fault(uint64_t) { return false; }
bool region(uint64_t, Region*) { return false; }
}  // namespace memobj

namespace identity {
bool ios() { return true; }
}  // namespace identity

namespace iokit {
bool serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return false; }
}  // namespace iokit

namespace kevent {
void dump_state() {}
}  // namespace kevent

namespace trap {
void dispatch(Ctx&, int) {}
int translate_signal(int s) { return s; }
bool deliver_signal(int, const siginfo_t*, ucontext_t*) { return false; }
int32_t audit_auid_of(int32_t) { return -1; }
bool entitlement(const char*, const char*, char*, size_t) { return false; }
}  // namespace trap

namespace loader {
struct CrashInfo { uint64_t addr; const char* name; };
int crash_infos(CrashInfo*, int) { return 0; }
bool image_at(uint64_t, char*, size_t, uint64_t*) { return false; }
}  // namespace loader

namespace isa {
bool emulate(ucontext_t*, uint32_t) { return false; }
}  // namespace isa

namespace isa_compat {
void note_copy(uint64_t, uint64_t, uint64_t) {}
}  // namespace isa_compat

namespace commpage {
uint64_t absolute_time() { return 0; }
}  // namespace commpage

}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool ok, const char* what) {
  if (!ok) {
    printf("FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

static constexpr uint32_t kMigThreadInfo = 3612;
static constexpr int32_t kKernSuccess = 0;
static constexpr int32_t kKernInvalidArgument = 4;
static constexpr int32_t kKernFailure = 5;

struct ReplyView {
  uint32_t id = 0;
  int32_t ret = -1;
  uint32_t count = 0;
  uint32_t words[128] = {};
};

static bool call_thread_info(uint32_t port, mig::Kobj kind, int32_t flavor, uint32_t count,
                             uint32_t payload_bytes, ReplyView* out) {
  uint8_t body[16] = {};
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(body, kNdr, 8);
  memcpy(body + 8, &flavor, 4);
  memcpy(body + 12, &count, 4);

  mig::Request rq{};
  rq.size = 24 + 8 + payload_bytes;
  rq.remote = port;
  rq.local = 0x2003;
  rq.id = kMigThreadInfo;
  rq.body = body;
  if (!mig::parse(rq)) return false;

  trap::Ctx ctx{};
  uint8_t reply[1024] = {};
  uint32_t rsize = 0;
  uint64_t notifier = 0;
  mig::serve(ctx, kind, rq, reply, sizeof reply, &rsize, &notifier);
  if (rsize < 36) return false;
  memcpy(&out->id, reply + 20, 4);
  memcpy(&out->ret, reply + 32, 4);
  if (out->ret == kKernSuccess) {
    if (rsize < 40) return false;
    memcpy(&out->count, reply + 36, 4);
    if (out->count > 128 || rsize < 40 + 4 * out->count) return false;
    memcpy(out->words, reply + 40, 4 * out->count);
  }
  return true;
}

struct PeerState {
  static constexpr uint32_t kPort = 0x5103;
  static constexpr uint64_t kTsd = 0x16f056780ull;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<ThreadHost*> th{nullptr};
  std::atomic<int32_t> tid{0};
};

static void* peer_main(void* arg) {
  auto* p = static_cast<PeerState*>(arg);
  prctl(PR_SET_NAME, "peer ) worker", 0, 0, 0);
  ThreadHost* th = thread_prepare();
  th->tsd = PeerState::kTsd;
  __atomic_store_n(&th->thread_port, PeerState::kPort, __ATOMIC_RELEASE);
  p->tid.store(th->host_tid, std::memory_order_release);
  p->th.store(th, std::memory_order_release);
  p->ready.store(true, std::memory_order_release);
  while (!p->stop.load(std::memory_order_acquire)) usleep(1000);
  thread_retire();
  return nullptr;
}

int main() {
  constexpr uint32_t kSelfPort = 0x5003;
  constexpr uint64_t kSelfTsd = 0x16f012340ull;
  prctl(PR_SET_NAME, "twoyi-test", 0, 0, 0);
  ThreadHost* self = thread_prepare();
  self->tsd = kSelfTsd;
  __atomic_store_n(&self->thread_port, kSelfPort, __ATOMIC_RELEASE);

  // 1. Self THREAD_BASIC_INFO (flavor 3, count 10), including larger input count.
  ReplyView r1{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 10, 8, &r1), "self basic reply parsed");
  check(r1.id == kMigThreadInfo + 100, "self basic reply id");
  check(r1.ret == kKernSuccess && r1.count == 10, "self basic KERN_SUCCESS count 10");
  int32_t b1[10];
  memcpy(b1, r1.words, sizeof b1);
  check(b1[0] >= 0 && b1[1] >= 0 && b1[1] < 1000000, "self basic user_time range");
  check(b1[2] >= 0 && b1[3] >= 0 && b1[3] < 1000000, "self basic system_time range");
  check(b1[5] == 1 && b1[6] == 1 && b1[8] == 0, "self basic policy=TIMESHARE state=RUNNING susp=0");

  // Burn some user CPU and verify CPU sample stays valid and monotonic.
  volatile uint64_t sink = 0;
  for (uint64_t i = 0; i < 2000000; ++i) sink = sink + i;
  (void)sink;

  ReplyView r2{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 32, 8, &r2), "self basic oversized count parsed");
  check(r2.ret == kKernSuccess && r2.count == 10, "self basic oversized count clamped to 10");
  int32_t b2[10];
  memcpy(b2, r2.words, sizeof b2);
  uint64_t t1 = static_cast<uint64_t>(b1[0]) * 1000000ull + static_cast<uint64_t>(b1[1]) +
                static_cast<uint64_t>(b1[2]) * 1000000ull + static_cast<uint64_t>(b1[3]);
  uint64_t t2 = static_cast<uint64_t>(b2[0]) * 1000000ull + static_cast<uint64_t>(b2[1]) +
                static_cast<uint64_t>(b2[2]) * 1000000ull + static_cast<uint64_t>(b2[3]);
  check(t2 >= t1, "self basic CPU time monotonic");

  // 2. Self THREAD_IDENTIFIER_INFO (flavor 4, count 6; oversized count preserved like XNU).
  ReplyView rid{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 6, 8, &rid), "self identifier parsed");
  check(rid.ret == kKernSuccess && rid.count == 6, "self identifier KERN_SUCCESS count 6");
  uint64_t ids[3];
  memcpy(ids, rid.words, sizeof ids);
  check(ids[0] == static_cast<uint64_t>(gettid()), "self identifier thread_id == host tid");
  check(ids[1] == kSelfTsd && ids[2] == 0, "self identifier thread_handle == tsd");

  ReplyView rid_big{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 32, 8, &rid_big),
        "self identifier oversized parsed");
  check(rid_big.ret == kKernSuccess && rid_big.count == 32,
        "self identifier oversized count preserved (matches XNU)");

  // 3. Self THREAD_EXTENDED_INFO (flavor 5, count 28).
  ReplyView rext{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 5, 28, 8, &rext), "self extended parsed");
  check(rext.ret == kKernSuccess && rext.count == 28, "self extended KERN_SUCCESS count 28");
  const uint8_t* eb = reinterpret_cast<const uint8_t*>(rext.words);
  uint64_t ext_ns[2];
  memcpy(ext_ns, eb, sizeof ext_ns);
  check(ext_ns[0] + ext_ns[1] >= t2 * 1000ull, "self extended CPU time in nanoseconds >= basic");
  int32_t ext_meta[8];
  memcpy(ext_meta, eb + 16, sizeof ext_meta);
  check(ext_meta[1] == 1 && ext_meta[2] == 1 && ext_meta[5] == 31 && ext_meta[7] == 63,
        "self extended policy/state/pri");
  check(strcmp(reinterpret_cast<const char*>(eb + 48), "twoyi-test") == 0, "self extended name");

  // 4. Peer thread (/proc/self/task/<tid>/stat + comm + suspended state + retired).
  PeerState peer{};
  pthread_t pt{};
  int prc = create_host_thread(&pt, nullptr, peer_main, &peer);
  check(prc == 0, "peer thread created");
  if (prc != 0) fatal("create_host_thread failed: %d", prc);
  while (!peer.ready.load(std::memory_order_acquire)) usleep(500);

  ReplyView pb{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pb), "peer basic parsed");
  check(pb.ret == kKernSuccess && pb.count == 10, "peer basic KERN_SUCCESS count 10");
  int32_t pbi[10];
  memcpy(pbi, pb.words, sizeof pbi);
  check(pbi[0] >= 0 && pbi[1] >= 0 && pbi[1] < 1000000 && pbi[2] >= 0 && pbi[3] >= 0 && pbi[3] < 1000000,
        "peer basic CPU time range");
  check(pbi[5] == 1 && (pbi[6] == 1 || pbi[6] == 3) && pbi[8] == 0, "peer basic running/waiting");

  ReplyView pidr{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 4, 6, 8, &pidr), "peer identifier parsed");
  check(pidr.ret == kKernSuccess && pidr.count == 6, "peer identifier KERN_SUCCESS count 6");
  uint64_t pids[3];
  memcpy(pids, pidr.words, sizeof pids);
  check(pids[0] == static_cast<uint64_t>(peer.tid.load()) && pids[1] == PeerState::kTsd,
        "peer identifier matches tid/tsd");

  ReplyView pext{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 5, 28, 8, &pext), "peer extended parsed");
  check(pext.ret == kKernSuccess && pext.count == 28, "peer extended KERN_SUCCESS count 28");
  uint64_t pext_ns[2];
  memcpy(pext_ns, pext.words, sizeof pext_ns);
  uint64_t pt1 = static_cast<uint64_t>(pbi[0]) * 1000000ull + static_cast<uint64_t>(pbi[1]) +
                 static_cast<uint64_t>(pbi[2]) * 1000000ull + static_cast<uint64_t>(pbi[3]);
  check(pext_ns[0] + pext_ns[1] >= pt1 * 1000ull, "peer extended CPU time in nanoseconds >= basic");
  check(strcmp(reinterpret_cast<const char*>(pext.words) + 48, "peer ) worker") == 0, "peer extended name");

  // Unrecoverable procfs sampling failure (EMFILE) on a live peer must return KERN_FAILURE,
  // not fabricated zero CPU times / running state.
  struct rlimit orig_nofile{};
  if (getrlimit(RLIMIT_NOFILE, &orig_nofile) == 0) {
    struct rlimit zero_nofile = orig_nofile;
    zero_nofile.rlim_cur = 0;
    if (setrlimit(RLIMIT_NOFILE, &zero_nofile) == 0) {
      ReplyView pfail{};
      bool parsed = call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pfail);
      (void)setrlimit(RLIMIT_NOFILE, &orig_nofile);
      check(parsed && pfail.ret == kKernFailure, "live peer stat EMFILE returns KERN_FAILURE");
    }
  }

  // Suspended thread reports TH_STATE_STOPPED (2) and suspend_count == 1.
  ThreadHost* pth = peer.th.load(std::memory_order_acquire);
  __atomic_store_n(&pth->suspend_count, 1, __ATOMIC_SEQ_CST);
  ReplyView psusp{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &psusp), "peer suspended parsed");
  int32_t psbi[10];
  memcpy(psbi, psusp.words, sizeof psbi);
  check(psusp.ret == kKernSuccess && psbi[6] == 2 && psbi[8] == 1, "peer suspended state=STOPPED susp=1");
  __atomic_store_n(&pth->suspend_count, 0, __ATOMIC_SEQ_CST);

  peer.stop.store(true, std::memory_order_release);
  pthread_join(pt, nullptr);

  ReplyView pgone{};
  check(call_thread_info(PeerState::kPort, mig::Kobj::kThread, 3, 10, 8, &pgone), "retired peer reply parsed");
  check(pgone.ret == kKernInvalidArgument, "retired peer returns KERN_INVALID_ARGUMENT");

  // 5. Error paths: short buffers, unknown flavor, invalid kobject, unknown port, short request.
  ReplyView err{};
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 9, 8, &err) && err.ret == kKernInvalidArgument,
        "basic short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 4, 5, 8, &err) && err.ret == kKernInvalidArgument,
        "identifier short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 5, 27, 8, &err) && err.ret == kKernInvalidArgument,
        "extended short count rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 99, 32, 8, &err) && err.ret == kKernInvalidArgument,
        "unknown flavor rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kTask, 3, 10, 8, &err) && err.ret == kKernInvalidArgument,
        "non-thread kobject rejected");
  check(call_thread_info(0x9999, mig::Kobj::kThread, 3, 10, 8, &err) && err.ret == kKernInvalidArgument,
        "unknown port rejected");
  check(call_thread_info(kSelfPort, mig::Kobj::kThread, 3, 10, 4, &err) && err.ret == kKernInvalidArgument,
        "truncated request rejected");

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
