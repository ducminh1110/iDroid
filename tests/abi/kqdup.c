// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <fcntl.h>
#include <sys/event.h>
#include <sys/fileport.h>

#include "abi.h"

static void export_queue(const char* key, int fd) {
  fileport_t port = FILEPORT_NULL;
  errno = 0;
  int result = fileport_makeport(fd, &port);
  REC(key, "return %d errno %d port %d", result, errno, port != FILEPORT_NULL);
}

int main(void) {
  int q = kqueue();
  int alias = fcntl(q, F_DUPFD_CLOEXEC, 3);
  int copy = dup(alias);
  struct timespec now = {0};
  struct kevent ev;
  EV_SET(&ev, 7, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, NULL);
  REC("register via alias", "%d", kevent(alias, &ev, 1, NULL, 0, &now));
  export_queue("fileport from queue", q);
  export_queue("fileport from alias", alias);
  close(alias);
  int other = kqueue();
  dup2(other, q);
  close(other);
  REC("replacement queue", "%d", kevent(q, NULL, 0, &ev, 1, &now));
  REC("last alias", "%d", kevent(copy, NULL, 0, &ev, 1, &now));
  close(copy);
  close(q);
  ABI_END();
  return 0;
}
