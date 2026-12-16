// SPDX-License-Identifier: GPL-3.0-or-later

#include "fileport.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "ipc.h"
#include "kevent.h"
#include "log.h"
#include "pidfd.h"
#include "shm.h"
#include "signals.h"
#include "trap.h"

namespace idroid::fileport {
namespace {

// A port carries a generation as well as a slot. Never recycle a live port
// just because another process has made a few thousand fileports since.
constexpr unsigned kSlots = 4096;
struct Entry {
  uint64_t key;
  pid_t owner;  // zero for a queue inherited by all tasks
  int fd;
  int task;
  bool queued;
};
struct Table {
  shm::Lock lock;
  uint64_t next;
  Entry entries[kSlots];
};
Table* table;

// A few queues inherited by every task let a receiver take a file even
// after the sender exits, without a socketpair or a pidfd lookup per call.
// Overflow uses a private queue, passed like any other socket.
struct Queue { int send, receive; };
Queue shared[8];
unsigned nshared;

bool private_pair(int& first, int& second, int minimum = kPrivate) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return false;
  first = fcntl(pair[0], F_DUPFD_CLOEXEC, minimum);
  if (first < 0 && minimum > kPrivate) first = fcntl(pair[0], F_DUPFD_CLOEXEC, kPrivate);
  second = fcntl(pair[1], F_DUPFD_CLOEXEC, kPrivate);
  close(pair[0]);
  close(pair[1]);
  if (first >= 0 && second >= 0) return true;
  if (first >= 0) close(first);
  if (second >= 0) close(second);
  first = second = -1;
  return false;
}

// Without pidfd_getfd, reopening /proc/pid/fd/N would lose the file offset,
// change access mode and fail for sockets. Instead the first process holds
// the descriptor sent with SCM_RIGHTS. Every child inherits only the request
// endpoint. A private reply socket keeps concurrent callers' replies separate.
int client = -1, server = -1;
std::mutex server_lock;
struct Held {
  uint64_t key;
  int fd;
};
Held held[kSlots];
constexpr timeval timeout{5, 0};

// Only the creating process can close its high descriptors. The task's IPC
// watcher collects them if another task drops the final right.
std::mutex local_lock;
std::unordered_map<uint64_t, int> owned;
void release(int fd) {
  kevent::fd_gone(fd);
  trap::net_fd_closed(fd);
  close(fd);
}

enum class Op : uint32_t { Store, Copy, Drop };
struct Packet {
  uint64_t key;
  Op op;
  int error;
};

// A request carries a reply endpoint and, for Store, the reference to hold.
// The reply to Copy carries one descriptor. Drop needs no reply.
bool send_packet(int socket, Packet packet, int first = -1, int second = -1, int flags = 0) {
  iovec iov{&packet, sizeof packet};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  int fds[] = {first, second};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof fds)]{};
  if (first >= 0) {
    size_t len = second >= 0 ? sizeof fds : sizeof(int);
    msg.msg_control = control;
    msg.msg_controllen = CMSG_SPACE(len);
    auto* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(len);
    memcpy(CMSG_DATA(c), fds, len);
  }
  ssize_t n;
  do n = sendmsg(socket, &msg, flags | MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
  return n == sizeof packet;
}

struct Received {
  Packet packet{};
  int fds[2] = {-1, -1};
  ~Received() {
    for (int fd : fds) if (fd >= 0) close(fd);
  }
  bool read(int socket, int flags) {
    iovec iov{&packet, sizeof packet};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof fds)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n;
    do n = recvmsg(socket, &msg, flags); while (n < 0 && errno == EINTR);
    if (n < 0) return false;
    auto* c = CMSG_FIRSTHDR(&msg);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
      memcpy(fds, CMSG_DATA(c), c->cmsg_len - CMSG_LEN(0));
    if (n == sizeof packet && !(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) return true;
    errno = n ? EMSGSIZE : EPIPE;
    return false;
  }
};

// Closing *any* duplicate of a regular file would release the guest's POSIX
// record locks on it. Keep its reference in the Unix socket queue, including
// while in the relay. Only a guest makefd installs the file into a process.
int queue_file(int fd) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return -1;
  int result = send_packet(pair[0], {}, fd) ? fcntl(pair[1], F_DUPFD_CLOEXEC, kPrivate) : -1;
  int error = errno;
  close(pair[0]);
  close(pair[1]);
  errno = error;
  return result;
}

int peek_file(int socket) {
  Received r;
  if (!r.read(socket, MSG_PEEK | MSG_DONTWAIT)) return -1;
  int fd = r.fds[0];
  r.fds[0] = -1;
  if (fd < 0) errno = EBADF;
  return fd;
}

