// SPDX-License-Identifier: GPL-3.0-or-later

// Network.framework registers EVFILT_SOCK before connect and queries SO_NREAD
// before receiving. A response and FIN can both be pending on the first read.
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>

#include "abi.h"

// XNU bsd/sys/{event_private.h,socket.h} and bsd/netinet/tcp_private.h.
enum { sock_filter = -13, connected = 0x800, disconnected = 0x1000, read_closed = 2,
       linger_ticks = 0x80, linger_seconds = 0x1080, tcp_info = 0x200 };

static void number(const char* key, int fd, int level, int option, socklen_t len) {
  int value = 0x55555555;
  int r = getsockopt(fd, level, option, &value, &len);
  if (r) REC(key, "errno=%d", errno);
  else REC(key, "len=%u value=%d", len, value);
}

static void linger_time(const char* key, int fd, int set, int time, int get) {
  struct linger value = {1, time};
  int r = setsockopt(fd, SOL_SOCKET, set, &value, sizeof value);
  if (r) { REC(key, "set errno=%d", errno); return; }
  socklen_t len = sizeof value;
  value = (struct linger){-1, -1};
  r = getsockopt(fd, SOL_SOCKET, get, &value, &len);
  REC(key, "r=%d len=%u on=%d time=%d", r, len, value.l_onoff, value.l_linger);
}

static void info(const char* key, int fd, int option, socklen_t len) {
  // Compare the state and byte counters, not timing, MSS or window sizes. Limit
  // the private query to its stable prefix (XNU appends fields between releases).
  unsigned char b[128] = {0};
  if (getsockopt(fd, IPPROTO_TCP, option, b, &len)) { REC(key, "errno=%d", errno); return; }
  size_t offset = option == tcp_info ? 108 : 88;
  if (len < offset + sizeof(uint64_t)) { REC(key, "len=%u state=%u", len, b[0]); return; }
  uint64_t rx;
  memcpy(&rx, b + offset, sizeof rx);
  REC(key, "len=%u state=%u rx=%llu", len, b[0], (unsigned long long)rx);
}

static void event(const char* key, int kq, struct kevent64_s* change) {
  struct kevent64_s ev = {0};
  struct timespec limit = {2, 0};
  int n = kevent64(kq, change, change != NULL, &ev, 1, 0, &limit);
  REC(key, "n=%d filter=%d notes=%x data=%lld eof=%d", n, ev.filter, ev.fflags, (long long)ev.data,
      !!(ev.flags & EV_EOF));
}

