// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
inline constexpr uint64_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint64_t kFrequency = 24000000;
uint64_t frequency();
uint64_t absolute_time();
void update_fast_time(bool allow);
// Moves the CPU quiescent counter on when its time has come. Called on guest traps (trap.cpp).
void quiescent_tick();
// CNTVCT_EL0 ticks per second. Validate CNTFRQ_EL0 against CLOCK_MONOTONIC_RAW before
// forking, since some hosts return inconsistent values across reads.
uint64_t host_frequency();
uint64_t reported_frequency();  // original register sample for diagnostics
}  // namespace idroid::commpage
