// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of gpu-host's PeerWatcher: normal traffic stays quiet, idle waits do zero
// polling wakeups, and peer disconnect wakes the condition variable immediately.
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "../../gpu/host/peer_watch.hpp"

namespace {

int failures;

void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

uint64_t read_tid_vcs(int tid) {
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/status", tid);
  FILE* f = fopen(path, "r");
  if (!f) return 0;
  char line[256];
  unsigned long long v = 0;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "voluntary_ctxt_switches:\t%llu", &v) == 1) break;
  }
  fclose(f);
  return v;
}

}  // namespace

int main() {
  std::mutex lock;
  std::condition_variable cv;
  std::atomic<uint64_t> last_gone{0};
  std::atomic<int> gone_count{0};

  PeerWatcher watcher;
  check(watcher.start([&](uint64_t id) {
    {
      std::lock_guard<std::mutex> hold(lock);
      last_gone.store(id, std::memory_order_release);
      gone_count.fetch_add(1, std::memory_order_acq_rel);
    }
    cv.notify_all();
  }), "PeerWatcher starts");

  // 1. Normal SOCK_SEQPACKET traffic must not trigger gone.
  int sv[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0, "socketpair succeeds");
  auto w = watcher.add(sv[0]);
  check(w != nullptr, "watcher.add registers socket");

  const char msg[] = "ping";
  check(send(sv[1], msg, sizeof msg, 0) == static_cast<ssize_t>(sizeof msg), "peer sends packet");
  char buf[16] = {};
  check(recv(sv[0], buf, sizeof buf, 0) == static_cast<ssize_t>(sizeof msg), "server reads packet");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  check(!w->gone.load(std::memory_order_acquire) && gone_count.load() == 0,
        "normal traffic does not trigger peer-gone");

  // 2. Waiting thread does zero wakeups while peer stays idle, and wakes immediately on close.
  std::atomic<int> waiter_tid{0};
  std::atomic<bool> waiter_asleep{false};
  std::atomic<bool> woke_on_gone{false};
  std::atomic<int64_t> wake_us{-1};
  bool close_recorded = false;
  std::chrono::steady_clock::time_point closed_at{};
  std::thread waiter([&] {
    waiter_tid.store(static_cast<int>(syscall(SYS_gettid)), std::memory_order_release);
    std::unique_lock<std::mutex> hold(lock);
    waiter_asleep.store(true, std::memory_order_release);
    const bool woke = cv.wait_for(hold, std::chrono::seconds(2), [&] {
      return w->gone.load(std::memory_order_acquire) && close_recorded;
    });
    woke_on_gone.store(woke, std::memory_order_release);
    if (woke) {
      wake_us.store(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - closed_at)
                        .count(),
                    std::memory_order_release);
    }
  });
  while (!waiter_asleep.load(std::memory_order_acquire))
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const int tid = waiter_tid.load(std::memory_order_acquire);
  const uint64_t vcs0 = read_tid_vcs(tid);
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  const uint64_t vcs1 = read_tid_vcs(tid);
  check(vcs1 == vcs0, "idle waiter has zero voluntary wakeups over 600 ms");

  {
    std::lock_guard<std::mutex> hold(lock);
    closed_at = std::chrono::steady_clock::now();
    close_recorded = true;
  }
  close(sv[1]);
  waiter.join();
  const int64_t lat = wake_us.load(std::memory_order_acquire);
  check(woke_on_gone.load(std::memory_order_acquire) && w->gone.load(std::memory_order_acquire) &&
            last_gone.load() == w->id,
        "peer close triggers watch and callback");
  check(lat >= 0 && lat < 500000, "peer close wakes waiter within 500 ms");
  watcher.remove(w->id, sv[0]);
  close(sv[0]);

  // 3. Socket whose peer already closed before add() triggers immediately.
  int sv2[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv2) == 0, "second socketpair succeeds");
  close(sv2[1]);
  auto w2 = watcher.add(sv2[0]);
  check(w2 != nullptr, "add succeeds on already-closed peer");
  {
    std::unique_lock<std::mutex> hold(lock);
    cv.wait_for(hold, std::chrono::milliseconds(200),
                [&] { return w2->gone.load(std::memory_order_acquire); });
  }
  check(w2->gone.load(std::memory_order_acquire), "already-closed peer triggers immediately");
  watcher.remove(w2->id, sv2[0]);
  close(sv2[0]);

  watcher.stop();
  return failures ? 1 : 0;
}
