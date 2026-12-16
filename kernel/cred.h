// SPDX-License-Identifier: GPL-3.0-or-later

// The setuid family's rules for one id axis (user or group), as XNU has them
// (bsd/kern/kern_prot.c: setuid, seteuid, setreuid, and the gid twins that share their
// rules): the superuser sets any id, and setuid/setgid all three of them; another process
// only moves between the ids its credential already has, and setreuid/setregid also makes
// the saved id the new effective one when neither id asked for is it.
#pragma once
#include <cstdint>

namespace idroid::cred {

// (uid_t)-1 and (gid_t)-1: this id of setreuid/setregid is not changed.
inline constexpr uint32_t kNone = 0xffffffffu;

// One axis of a process's credential: the real, effective and saved id.
struct Ids {
  uint32_t real, eff, saved;
};

// The system call whose rule applies: setuid/setgid, seteuid/setegid, or
// setreuid/setregid.
enum Which : int { kSet, kSetEffective, kSetBoth };

// Applies one to ids. a is the id (setuid, seteuid) or the real id (setreuid), b the
// effective id of setreuid (kNone: keep it). privileged is whether the caller is the
// superuser, whose effective id is 0. Returns false when XNU answers EPERM, and ids is
// then as it was.
bool set_ids(Ids& ids, Which which, uint32_t a, uint32_t b, bool privileged);

// A set-user-ID or set-group-ID image moves the effective id to the file's owner/group when
// its bit is set. Darwin exec then copies the resulting effective id into the saved id; the
// real id stays. Bits not set leave the effective id unchanged, but saved still follows it.
void exec_setid(Ids& ids, uint32_t file_id, bool setid_bit);

}  // namespace idroid::cred
