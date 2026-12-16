// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

#include "darwin.h"

namespace idroid::trap::sysctl_detail {

// Writes a sysctl.name2oid reply (an int[] OID) into the guest's oldp/oldlenp
// buffers, matching XNU's copyin/copyout and ENOMEM/EFAULT semantics.
// Returns 0 on success or a Darwin errno (EFAULT_ / ENOMEM_) on failure.
template <typename CopyIn, typename CopyOut>
int write_oid_reply(uint64_t oldp, uint64_t oldlenp, const void* oid, uint64_t size,
                    CopyIn&& copy_in, CopyOut&& copy_out) {
  namespace d = idroid::darwin;
  if (!oldlenp) return oldp ? d::EFAULT_ : 0;
  uint64_t cap = 0;
  if (oldp && !copy_in(&cap, oldlenp, sizeof cap)) return d::EFAULT_;
  if (!copy_out(oldlenp, &size, sizeof size)) return d::EFAULT_;
  if (!oldp) return 0;
  if (cap < size) return d::ENOMEM_;
  return copy_out(oldp, oid, static_cast<size_t>(size)) ? 0 : d::EFAULT_;
}

}  // namespace idroid::trap::sysctl_detail
