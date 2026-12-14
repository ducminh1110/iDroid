// SPDX-License-Identifier: GPL-3.0-or-later

// Early boot jobs write to a local datagram socket before its reader runs.
// Fill the queue without changing the sender's blocking mode. The queue's
// capacity depends on the host; only record how writes behave once full.
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "abi.h"

int main(void) {
  int s[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, s)) return 1;
  char data[] = "ab";
  struct iovec v[] = {{data, 1}, {data + 1, 1}};
  alarm(5);  // A blocking write to the full queue must not hang the runner.
  while (send(s[0], data, 2, MSG_DONTWAIT) == 2) {}
  REC("send when full", "errno=%d", errno);
  ssize_t n = write(s[0], data, 2);
  REC("write when full", "n=%zd errno=%d", n, n < 0 ? errno : 0);
  n = writev(s[0], v, 2);
  REC("writev when full", "n=%zd errno=%d", n, n < 0 ? errno : 0);
  REC("sender nonblocking", "%d", !!(fcntl(s[0], F_GETFL) & O_NONBLOCK));

  char buf[2];
  while (recv(s[1], buf, sizeof buf, MSG_DONTWAIT) > 0) {}
  n = writev(s[0], v, 2);
  REC("writev after drain", "n=%zd", n);
  n = recv(s[1], buf, sizeof buf, MSG_DONTWAIT);
  REC("received datagram", "n=%zd data=%.*s", n, n > 0 ? (int)n : 0, buf);
  alarm(0);
  close(s[0]);
  close(s[1]);
  ABI_END();
  return 0;
}
