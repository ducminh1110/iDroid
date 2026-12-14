// SPDX-License-Identifier: GPL-3.0-or-later
#include <aio.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_sig_hits;
static void on_sig(int sig) {
  (void)sig;
  ++g_sig_hits;
}

static void init_cb(struct aiocb* cb, int fd, off_t off, void* buf, size_t n) {
  memset(cb, 0xa5, sizeof *cb);
  cb->aio_fildes = fd;
  cb->aio_offset = off;
  cb->aio_buf = buf;
  cb->aio_nbytes = n;
  cb->aio_reqprio = 0;
  memset(&cb->aio_sigevent, 0, sizeof cb->aio_sigevent);
  cb->aio_lio_opcode = 0;
}

int main(void) {
  char path[] = "/tmp/idroid-aio-XXXXXX";
  int fd = mkstemp(path);
  assert(fd >= 0);

  // aio_write + aio_suspend + aio_error + aio_return + double return EINVAL.
  char payload[] = "mediacache-16b!!";
  struct aiocb wcb;
  init_cb(&wcb, fd, 4096, payload, 16);
  assert(aio_write(&wcb) == 0);
  assert(lseek(fd, 0, SEEK_CUR) == 0);

  const struct aiocb* list[1] = {&wcb};
  struct timespec zero = {0, 0};
  assert(aio_suspend(list, 1, &zero) == 0);
  assert(aio_error(&wcb) == 0);
  assert(aio_cancel(fd, &wcb) == AIO_ALLDONE);
  assert(aio_return(&wcb) == 16);
  errno = 0;
  assert(aio_return(&wcb) == -1 && errno == EINVAL);

  // aio_read verifies offset write and EOF.
  char out[32] = {0};
  struct aiocb rcb;
  init_cb(&rcb, fd, 4096, out, 16);
  assert(aio_read(&rcb) == 0);
  const struct aiocb* rlist[1] = {&rcb};
  assert(aio_suspend(rlist, 1, NULL) == 0);
  assert(aio_error(&rcb) == 0);
  assert(aio_return(&rcb) == 16);
  assert(memcmp(out, payload, 16) == 0);

  // aio_fsync with O_SYNC and O_DSYNC.
  struct aiocb fcb;
  init_cb(&fcb, fd, 0, NULL, 0);
  const struct aiocb* flist[1] = {&fcb};
  assert(aio_fsync(O_SYNC, &fcb) == 0);
  assert(aio_suspend(flist, 1, NULL) == 0);
  assert(aio_error(&fcb) == 0);
  assert(aio_return(&fcb) == 0);
  assert(aio_fsync(O_DSYNC, &fcb) == 0);
  assert(aio_suspend(flist, 1, NULL) == 0);
  assert(aio_return(&fcb) == 0);

  // SIGEV_SIGNAL completion notification.
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_sig;
  assert(sigaction(SIGUSR1, &sa, NULL) == 0);
  g_sig_hits = 0;
  init_cb(&wcb, fd, 0, payload, 4);
  wcb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
  wcb.aio_sigevent.sigev_signo = SIGUSR1;
  assert(aio_write(&wcb) == 0);
  while (aio_error(&wcb) == EINPROGRESS) {
    aio_suspend(list, 1, NULL);
  }
  assert(aio_return(&wcb) == 4);
  assert(g_sig_hits == 1);

  // lio_listio LIO_WAIT + LIO_NOP + NULL.
  char lout[4] = {0};
  struct aiocb l1, l2;
  init_cb(&l1, fd, 0, lout, 4);
  l1.aio_lio_opcode = LIO_READ;
  init_cb(&l2, fd, 0, lout, 4);
  l2.aio_lio_opcode = LIO_NOP;
  struct aiocb* llist[3] = {&l1, NULL, &l2};
  assert(lio_listio(LIO_WAIT, llist, 3, NULL) == 0);
  assert(aio_return(&l1) == 4);
  assert(memcmp(lout, "medi", 4) == 0);

  // Pipe returns ESPIPE.
  int pfd[2];
  assert(pipe(pfd) == 0);
  struct aiocb pcb;
  init_cb(&pcb, pfd[0], 0, out, 4);
  errno = 0;
  assert(aio_read(&pcb) == -1 && errno == ESPIPE);
  close(pfd[0]);
  close(pfd[1]);

  // Forked child does not inherit parent's unreturned AIO requests.
  init_cb(&wcb, fd, 16, payload, 4);
  assert(aio_write(&wcb) == 0);
  assert(aio_suspend(list, 1, NULL) == 0);
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    errno = 0;
    _exit((aio_error(&wcb) == -1 && errno == EINVAL) ? 0 : 1);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(aio_return(&wcb) == 4);

  close(fd);
  unlink(path);
  puts("done");
  return 0;
}
