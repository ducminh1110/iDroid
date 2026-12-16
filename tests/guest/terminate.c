// SPDX-License-Identifier: GPL-3.0-or-later

// proc_terminate(): launchd ends a job through proc_info(PROC_INFO_CALL_TERMINATE), which
// must send its chosen signal and return that signal. The child must end by that signal;
// self-termination and terminating init must fail. The standalone guest suite has no PID 1
// (its program is PID 100), so it expects ESRCH; where kill(1, 0) shows that PID 1 exists,
// it expects EPERM. XNU's signal permission also lets a non-root sender signal a
// real/effective-UID match but not a root-UID target.
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __proc_info(int callnum, int pid, uint32_t flavor, uint64_t arg, void* buffer, int buffersize);

static int reap(pid_t pid, int* st) {
  for (int i = 0; i < 100; ++i) {
    pid_t r = waitpid(pid, st, WNOHANG);
    if (r == pid) return 1;
    if (r < 0) return 0;
    usleep(50 * 1000);
  }
  return 0;
}

static int terminate_and_reap(pid_t pid, const char* label) {
  errno = 0;
  int sig = __proc_info(7, pid, 0, 0, NULL, 0);
  printf("%s terminate: %d (errno %d)\n", label, sig, errno);
  if (sig != SIGKILL && sig != SIGTERM) {
    kill(pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);
    return 0;
  }
  int st = 0;
  if (!reap(pid, &st)) {
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return 0;
  }
  printf("%s child: %s, signal %d\n", label, WIFSIGNALED(st) ? "signaled" : "exited",
         WIFSIGNALED(st) ? WTERMSIG(st) : 0);
  return WIFSIGNALED(st) && WTERMSIG(st) == sig;
}

int main(void) {
  int bad = 0;
  pid_t child = fork();
  if (child == 0) {
    for (;;) pause();
  }
  if (child < 0) {
    printf("fork failed\nFAILED\n");
    return 0;
  }
  usleep(200 * 1000);
  bad |= !terminate_and_reap(child, "proc_info");

  errno = 0;
  int self = __proc_info(7, getpid(), 0, 0, NULL, 0);
  printf("terminate self: %d (errno %d)\n", self, errno);
  bad |= !(self == -1 && errno == EPERM);

  errno = 0;
  int init_probe = kill(1, 0);
  int init_probe_errno = errno;
  errno = 0;
  int init = __proc_info(7, 1, 0, 0, NULL, 0);
  int init_errno = errno;
  printf("terminate init: %d (errno %d), kill(1, 0): %d (errno %d)\n", init, init_errno,
         init_probe, init_probe_errno);
  if (init_probe == 0 || init_probe_errno != ESRCH) {
    bad |= !(init == -1 && init_errno == EPERM);
  } else {
    bad |= !(init == -1 && init_errno == ESRCH);
  }

  if (geteuid() == 0) {
    int hold[2];
    if (pipe(hold) != 0) {
      bad = 1;
    } else {
      pid_t target = fork();
      if (target == 0) {
        close(hold[1]);
        char c;
        while (read(hold[0], &c, 1) < 0 && errno == EINTR) {
        }
        _exit(0);
      }
      if (target < 0) {
        bad = 1;
        close(hold[0]);
        close(hold[1]);
      } else {
        close(hold[0]);
        if (setgid(501) != 0 || setuid(501) != 0) {
          bad = 1;
          close(hold[1]);
          int st = 0;
          waitpid(target, &st, 0);
        } else {
          pid_t same = fork();
          if (same < 0) {
            bad = 1;
          } else if (same == 0) {
            close(hold[1]);
            for (;;) pause();
          } else {
            usleep(200 * 1000);
            bad |= !terminate_and_reap(same, "non-root same-user");
          }
          errno = 0;
          int other = __proc_info(7, target, 0, 0, NULL, 0);
          printf("non-root cross-user terminate: %d (errno %d)\n", other, errno);
          bad |= !(other == -1 && errno == EPERM);
          close(hold[1]);
          int st = 0;
          if (waitpid(target, &st, 0) != target || !WIFEXITED(st)) bad = 1;
        }
      }
    }
  }
  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