void* serve(void*) {
  pollfd p{server, POLLIN, 0};
  for (;;) {
    if (poll(&p, 1, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    // Don't let fork inherit a received descriptor, including temporary ones.
    std::lock_guard<std::mutex> lock(server_lock);
    Received req;
    if (!req.read(server, MSG_CMSG_CLOEXEC | MSG_DONTWAIT)) {
      if (errno == EAGAIN || errno == EMSGSIZE) continue;
      break;
    }
    auto [key, op, error] = req.packet;
    Held& h = held[key % kSlots];
    int reply = req.fds[0], result = -1;
    if (op == Op::Drop) {
      if (h.key == key && key) {
        close(h.fd);
        h = {};
      }
      continue;
    }
    if (reply < 0) continue;
    if (op == Op::Store) {
      int fd = fcntl(req.fds[1], F_DUPFD_CLOEXEC, kPrivate);
      if (fd < 0) error = errno;
      else {
        if (h.key) close(h.fd);
        h = {key, fd};
      }
    } else if (op == Op::Copy && h.key == key && key) {
      result = h.fd;
    } else {
      error = EBADF;
    }
    send_packet(reply, {key, op, error}, result, -1, MSG_DONTWAIT);
  }
  return nullptr;
}

// A request runs under local_lock so fork cannot inherit its reply socket.
int request(uint64_t key, Op op, int fd = -1) {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0) return -1;
  bool sent = setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0 &&
              send_packet(client, {key, op, 0}, pair[1], fd);
  int error = errno;
  close(pair[1]);
  Received reply;
  if (sent) {
    if (!reply.read(pair[0], 0)) error = errno;
    else if (reply.packet.key != key || reply.packet.op != op) error = EIO;
    else error = reply.packet.error;
  }
  close(pair[0]);
  if (error || (op == Op::Copy && reply.fds[0] < 0)) {
    errno = error ? error : EIO;
    return -1;
  }
  if (op == Op::Store) return 0;
  int result = reply.fds[0];
  reply.fds[0] = -1;
  return result;
}

bool can_duplicate() {
  if (!pidfd::allowed(31) || prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 1) return false;
  // On Linux a self-dup can succeed even when Yama denies a child access
  // to its parent. In that case use the same explicit transfer as Android 11.
  int policy = open("/proc/sys/kernel/yama/ptrace_scope", O_RDONLY | O_CLOEXEC);
  if (policy >= 0) {
    char scope;
    bool restricted = read(policy, &scope, 1) == 1 && scope != '0';
    close(policy);
    if (restricted) return false;
  }
  int probe = pidfd::duplicate(getpid(), kLogFd);
  if (probe < 0) return false;
  close(probe);
  return true;
}

}  // namespace

// Android init normally supplies this limit. Linux shells and containers
// often start with only 1024, too few for even the first private queue.
bool raise_open_files(rlimit& was, rlimit& now) {
  if (getrlimit(RLIMIT_NOFILE, &was)) return false;
  now = was;
  if (was.rlim_cur >= kOpenFiles) return true;
  rlimit want{kOpenFiles, was.rlim_max > kOpenFiles ? was.rlim_max : kOpenFiles};
  if (setrlimit(RLIMIT_NOFILE, &want) && was.rlim_max < kOpenFiles) {
    // Raising the hard limit may be denied even to uid 0 in a container.
    want = {was.rlim_max, was.rlim_max};
    setrlimit(RLIMIT_NOFILE, &want);
  }
  return getrlimit(RLIMIT_NOFILE, &now) == 0;
}

// All tasks must retain the same queue endpoints across forks. Only
// reserve descriptors actually allocated, not the entire high range.
bool is_endpoint(int fd) {
  if (fd < kPrivate) return false;
  if (fd == client || fd == server) return true;
  for (unsigned i = 0; i < nshared; ++i)
    if (fd == shared[i].send || fd == shared[i].receive) return true;
  return false;
}

bool is_internal_fd(int fd) {
  if (fd < kPrivate) return false;
  if (is_endpoint(fd)) return true;
  {
    std::lock_guard<std::mutex> lock(local_lock);
    for (const auto& [k, f] : owned)
      if (f == fd) return true;
  }
  {
    std::lock_guard<std::mutex> lock(server_lock);
    for (const auto& h : held)
      if (h.key && h.fd == fd) return true;
  }
  return false;
}

void init(bool try_pidfd) {
  table = shm::make<Table>();
  for (auto& q : shared) {
    // Place one inherited endpoint at the next fd table boundary before
    // starting the watcher. Growing a shared Linux fd table at fd 2048
    // can otherwise stall the first burst of fileports for an RCU grace
    // period. Keep the lower range available on hosts with a tight limit.
    if (!private_pair(q.send, q.receive, nshared ? kPrivate : 2048)) break;
    ++nshared;
  }
  if (try_pidfd && can_duplicate()) return;
  if (private_pair(client, server)) {
    pthread_t t;
    if (!setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) &&
        !create_host_thread(&t, nullptr, serve, nullptr)) {
      pthread_detach(t);
      return;
    }
    close(client);
    close(server);
    server = client = -1;
  }
  // Same-process duplication still works. Let the host return the real
  // pidfd error to a cross-process caller instead of stopping the boot.
  logf("fileport: relay unavailable");
}

