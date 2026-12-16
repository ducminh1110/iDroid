// SPDX-License-Identifier: GPL-3.0-or-later

// Watches connected AF_UNIX client sockets for peer disconnect (EPOLLRDHUP / EPOLLHUP /
// EPOLLERR) on one epoll thread so long waits (WaitCompletions, display_wait) sleep with
// zero periodic polling while still waking immediately when a guest process exits.
#pragma once
#include <errno.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

class PeerWatcher {
 public:
  struct Watch {
    uint64_t id = 0;
    std::atomic<bool> gone{false};
    std::atomic<bool> fallback{false};  // watcher thread failed; fall back to peer_gone(fd) polling
  };

  using OnGone = std::function<void(uint64_t)>;

  PeerWatcher() = default;
  ~PeerWatcher() { stop(); }

  PeerWatcher(const PeerWatcher&) = delete;
  PeerWatcher& operator=(const PeerWatcher&) = delete;

  bool start(OnGone on_gone) {
    std::lock_guard<std::mutex> hold(lock_);
    if (epfd_ >= 0) return true;
    const int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return false;
    const int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) {
      close(ep);
      return false;
    }
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = 0;  // reserved for stop_efd_
    if (epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) != 0) {
      close(efd);
      close(ep);
      return false;
    }
    epfd_ = ep;
    stop_efd_ = efd;
    failed_ = false;
    on_gone_ = std::move(on_gone);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() {
    std::thread worker;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (epfd_ < 0) return;
      const uint64_t one = 1;
      (void)!write(stop_efd_, &one, sizeof one);
      worker = std::move(thread_);
    }
    if (worker.joinable()) worker.join();
    std::lock_guard<std::mutex> hold(lock_);
    watches_.clear();
    if (stop_efd_ >= 0) {
      close(stop_efd_);
      stop_efd_ = -1;
    }
    if (epfd_ >= 0) {
      close(epfd_);
      epfd_ = -1;
    }
  }

  // Registers `fd` for peer-disconnect events. Returns null if the watcher is not running
  // or registration failed, so callers can fall back to polling peer_gone(fd).
  std::shared_ptr<Watch> add(int fd) {
    std::lock_guard<std::mutex> hold(lock_);
    if (epfd_ < 0 || failed_ || fd < 0) return nullptr;
    uint64_t id = ++next_id_;
    if (id == 0) id = ++next_id_;
    auto w = std::make_shared<Watch>();
    w->id = id;
    watches_.emplace(id, w);
    epoll_event ev{};
    ev.events = EPOLLRDHUP | EPOLLHUP | EPOLLERR | EPOLLONESHOT;
    ev.data.u64 = id;
    if (epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
      watches_.erase(id);
      return nullptr;
    }
    return w;
  }

  void remove(uint64_t id, int fd) {
    std::lock_guard<std::mutex> hold(lock_);
    if (epfd_ >= 0 && fd >= 0) (void)epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
    watches_.erase(id);
  }

 private:
  void run() {
    pthread_setname_np(pthread_self(), "peer-watch");
    epoll_event events[16];
    for (;;) {
      const int n = epoll_wait(epfd_, events, 16, -1);
      if (n < 0) {
        if (errno == EINTR) continue;
        // Wake active waiters to switch to polling fallback without marking healthy peers gone.
        std::vector<uint64_t> all;
        {
          std::lock_guard<std::mutex> hold(lock_);
          failed_ = true;
          all.reserve(watches_.size());
          for (auto& [id, w] : watches_) {
            w->fallback.store(true, std::memory_order_release);
            all.push_back(id);
          }
        }
        for (uint64_t id : all) on_gone_(id);
        return;
      }
      uint64_t triggered[16];
      int count = 0;
      bool stopping = false;
      {
        std::lock_guard<std::mutex> hold(lock_);
        for (int i = 0; i < n; ++i) {
          const uint64_t id = events[i].data.u64;
          if (id == 0) {
            stopping = true;
            continue;
          }
          auto it = watches_.find(id);
          if (it != watches_.end()) {
            it->second->gone.store(true, std::memory_order_release);
            triggered[count++] = id;
          }
        }
      }
      for (int i = 0; i < count; ++i) on_gone_(triggered[i]);
      if (stopping) return;
    }
  }

  std::mutex lock_;
  int epfd_ = -1;
  int stop_efd_ = -1;
  bool failed_ = false;
  uint64_t next_id_ = 0;
  std::unordered_map<uint64_t, std::shared_ptr<Watch>> watches_;
  OnGone on_gone_;
  std::thread thread_;
};
