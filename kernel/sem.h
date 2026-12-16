// SPDX-License-Identifier: GPL-3.0-or-later

// The value of a POSIX semaphore (sem_wait, sem_trywait, sem_post): a counter shared by
// every process that maps it, with a futex to sleep the waiters at zero.
#pragma once
#include <atomic>
#include <cstdint>

namespace idroid::sem {

// Takes one from *value, sleeping while it is zero (sem_wait).
void wait(std::atomic<uint32_t>* value);

// Takes one if *value is not zero; darwin::EAGAIN_ when it is (sem_trywait).
int trywait(std::atomic<uint32_t>* value);

// Adds one and wakes the waiters (sem_post).
void post(std::atomic<uint32_t>* value);

}  // namespace idroid::sem
