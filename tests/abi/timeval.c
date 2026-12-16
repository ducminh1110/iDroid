// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin's sys/time.h leaves four padding bytes after tv_usec on arm64.
#include "abi.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>

int main(void) {
  char path[] = "/tmp/abi-timeval-XXXXXX";
  int fd = mkstemp(path);
  if (fd < 0) return 1;
  struct timeval times[2];
  memset(times, 0xa5, sizeof times);
  times[0].tv_sec = 1700000000;
  times[0].tv_usec = 123456;
  times[1].tv_sec = 1700000001;
  times[1].tv_usec = 654321;
  struct stat st;
  REC("utimes", "%d", utimes(path, times));
  REC("utimes mtime", "%d", !fstat(fd, &st) && st.st_mtimespec.tv_nsec == 654321000);
  times[1].tv_usec = 123456;
  REC("futimes", "%d", futimes(fd, times));
  REC("futimes mtime", "%d", !fstat(fd, &st) && st.st_mtimespec.tv_nsec == 123456000);
  close(fd);
  unlink(path);
  ABI_END();
  return 0;
}
