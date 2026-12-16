// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the POSIX semaphore counter (kernel/sem.cpp): a post adds exactly one
// token, a wait takes one and sleeps at zero, and the value is shared across fork, as a
// named semaphore's is. XNU's sem_post signals the semaphore once, so a post that added
// two would let a second wait through with no post.
//   scripts/test-host.sh
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include "../../kernel/darwin.h"
#include "../../kernel/sem.h"
#include "../../kernel/shm.h"

namespace idroid {
namespace commpage {
uint64_t host_frequency() { return 1000000000; }
}  // namespace commpage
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

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  shm::init();
  std::atomic<uint32_t>* v = shm::make<std::atomic<uint32_t>>();

  // One post is one token.
  sem::post(v);
  check(v->load() == 1, "a post adds one");
  check(sem::trywait(v) == 0, "a trywait takes it");
  check(v->load() == 0, "it is gone");
  check(sem::trywait(v) == darwin::EAGAIN_, "an empty semaphore is EAGAIN");

  // A waiter in another process sleeps until the post, and takes exactly one token.
  v->store(0);
  int ready[2];
  if (pipe(ready) != 0) {
    perror("pipe");
    return 2;
  }
  pid_t child = fork();
  if (child == 0) {
    close(ready[0]);
    char go = 'w';
    if (write(ready[1], &go, 1) != 1) _exit(2);
    sem::wait(v);
    _exit(v->load() == 0 ? 0 : 1);  // the wait took the only token
  }
  close(ready[1]);
  char go;
  if (read(ready[0], &go, 1) == 1) sem::post(v);
  int st = -1;
  waitpid(child, &st, 0);
  check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a post wakes a waiter in another process");
  check(sem::trywait(v) == darwin::EAGAIN_, "the waiter took exactly one token");

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
