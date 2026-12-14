// SPDX-License-Identifier: GPL-3.0-or-later

// The pace of the commpage's CPU quiescent counter (commpage.cpp): one step a trap at most, and
// each at least kStepHz's interval after the one before could be seen, whichever threads and
// processes take them. Times are the caller's, so that tests/host/commpagetest.cpp can take them
// in any order.
#pragma once
#include <atomic>
#include <cstdint>

namespace idroid::quiescent {

inline constexpr uint64_t kStepHz = 250;

// When the last step was seen, in ticks of `frequency` a second, with the lowest bit clear; or,
// with it set, when somebody began the step that is being made.
using Pace = std::atomic<uint64_t>;

struct Claim {
  uint64_t counter;  // what it is before this step
  uint64_t pace;     // what marks the step as this caller's
};

// Whether a step is due at `now`, and then the caller's alone to publish.
inline bool claim(std::atomic<uint64_t>& counter, Pace& pace, uint64_t now, uint64_t frequency, Claim* c) {
  uint64_t last = pace.load(std::memory_order_acquire);
  // A step begun is somebody's to finish, and nobody takes another meanwhile. Only a second later
  // is it taken over: its thread was stopped or its process has died.
  const uint64_t wait = last & 1 ? frequency : frequency / kStepHz;
  // Signed: another thread may have stepped at a later time than this one read.
  if (static_cast<int64_t>(now - (last & ~1ull)) < static_cast<int64_t>(wait)) return false;
  *c = {counter.load(std::memory_order_relaxed), now | 1};
  return pace.compare_exchange_strong(last, c->pace, std::memory_order_acquire);
}

// `now` is read after the step could be seen: the next one is due an interval after that. A step
// taken over meanwhile changes nothing here.
template <class Now>
void publish(std::atomic<uint64_t>& counter, Pace& pace, Claim c, Now now) {
  counter.compare_exchange_strong(c.counter, c.counter + 1, std::memory_order_seq_cst);
  pace.compare_exchange_strong(c.pace, now() & ~1ull, std::memory_order_release);
}

}  // namespace idroid::quiescent