void before_fork() {
  local_lock.lock();
  if (server >= 0) server_lock.lock();
}

void after_fork(bool child) {
  if (server >= 0) {
    if (child) {
      close(server);
      server = -1;
      for (const auto& h : held) if (h.key) close(h.fd);
    }
    server_lock.unlock();
  }
  if (child) {
    for (auto [key, fd] : owned) close(fd);
    owned.clear();
  }
  local_lock.unlock();
}

void collect() {
  std::lock_guard<std::mutex> lock(local_lock);
  std::erase_if(owned, [](const auto& item) {
    auto [key, fd] = item;
    {
      shm::Hold hold(table->lock);
      if (table->entries[key % kSlots].key == key) return false;
    }
    release(fd);
    return true;
  });
}

uint64_t keep(int fd) {
  struct stat st;
  if (fstat(fd, &st) < 0) return 0;
  bool queued = S_ISREG(st.st_mode);
  if (queued) {
    shm::Hold hold(table->lock);
    for (unsigned i = 0; i < nshared; ++i) {
      auto& e = table->entries[i];
      if (e.key) continue;
      uint64_t key = ++table->next * kSlots + i;
      // Reserve before enqueueing. A sender killed during sendmsg must
      // never leave a message at the head of a reusable queue.
      e = {key, 0, shared[i].receive, -1, true};
      if (!send_packet(shared[i].send, {key, Op::Store, 0}, fd, -1, MSG_DONTWAIT)) {
        e = {};
        return 0;
      }
      return key;
    }
  }
  int task = ipc::watch_fileports();
  if (task < 0) {
    errno = EAGAIN;
    return 0;
  }
  std::lock_guard<std::mutex> lock(local_lock);
  int copy = queued ? queue_file(fd) : fcntl(fd, F_DUPFD_CLOEXEC, kPrivate);
  if (copy < 0) return 0;
  uint64_t key = 0;
  {
    shm::Hold hold(table->lock);
    for (unsigned i = nshared; i < kSlots; ++i) {
      uint64_t next = ++table->next;
      unsigned slot = nshared + next % (kSlots - nshared);
      auto& e = table->entries[slot];
      if (e.key) continue;
      key = next * kSlots + slot;
      e = {key, getpid(), copy, task, queued};
      break;
    }
  }
  if (!key || (client >= 0 && request(key, Op::Store, copy) < 0)) {
    int error = key ? errno : ENFILE;
    if (key) {
      send_packet(client, {key, Op::Drop, 0});
      shm::Hold hold(table->lock);
      table->entries[key % kSlots] = {};
    }
    close(copy);
    errno = error;
    return 0;
  }
  owned.emplace(key, copy);
  if (!queued) {
    kevent::fd_duplicated(fd, copy);
    trap::necp_duplicated(fd, copy, true, true);
  }
  return key;
}

int copy(uint64_t key) {
  std::lock_guard<std::mutex> lock(local_lock);
  Entry e;
  int remote = -1;
  {
    shm::Hold hold(table->lock);
    e = table->entries[key % kSlots];
    if (!key || e.key != key) {
      errno = EBADF;
      return -1;
    }
    if (!e.owner) return peek_file(e.fd);
    // Keep the owner from recycling e.fd until the host has taken a reference.
    if (e.owner != getpid() && client < 0) remote = pidfd::duplicate(e.owner, e.fd);
  }
  if (e.owner != getpid()) {
    if (client >= 0) remote = request(key, Op::Copy);
    if (remote < 0 || !e.queued) return remote;
    int fd = peek_file(remote);
    int error = errno;
    close(remote);
    errno = error;
    return fd;
  }
  if (e.queued) return peek_file(e.fd);
  int fd = fcntl(e.fd, F_DUPFD, 0);
  if (fd >= 0) {
    kevent::fd_duplicated(e.fd, fd);
    trap::necp_duplicated(e.fd, fd);
  }
  return fd;
}

void port_gone(uint64_t key) {
  Entry e;
  {
    shm::Hold hold(table->lock);
    auto& slot = table->entries[key % kSlots];
    if (!key || slot.key != key) return;
    e = slot;
    if (!e.owner) {
      // Discard the message *without* requesting the SCM_RIGHTS descriptor.
      // The last reference goes away without ever closing a guest file.
      Packet packet;
      ssize_t n;
      do n = recv(e.fd, &packet, sizeof packet, MSG_DONTWAIT); while (n < 0 && errno == EINTR);
      if (n == sizeof packet) slot = {};
      return;
    }
    slot = {};
  }
  if (client >= 0) send_packet(client, {key, Op::Drop, 0});
  if (e.owner != getpid()) {
    ipc::notify_fileport_drop(e.task);
  } else {
    std::lock_guard<std::mutex> lock(local_lock);
    if (auto it = owned.find(key); it != owned.end()) {
      release(it->second);
      owned.erase(it);
    }
  }
}

}  // namespace idroid::fileport
