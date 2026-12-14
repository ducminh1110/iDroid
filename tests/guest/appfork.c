// SPDX-License-Identifier: GPL-3.0-or-later

// An app makes no processes: the Sandbox policy refuses its fork() and its posix_spawn() with
// EPERM, where a program outside an app's place makes both. The test puts a copy of itself where
// iOS has installed apps and runs that.
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

#define APPS "/private/var/containers/Bundle/Application/"
#define PLACE APPS "1D201D00-0000-4000-8000-00000000F02C"

static int failed;
static void check(int ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  failed += !ok;
}

static int status_of(pid_t pid) {
  int status = -1;
  return waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Runs `path` with one argument: posix_spawn's error, or the child's exit status.
static int run(const char* path, const char* argument, int* status) {
  char* argv[] = {(char*)path, (char*)argument, NULL};
  pid_t pid = 0;
  int error = posix_spawn(&pid, path, NULL, NULL, argv, environ);
  if (!error) *status = status_of(pid);
  return error;
}

static int copy(const char* from, const char* to) {
  static char block[1 << 16];
  int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  ssize_t n = in < 0 || out < 0 ? -1 : 1;
  while (n > 0 && (n = read(in, block, sizeof block)) > 0)
    if (write(out, block, (size_t)n) != n) n = -1;
  close(in);
  close(out);
  return (int)n;
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc > 1 && !strcmp(argv[1], "child")) return 7;
  const int app = argc > 1 && !strcmp(argv[1], "app");

  errno = 0;
  pid_t pid = fork();
  if (pid == 0) _exit(7);
  int error = errno, status = -1;
  if (app) {
    check(pid == -1 && error == EPERM, "an app's fork() fails with EPERM");
    check(run(argv[0], "child", &status) == EPERM, "an app's posix_spawn() fails with EPERM");
    check(run("/usr/local/bin/none", "child", &status) == EPERM, "also for a program that is not there");
    return failed;
  }
  check(pid > 0 && status_of(pid) == 7, "fork() makes a child elsewhere");
  check(run(argv[0], "child", &status) == 0 && status == 7, "posix_spawn() makes one");
  check(run("/usr/local/bin/none", "child", &status) == ENOENT, "and misses a program that is not there");

  mkdir(PLACE, 0755);
  mkdir(PLACE "/AppFork.app", 0755);
  check(copy(argv[0], PLACE "/AppFork.app/AppFork") == 0, "a copy in an app's place");
  status = -1;
  check(run(PLACE "/AppFork.app/AppFork", "app", &status) == 0 && status == 0, "the copy ran as an app");
  unlink(PLACE "/AppFork.app/AppFork");
  rmdir(PLACE "/AppFork.app");
  rmdir(PLACE);
  if (!failed) printf("done\n");
  return failed;
}