int main(void) {
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct sockaddr* sa = (struct sockaddr*)&addr;
  socklen_t len = sizeof addr;
  int udp = socket(AF_INET, SOCK_DGRAM, 0);
  if (bind(udp, sa, len) || getsockname(udp, sa, &len)) return 1;
  number("UDP empty", udp, SOL_SOCKET, SO_NREAD, 4);
  number("UDP zero length", udp, SOL_SOCKET, SO_NREAD, 0);
  info("TCP info on UDP", udp, tcp_info, 116);
  if (sendto(udp, "abc", 3, 0, sa, len) != 3 || sendto(udp, "defgh", 5, 0, sa, len) != 5) return 1;
  char buf[8];
  if (recv(udp, buf, 1, MSG_PEEK) != 1) return 1;
  number("UDP short buffer", udp, SOL_SOCKET, SO_NREAD, 1);
  number("UDP first packet", udp, SOL_SOCKET, SO_NREAD, 4);
  if (recv(udp, buf, 1, 0) != 1) return 1;
  number("UDP second packet", udp, SOL_SOCKET, SO_NREAD, 4);
  close(udp);

  int server = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0), kq = kqueue();
  addr.sin_port = 0;
  if (bind(server, sa, len) || getsockname(server, sa, &len) || listen(server, 1)) return 1;
  info("listener", server, tcp_info, 116);
  number("listener readable bytes", server, SOL_SOCKET, SO_NREAD, 4);
  number("unsent bytes", client, SOL_SOCKET, SO_NWRITE, 4);
  linger_time("linger seconds to ticks", client, linger_seconds, 2, linger_ticks);
  linger_time("linger ticks to seconds", client, linger_ticks, 100, linger_seconds);
  linger_time("linger negative", client, linger_ticks, -1, linger_seconds);
  linger_time("linger reset", client, linger_ticks, 0, linger_ticks);
  struct linger off = {0, 0};
  if (setsockopt(client, SOL_SOCKET, linger_ticks, &off, sizeof off)) return 1;
  int low = 16384;
  int r = setsockopt(client, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &low, sizeof low);
  REC("set unsent threshold", "r=%d", r);
  number("unsent threshold", client, IPPROTO_TCP, TCP_NOTSENT_LOWAT, 4);
  low = -1;
  r = setsockopt(client, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &low, sizeof low);
  REC("negative threshold", "r=%d errno=%d", r, r ? errno : 0);

  struct kevent64_s watch = {.ident = client, .filter = sock_filter, .flags = EV_ADD | EV_CLEAR | EV_DISPATCH,
                             .fflags = connected | disconnected | read_closed};
  // The connection belongs to the socket, whichever descriptor initiated it.
  int alias = dup(client);
  if (alias < 0 || kevent64(kq, &watch, 1, NULL, 0, 0, NULL) || connect(alias, sa, len)) return 1;
  close(alias);
  int peer = accept(server, NULL, NULL);
  if (peer < 0) return 1;
  event("connected", kq, NULL);
  struct kevent64_s added = watch;
  alias = dup(client);
  added.ident = alias;
  event("dup connected", kq, &added);
  close(alias);
  added.ident = peer;
  added.flags = EV_ADD | EV_ONESHOT;
  event("accepted connected", kq, &added);
  if (write(peer, "abcdef", 6) != 6 || recv(client, buf, 6, MSG_PEEK | MSG_WAITALL) != 6) return 1;
  info("public", client, TCP_CONNECTION_INFO, 112);
  info("private", client, tcp_info, 116);
  info("state byte", client, tcp_info, 1);
  watch.flags |= EV_ENABLE;
  watch.fflags &= ~connected;
  // A second queue watches the same connection for full disconnection only.
  int other = kqueue();
  struct kevent64_s only = watch;
  only.fflags = disconnected;
  if (kevent64(other, &only, 1, NULL, 0, 0, NULL) || shutdown(peer, SHUT_WR)) return 1;
  event("peer FIN", kq, &watch);
  struct kevent64_s ev = {0};
  struct timespec now = {0};
  r = kevent64(other, NULL, 0, &ev, 1, 0, &now);
  REC("disconnect only after FIN", "n=%d notes=%x", r, ev.fflags);
  r = kevent64(kq, &watch, 1, &ev, 1, 0, &now);
  REC("same watch after FIN", "n=%d notes=%x", r, ev.fflags);
  watch.fflags = disconnected;
  if (kevent64(kq, &watch, 1, NULL, 0, 0, NULL)) return 1;
  watch.fflags |= read_closed;
  event("resubscribe after FIN", kq, &watch);
  watch.fflags |= connected;
  event("both after FIN", kq, &watch);
  number("after FIN", client, SOL_SOCKET, SO_NREAD, 4);
  if (read(client, buf, 2) != 2) return 1;
  number("partial read", client, SOL_SOCKET, SO_NREAD, 4);
  if (read(client, buf, sizeof buf) != 4) return 1;
  number("drained", client, SOL_SOCKET, SO_NREAD, 4);
  info("close wait", client, TCP_CONNECTION_INFO, 1);
  r = write(client, "x", 1);
  REC("write after FIN", "r=%d", r);
  if (shutdown(client, SHUT_WR)) return 1;
  event("disconnect when both closed", other, NULL);
  close(other);
  close(kq);
  close(client);
  close(peer);
  close(server);
  ABI_END();
  return 0;
}
