// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of darwin::app_bundle_denies (kernel/darwin.cpp): mobile may not remove what is in
// an installed app's directory that is not its own (#1978).
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"

namespace d = idroid::darwin;

static int failures;

static void expect(const char* what, int got, int want) {
  if (got == want) {
    printf("ok   %s\n", what);
    return;
  }
  printf("FAIL %s: %d, want %d\n", what, got, want);
  ++failures;
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string root = std::string(tmp) + "/bundletest.XXXXXX";
  if (!mkdtemp(root.data())) {
    perror("mkdtemp");
    return 2;
  }
  idroid::path::set_root(root.c_str());
  root = idroid::path::root();  // resolved, as the paths the kernel asks about are
  const std::string app = root + "/private/var/containers/Bundle/Application/ID/A.app";
  const std::string data = root + "/private/var/mobile/Documents";
  // The same names further down, as in a staging tree: no installed app's.
  const std::string copy = root + "/private/var/tmp/restore/private/var/containers/Bundle/Application/ID/A.app";
  std::error_code error;
  for (const std::string& dir : {app + "/dir", data, copy}) {
    std::filesystem::create_directories(dir, error);
    if (error) return 2;
  }
  close(open((copy + "/resource").c_str(), O_CREAT | O_WRONLY, 0644));
  chmod(copy.c_str(), 0755);
  const std::string file = app + "/resource", missing = app + "/none";
  close(open(file.c_str(), O_CREAT | O_WRONLY, 0644));
  chmod(app.c_str(), 0755);

  expect("mobile removes from a root-owned bundle", d::app_bundle_denies(file.c_str(), 501, 501, true), d::EACCES_);
  expect("or a directory in it", d::app_bundle_denies((app + "/dir").c_str(), 501, 501, true), d::EACCES_);
  expect("or renames onto a new name in it", d::app_bundle_denies(missing.c_str(), 501, 501, false), d::EACCES_);
  expect("a missing entry is left to the call", d::app_bundle_denies(missing.c_str(), 501, 501, true), 0);
  expect("root may", d::app_bundle_denies(file.c_str(), 0, 0, true), 0);
  expect("installd may", d::app_bundle_denies(file.c_str(), 33, 33, true), 0);
  expect("mobile's own data is not asked", d::app_bundle_denies((data + "/x").c_str(), 501, 501, false), 0);

  expect("a tree of the same names elsewhere is not asked",
         d::app_bundle_denies((copy + "/resource").c_str(), 501, 501, true), 0);
  expect("a rename of a file there is refused",
         d::app_bundle_denies_rename(file.c_str(), missing.c_str(), 501, 501), d::EACCES_);
  expect("a rename of a missing one is left to the call",
         d::app_bundle_denies_rename(missing.c_str(), (app + "/other").c_str(), 501, 501), 0);
  expect("a rename into the bundle is refused",
         d::app_bundle_denies_rename((data + "/.").c_str(), missing.c_str(), 501, 501), d::EACCES_);

  // A directory recorded as mobile's is mobile's to change. A file system without extended
  // attributes records no owner.
  d::set_owner(app.c_str(), -1, 501, 501);
  struct stat st;
  stat(app.c_str(), &st);
  d::apply_guest_mode(st, app.c_str(), -1);
  if (st.st_uid == 501) expect("mobile's own directory", d::app_bundle_denies(file.c_str(), 501, 501, true), 0);

  std::filesystem::remove_all(root, error);
  if (error) return 2;
  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
