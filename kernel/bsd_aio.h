// SPDX-License-Identifier: GPL-3.0-or-later

// POSIX asynchronous I/O (Darwin syscalls 313..320 and 421): aio_read, aio_write,
// aio_fsync, aio_error, aio_return, aio_suspend, aio_cancel and lio_listio.
// ABI layouts and constants come from Darwin <sys/aio.h>, <sys/signal.h> and <sys/fcntl.h>.
#pragma once
#include <cstddef>
#include <cstdint>

#include "trap.h"

namespace idroid::bsd_aio {

// Darwin <sys/aio.h> return codes and list I/O opcodes/modes.
inline constexpr int kAioAllDone = 0x1;
inline constexpr int kAioCanceled = 0x2;
inline constexpr int kAioNotCanceled = 0x4;

inline constexpr int kLioNop = 0x0;
inline constexpr int kLioRead = 0x1;
inline constexpr int kLioWrite = 0x2;
inline constexpr int kLioNoWait = 0x1;
inline constexpr int kLioWait = 0x2;
inline constexpr int kAioListioMax = 16;

// Darwin <sys/signal.h> sigev_notify values.
inline constexpr int kSigevNone = 0;
inline constexpr int kSigevSignal = 1;
inline constexpr int kSigevThread = 3;

// Darwin <sys/fcntl.h> sync flags accepted by aio_fsync (plus legacy 0 -> O_SYNC).
inline constexpr int kDarwinOSync = 0x0080;
inline constexpr int kDarwinODSync = 0x400000;

// Darwin arm64 LP64 struct sigevent (32 bytes).
struct DarwinSigevent {
  int32_t notify;
  int32_t signo;
  uint64_t value;
  uint64_t notify_function;
  uint64_t notify_attributes;
};
static_assert(sizeof(DarwinSigevent) == 32);

// Darwin arm64 LP64 struct aiocb (80 bytes).
struct DarwinAiocb {
  int32_t fildes;
  int32_t pad0;
  int64_t offset;
  uint64_t buf;
  uint64_t nbytes;
  int32_t reqprio;
  int32_t pad1;
  DarwinSigevent sigevent;
  int32_t lio_opcode;
  int32_t pad2;
};
static_assert(sizeof(DarwinAiocb) == 80);
static_assert(__builtin_offsetof(DarwinAiocb, offset) == 8);
static_assert(__builtin_offsetof(DarwinAiocb, buf) == 16);
static_assert(__builtin_offsetof(DarwinAiocb, nbytes) == 24);
static_assert(__builtin_offsetof(DarwinAiocb, reqprio) == 32);
static_assert(__builtin_offsetof(DarwinAiocb, sigevent) == 40);
static_assert(__builtin_offsetof(DarwinAiocb, lio_opcode) == 72);

// Host/guest seams so host unit tests can exercise kernel/bsd_aio.cpp directly without
// guest memory mappings or signal delivery machinery.
struct Ops {
  bool (*copy_in)(void* dst, uint64_t src, size_t n);
  bool (*range_in_guest)(uint64_t addr, size_t n);
  bool (*prepare_write)(uint64_t addr, size_t n);
  void (*deliver_signal)(int darwin_sig);
  int log_fd = 1000;
};

// Dispatches Darwin BSD syscalls 313..320 and 421. Returns true when handled.
bool call(int num, const uint64_t* a, trap::Sys* out, const Ops& ops);

// Discards all tracked requests and resets lock state (in a forked child or on exec).
void reset();

}  // namespace idroid::bsd_aio
