// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of cred::set_ids (built for Android, run on the device): the setuid family's
// rules for one id axis, as XNU has them. The superuser sets any id, and setuid/setgid
// all three; another process only moves between the ids its credential has, and
// setreuid/setregid also makes the saved id the new effective one when neither id asked
// for is it.
//   scripts/test-host.sh
#include <cstdio>

#include "../../kernel/cred.h"

using namespace idroid;

static int failures;

struct Case {
  const char* name;
  cred::Which which;
  uint32_t a, b;
  bool privileged;
  cred::Ids before;
  bool allowed;
  cred::Ids after;  // what the credential is afterwards, refused calls unchanged
};

static void run(const Case& c) {
  cred::Ids ids = c.before;
  const bool allowed = cred::set_ids(ids, c.which, c.a, c.b, c.privileged);
  const bool same = ids.real == c.after.real && ids.eff == c.after.eff && ids.saved == c.after.saved;
  if (allowed == c.allowed && same) {
    printf("ok %s\n", c.name);
    return;
  }
  printf("FAIL %s: got %s %u/%u/%u, want %s %u/%u/%u\n", c.name, allowed ? "allowed" : "EPERM",
         ids.real, ids.eff, ids.saved, c.allowed ? "allowed" : "EPERM", c.after.real,
         c.after.eff, c.after.saved);
  ++failures;
}

int main() {
  using cred::kNone;
  using cred::kSet;
  using cred::kSetBoth;
  using cred::kSetEffective;
  const bool root = true, user = false;
  const Case cases[] = {
      // setuid/setgid
      {"setuid: root sets all three", kSet, 501, 0, root, {0, 0, 0}, true, {501, 501, 501}},
      {"setuid: another sets the effective to the real", kSet, 501, 0, user, {501, 502, 503},
       true, {501, 501, 503}},
      {"setuid: another sets the effective to the saved", kSet, 503, 0, user, {501, 502, 503},
       true, {501, 503, 503}},
      {"setuid: another cannot set the effective id itself", kSet, 502, 0, user, {501, 502, 503},
       false, {501, 502, 503}},
      // seteuid/setegid
      {"seteuid: root sets only the effective id", kSetEffective, 501, 0, root, {0, 0, 0}, true,
       {0, 501, 0}},
      {"seteuid: another sets the effective to the real", kSetEffective, 501, 0, user,
       {501, 502, 503}, true, {501, 501, 503}},
      {"seteuid: another sets the effective to the saved", kSetEffective, 503, 0, user,
       {501, 502, 503}, true, {501, 503, 503}},
      {"seteuid: another cannot set an id it has not", kSetEffective, 504, 0, user,
       {501, 502, 503}, false, {501, 502, 503}},
      // setreuid/setregid
      {"setreuid: an id may be set to the effective one", kSetBoth, 700, kNone, user, {0, 700, 0},
       true, {700, 700, 700}},
      {"setreuid: the saved id follows the effective one", kSetBoth, kNone, 1000, user,
       {1000, 0, 0}, true, {1000, 1000, 1000}},
      {"setreuid: a real id set to the saved keeps it", kSetBoth, 503, kNone, user,
       {501, 502, 503}, true, {503, 502, 503}},
      {"setreuid: another cannot set a real id it has not", kSetBoth, 504, kNone, user,
       {501, 502, 503}, false, {501, 502, 503}},
      {"setreuid: another cannot set an effective id it has not", kSetBoth, kNone, 504, user,
       {501, 502, 503}, false, {501, 502, 503}},
      {"setreuid: root sets any id", kSetBoth, 501, 502, root, {0, 0, 0}, true, {501, 502, 502}},
      {"setreuid: both kept still drops the saved id", kSetBoth, kNone, kNone, user,
       {1000, 501, 0}, true, {1000, 501, 501}},
      {"setregid: an id may be set to the effective one", kSetBoth, 700, kNone, user, {0, 700, 0},
       true, {700, 700, 700}},
      {"setregid: the saved id follows the effective one", kSetBoth, kNone, 1000, user,
       {1000, 0, 0}, true, {1000, 1000, 1000}},
  };
  for (const Case& c : cases) run(c);

  cred::Ids execUid{501, 502, 503};
  cred::exec_setid(execUid, 0, true);
  if (execUid.real != 501 || execUid.eff != 0 || execUid.saved != 0) {
    printf("FAIL exec setuid image: got %u/%u/%u, want 501/0/0\n", execUid.real, execUid.eff,
           execUid.saved);
    ++failures;
  } else {
    printf("ok exec setuid image moves effective and saved ids\n");
  }
  cred::Ids ordinaryUid{501, 502, 503};
  cred::exec_setid(ordinaryUid, 0, false);
  if (ordinaryUid.real != 501 || ordinaryUid.eff != 502 || ordinaryUid.saved != 502) {
    printf("FAIL ordinary exec saved uid: got %u/%u/%u, want 501/502/502\n", ordinaryUid.real,
           ordinaryUid.eff, ordinaryUid.saved);
    ++failures;
  } else {
    printf("ok ordinary exec refreshes saved uid from effective uid\n");
  }
  cred::Ids execGid{20, 21, 22};
  cred::exec_setid(execGid, 80, true);
  if (execGid.real != 20 || execGid.eff != 80 || execGid.saved != 80) {
    printf("FAIL exec setgid image: got %u/%u/%u, want 20/80/80\n", execGid.real, execGid.eff,
           execGid.saved);
    ++failures;
  } else {
    printf("ok exec setgid image moves effective and saved gids\n");
  }
  cred::Ids ordinaryGid{20, 21, 22};
  cred::exec_setid(ordinaryGid, 80, false);
  if (ordinaryGid.real != 20 || ordinaryGid.eff != 21 || ordinaryGid.saved != 21) {
    printf("FAIL ordinary exec saved gid: got %u/%u/%u, want 20/21/21\n", ordinaryGid.real,
           ordinaryGid.eff, ordinaryGid.saved);
    ++failures;
  } else {
    printf("ok ordinary exec refreshes saved gid from effective gid\n");
  }

  if (failures) {
    printf("credtest: %d failed\n", failures);
    return 1;
  }
  printf("credtest: all ok\n");
  return 0;
}
