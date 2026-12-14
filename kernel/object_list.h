// SPDX-License-Identifier: GPL-3.0-or-later

// A process's own kernel objects, named by their number: each stays where it is and none is
// removed, so a thread can go on using one while another thread adds more.
#pragma once
#include <atomic>
#include <cstdint>
#include <new>
#include <utility>

#include "lock.h"

namespace idroid {

template <class T>
class ObjectList {
 public:
  // Makes T{args...} and gives its number.
  template <class... Args>
  uint64_t add(Args&&... args) {
    Hold hold(lock_);
    const uint64_t i = size_.load(std::memory_order_relaxed);
    const Place p = place(i);
    if (!blocks_[p.block]) blocks_[p.block] = static_cast<T*>(::operator new(sizeof(T) * (kFirst << p.block)));
    new (&blocks_[p.block][p.at]) T{std::forward<Args>(args)...};
    size_.store(i + 1, std::memory_order_release);  // only now can another thread see it
    return i;
  }
  // The object of a number, or null where there is none. Takes no lock.
  T* at(uint64_t i) {
    if (i >= size_.load(std::memory_order_acquire)) return nullptr;
    const Place p = place(i);
    return &blocks_[p.block][p.at];
  }
  // In a fork's child: the lock may be held by a thread that is not here. What that thread was
  // adding has no number yet.
  void reset_after_fork() { new (&lock_) Lock(); }

 private:
  // Blocks of kFirst, 2 * kFirst, 4 * kFirst... objects.
  static constexpr uint64_t kFirst = 16;
  struct Place { unsigned block; uint64_t at; };
  static Place place(uint64_t i) {
    const unsigned block = 63 - __builtin_clzll(i / kFirst + 1);
    return {block, i - kFirst * ((uint64_t{1} << block) - 1)};
  }
  Lock lock_;
  std::atomic<uint64_t> size_{0};
  T* blocks_[48] = {};
};

}  // namespace idroid
