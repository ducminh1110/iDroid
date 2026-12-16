// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of canonical executable path storage in the process table (proc::record_exec_image,
// proc::path_of, proc::image_of, proc::info_of_pid): symlinks such as /var -> private/var and
// relative paths must resolve to the same canonical guest path that dyld receives.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check_str(const char* what, const char* got, const char* want) {
  if (strcmp(got, want) != 0) {
    printf("FAIL %s: got '%s', want '%s'\n", what, got, want);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

static void check(const char* what, bool ok) {
  if (!ok) {
    printf("FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok   %s\n", what);
  }
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/procpathtest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }

  auto mk = [&](const char* rel) {
    std::string p = std::string(root) + rel;
    if (mkdir(p.c_str(), 0755) != 0) {
      perror(p.c_str());
      exit(2);
    }
  };
  mk("/private");
  mk("/private/var");
  mk("/private/var/containers");
  mk("/private/var/containers/Bundle");
  mk("/private/var/containers/Bundle/Application");
  mk("/private/var/containers/Bundle/Application/UUID-1");
  mk("/private/var/containers/Bundle/Application/UUID-1/Demo.app");
  mk("/usr");
  mk("/usr/bin");

  const std::string bin_host =
      std::string(root) + "/private/var/containers/Bundle/Application/UUID-1/Demo.app/Demo";
  int fd = open(bin_host.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0755);
  if (fd < 0 || write(fd, "bin", 3) != 3) {
    perror("create demo binary");
    return 2;
  }
  close(fd);

  const std::string var_link = std::string(root) + "/var";
  const std::string alias_link = std::string(root) + "/usr/bin/demo-alias";
  const std::string loop_a = std::string(root) + "/loop_a";
  const std::string loop_b = std::string(root) + "/loop_b";
  if (symlink("private/var", var_link.c_str()) != 0 ||
      symlink("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo", alias_link.c_str()) != 0 ||
      symlink("loop_b", loop_a.c_str()) != 0 || symlink("loop_a", loop_b.c_str()) != 0) {
    perror("symlink");
    return 2;
  }

  struct rlimit rl{};
  bool have_private_fd = false;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
    if (rl.rlim_cur <= 2048 && (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 2048)) {
      rl.rlim_cur = 4096;
      if (rl.rlim_max != RLIM_INFINITY && rl.rlim_cur > rl.rlim_max) rl.rlim_cur = rl.rlim_max;
      setrlimit(RLIMIT_NOFILE, &rl);
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
      have_private_fd = (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > 2048);
  }

  shm::init();
  path::set_root(root);
  proc::init_first(100);

  const char* want = "/private/var/containers/Bundle/Application/UUID-1/Demo.app/Demo";
  char canonical[path::kMax] = {};
  char got_path[path::kMax] = {};
  char img_path[path::kMax] = {};
  proc::ExecImage img{};
  proc::Info info{};

  // 1. /var symlink prefix resolves to /private/var (matching dyld executable_path and XNU vn_getpath).
  proc::record_exec_image("/var/containers/Bundle/Application/UUID-1/Demo.app/Demo", canonical, sizeof canonical);
  check_str("var symlink canonical_out", canonical, want);
  check("path_of after /var exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of returns /private/var", got_path, want);
  check("info_of_pid after /var exec", proc::info_of_pid(100, &info));
  check_str("comm after /var exec", info.comm, "Demo");
  check("image_of after /var exec", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("image_of path returns /private/var", img_path, want);
  check("image_of records executable inode", img.ino != 0);
  if (have_private_fd)
    check("image_of holds open executable fd", img.fd >= 0 && proc::is_image_fd(img.fd));

  // 2. Chained symlink whose basename differs from target resolves both path and comm to target.
  canonical[0] = 0;
  proc::record_exec_image("/usr/bin/demo-alias", canonical, sizeof canonical);
  check_str("chained symlink canonical_out", canonical, want);
  check("path_of after alias exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of resolves alias target", got_path, want);
  check("info_of_pid after alias exec", proc::info_of_pid(100, &info));
  check_str("comm matches resolved target basename", info.comm, "Demo");

  // 3. Relative path with .. and . resolves against cwd to canonical absolute path.
  check("chdir into /var bundle dir", path::chdir("/var/containers/Bundle/Application/UUID-1/Demo.app") == 0);
  canonical[0] = 0;
  proc::record_exec_image("../Demo.app/./Demo", canonical, sizeof canonical);
  check_str("relative path canonical_out", canonical, want);
  check("path_of after relative exec", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of resolves relative path", got_path, want);

  // 4. Missing leaf under a symlinked prefix still canonicalizes the prefix and leaves no open image fd.
  proc::record_exec_image("/var/missing/tool", canonical, sizeof canonical);
  check_str("missing leaf canonicalizes prefix", canonical, "/private/var/missing/tool");
  check("image_of missing leaf", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("path_of missing leaf", img_path, "/private/var/missing/tool");
  check("missing leaf leaves no image fd", img.fd == -1 && img.ino == 0);

  // 5. Symlink loop (path::resolve error) falls back cleanly to the caller path without crashing.
  proc::record_exec_image("/loop_a", canonical, sizeof canonical);
  check_str("ELOOP fallback canonical_out", canonical, "/loop_a");
  check("path_of ELOOP fallback", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of preserves caller path on ELOOP", got_path, "/loop_a");

  // 6. Canonical expansion crossing the 512-byte boundary (/var -> /private/var) must not truncate.
  std::string long_rel = "/private/var";
  std::string long_dirs[10];
  for (int i = 0; i < 10; ++i) {
    char seg[64];
    snprintf(seg, sizeof seg, "/seg%d_0123456789abcdef0123456789abcdef0123456789", i);
    long_rel += seg;
    long_dirs[i] = long_rel;
    mk(long_rel.c_str());
  }
  const std::string long_leaf = "/long_exec_target_01234";
  const std::string long_want = long_rel + long_leaf;
  const std::string long_var = "/var" + long_want.substr(12);  // strip "/private/var"
  const std::string long_host = std::string(root) + long_want;
  fd = open(long_host.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0755);
  if (fd < 0 || write(fd, "bin", 3) != 3) {
    perror("create long binary");
    return 2;
  }
  close(fd);
  check("long /var path fits under 512 while canonical exceeds 512",
        long_var.size() < 512 && long_want.size() > 512);
  proc::record_exec_image(long_var.c_str(), canonical, sizeof canonical);
  check_str("long path canonical_out untruncated", canonical, long_want.c_str());
  check("path_of long canonical path", proc::path_of(100, got_path, sizeof got_path));
  check_str("path_of long canonical path untruncated", got_path, long_want.c_str());
  check("image_of long canonical path", proc::image_of(100, img_path, sizeof img_path, &img));
  check_str("image_of long canonical path untruncated", img_path, long_want.c_str());
  check("image_of long canonical path records inode", img.ino != 0);

  // Direct cleanup without shelling out through system().
  unlink(long_host.c_str());
  for (int i = 9; i >= 0; --i) rmdir((std::string(root) + long_dirs[i]).c_str());
  unlink(loop_b.c_str());
  unlink(loop_a.c_str());
  unlink(alias_link.c_str());
  unlink(var_link.c_str());
  unlink(bin_host.c_str());
  const char* dirs[] = {
      "/usr/bin",
      "/usr",
      "/private/var/containers/Bundle/Application/UUID-1/Demo.app",
      "/private/var/containers/Bundle/Application/UUID-1",
      "/private/var/containers/Bundle/Application",
      "/private/var/containers/Bundle",
      "/private/var/containers",
      "/private/var",
      "/private",
      "",
  };
  for (const char* rel : dirs) rmdir((std::string(root) + rel).c_str());

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
