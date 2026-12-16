// SPDX-License-Identifier: GPL-3.0-or-later

// FigRemoteQueue sets F_SETNOSIGPIPE on a nonblocking pipe before passing video frames.
#include "abi.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/uio.h>

static void broken(void) {
  signal(SIGPIPE, SIG_DFL);
  int p[2];
  if (pipe(p)) _exit(1);
  int other = dup(p[1]);
  REC("default", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  REC("set", "%d", fcntl(p[1], F_SETNOSIGPIPE, 1));
  REC("alias", "%d", fcntl(other, F_GETNOSIGPIPE));
  REC("other end", "%d", fcntl(p[0], F_GETNOSIGPIPE));
  fcntl(other, F_SETFL, O_NONBLOCK);
  REC("after F_SETFL", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  close(p[0]);
  char byte = 0;
  struct iovec v = {&byte, 1};
  ssize_t n = write(p[1], &byte, 1);
  REC("write", "%zd errno %d", n, n < 0 ? errno : 0);
  n = writev(other, &v, 1);
  REC("writev", "%zd errno %d", n, n < 0 ? errno : 0);
  REC("clear", "%d", fcntl(other, F_SETNOSIGPIPE, 0));
  REC("after clear", "%d", fcntl(p[1], F_GETNOSIGPIPE));
  write(p[1], &byte, 1);
}

// The reader leaves only after the large blocking write has made progress.
static void partial(void) {
  static char data[2 * 1024 * 1024];
  signal(SIGPIPE, SIG_DFL);
  for (int vector = 0; vector < 2; ++vector) {
    int p[2];
    if (pipe(p) || fcntl(p[1], F_SETNOSIGPIPE, 1)) _exit(1);
    pid_t reader = fork();
    if (reader < 0) _exit(2);
    if (!reader) {
      close(p[1]);
      _exit(read(p[0], data, 1) == 1 ? 0 : 1);
    }
    close(p[0]);
    struct iovec v = {data, sizeof data};
    ssize_t n = vector ? writev(p[1], &v, 1) : write(p[1], data, sizeof data);
    int err = errno;
    close(p[1]);
    int st;
    if (waitpid(reader, &st, 0) != reader || st) _exit(3);
    // XNU can report EPIPE even though the reader received data. Exercise
    // signal suppression independently of how much progress the host reports.
    if (!(n > 0 && n < (ssize_t)sizeof data) && !(n == -1 && err == EPIPE)) _exit(4);
    REC(vector ? "writev reader got data" : "write reader got data", "%d", WEXITSTATUS(st) == 0);
  }
}

// Both operations must survive in either order, even across processes.
static void aliases(void) {
  int p[2], start[2], done[2];
  if (pipe(p) || pipe(start) || pipe(done)) _exit(1);
  pid_t child = fork();
  if (child < 0) _exit(2);
  char c = 0;
  if (!child) {
    close(start[1]);
    close(done[0]);
    int alias = dup(p[1]);
    while (read(start[0], &c, 1) == 1) {
      int on = 1;
      if (c ? ioctl(alias, FIONBIO, &on) : fcntl(alias, F_SETFL, O_NONBLOCK)) _exit(3);
      if (write(done[1], &c, 1) != 1) _exit(4);
    }
    _exit(0);
  }
  close(start[0]);
  close(done[1]);
  for (int i = 0; i < 128; ++i) {
    c = i & 1;
    if (fcntl(p[1], F_SETFL, 0) || fcntl(p[1], F_SETNOSIGPIPE, 0)) _exit(5);
    if (write(start[1], &c, 1) != 1 || fcntl(p[1], F_SETNOSIGPIPE, 1) ||
        read(done[0], &c, 1) != 1) _exit(6);
    int flags = fcntl(p[1], F_GETFL);
    if (flags < 0 || !(flags & O_NONBLOCK) || fcntl(p[1], F_GETNOSIGPIPE) != 1) _exit(7);
  }
  close(start[1]);
  int st;
  if (waitpid(child, &st, 0) != child || st) _exit(8);
}

static volatile sig_atomic_t received;
static void on_pipe(int sig) { received = 1; }

// A full write to a live pipe must leave a separately sent SIGPIPE alone.
static void external(void) {
  signal(SIGPIPE, on_pipe);
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  if (sigprocmask(SIG_BLOCK, &set, &old)) _exit(1);
  int p[2];
  char block[4096] = {0};
  if (pipe(p) || fcntl(p[1], F_SETNOSIGPIPE, 1) || fcntl(p[1], F_SETFL, O_NONBLOCK)) _exit(2);
  while (write(p[1], block, sizeof block) > 0) {}
  if (errno != EAGAIN || fcntl(p[1], F_SETFL, 0)) _exit(3);
  pid_t writer = getpid();
  pid_t reader = fork();
  if (reader < 0) _exit(4);
  if (!reader) {
    close(p[1]);
    usleep(30000);
    if (kill(writer, SIGPIPE)) _exit(5);
    while (read(p[0], block, sizeof block) > 0) {}
    _exit(0);
  }
  close(p[0]);
  struct iovec v[] = {{block, 1}, {block, sizeof block - 1}};
  ssize_t n = writev(p[1], v, 2);
  close(p[1]);
  int st;
  if (waitpid(reader, &st, 0) != reader || st) _exit(6);
  if (sigprocmask(SIG_SETMASK, &old, NULL)) _exit(7);
  REC("live writev", "%zd", n);
  REC("external signal", "%d", (int)received);
}

int main(void) {
  abi_child("live pipe", external);
  abi_child("reader shutdown", partial);
  abi_child("concurrent flags", aliases);
  abi_child("write after clear", broken);
  ABI_END();
  return 0;
}
