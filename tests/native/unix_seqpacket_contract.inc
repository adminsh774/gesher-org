// AF_UNIX SOCK_SEQPACKET socketpair contract (roadmap N44), shared by
// tests/native/unix_seqpacket_test.c (an x86-64 Android library on Gesher,
// through the bionic shim and gesher-base's socket layer) and the Linux
// reference (tools/test_unix_seqpacket_reference.py compiles it natively).
// Every assertion here must hold on Linux: reliable, ordered records that keep
// their boundaries; MSG_TRUNC and MSG_PEEK; FIONREAD; a full peer that fails a
// nonblocking writer with EAGAIN and blocks a blocking one until the reader
// drains it; end of file, EPIPE, ECONNRESET and half-close after close and
// shutdown; poll/epoll readiness; and SCM_RIGHTS descriptors that live and die
// with their record. Android's InputChannel is such a pair (32 KiB buffers).
// Capacities differ between Linux and Gesher, so no assertion counts them.
//
// The includer defines check(name, ok) and seqpacket_rights_available(): 1
// when SCM_RIGHTS can travel (always on Linux; on Gesher with a descriptor
// broker), else 0, in which case sending one must fail with EOPNOTSUPP.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static void seqpacket_sleep_ms(int ms) {
  struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
  nanosleep(&t, NULL);
}

static int seqpacket_revents(int fd, short events, int timeout_ms) {
  struct pollfd p = {fd, events, 0};
  return poll(&p, 1, timeout_ms) < 0 ? -1 : p.revents;
}

// A record's bytes: its index and length stamped through it.
static void seqpacket_fill(unsigned char* data, size_t size, uint32_t index) {
  for (size_t i = 0; i < size; ++i) data[i] = (unsigned char)(index * 31u + i * 7u + size);
}

static int seqpacket_matches(const unsigned char* data, size_t size, uint32_t index) {
  for (size_t i = 0; i < size; ++i) {
    if (data[i] != (unsigned char)(index * 31u + i * 7u + size)) return 0;
  }
  return 1;
}

static int seqpacket_set_nonblocking(int fd, int on) {
  const int flags = fcntl(fd, F_GETFL);
  if (flags < 0) return -1;
  return fcntl(fd, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
}

static size_t seqpacket_record_size(uint32_t index) { return (index * 37u) % 700u; }

// Fills a nonblocking writer until EAGAIN; returns the records queued.
static int seqpacket_fill_until_full(int fd, uint32_t first, size_t size) {
  unsigned char data[4096];
  int count = 0;
  for (;;) {
    seqpacket_fill(data, size, first + (uint32_t)count);
    const ssize_t n = send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? count : -1;
    if ((size_t)n != size) return -1;
    if (++count > 200000) return -1;  // never full
  }
}

// Reads `count` records of `size` bytes stamped from `first`, in order.
static int seqpacket_drain(int fd, uint32_t first, int count, size_t size) {
  unsigned char data[4096];
  for (int i = 0; i < count; ++i) {
    const ssize_t n = recv(fd, data, sizeof(data), MSG_DONTWAIT);
    if (n != (ssize_t)size || !seqpacket_matches(data, size, first + (uint32_t)i)) return 0;
  }
  return 1;
}

static void seqpacket_boundaries(void) {
  int sv[2];
  check("socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC)",
        socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
  int type = 0;
  socklen_t len = sizeof(type);
  check("SO_TYPE is SOCK_SEQPACKET",
        getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_SEQPACKET);
  int domain = 0;
  len = sizeof(domain);
  check("SO_DOMAIN is AF_UNIX", getsockopt(sv[0], SOL_SOCKET, SO_DOMAIN, &domain, &len) == 0 &&
                                    domain == AF_UNIX);
  int protocol = -1;
  len = sizeof(protocol);
  check("SO_PROTOCOL is 0", getsockopt(sv[0], SOL_SOCKET, SO_PROTOCOL, &protocol, &len) == 0 &&
                                protocol == 0);
  struct sockaddr_storage name;
  memset(&name, 0, sizeof(name));
  socklen_t name_len = sizeof(name);
  check("getsockname: an unnamed AF_UNIX socket",
        getsockname(sv[0], (struct sockaddr*)&name, &name_len) == 0 && name.ss_family == AF_UNIX &&
            name_len == sizeof(sa_family_t));
  memset(&name, 0, sizeof(name));
  name_len = sizeof(name);
  check("getpeername: an unnamed AF_UNIX peer",
        getpeername(sv[0], (struct sockaddr*)&name, &name_len) == 0 && name.ss_family == AF_UNIX &&
            name_len == sizeof(sa_family_t));
  {
    char byte = 0;
    memset(&name, 0x5a, sizeof(name));
    name_len = sizeof(name);
    check("recvfrom: the unnamed sender has no source address (length 0)",
          send(sv[0], "n", 1, 0) == 1 &&
              recvfrom(sv[1], &byte, 1, 0, (struct sockaddr*)&name, &name_len) == 1 && name_len == 0 &&
              ((unsigned char*)&name)[0] == 0x5a);
  }

  unsigned char data[1024], got[1024];
  int sent_ok = 1, read_ok = 1;
  // Five rounds of 40, well within Linux's default send buffer.
  for (uint32_t round = 0; round < 5; ++round) {
    for (uint32_t i = round * 40; i < round * 40 + 40; ++i) {
      const size_t size = seqpacket_record_size(i);
      seqpacket_fill(data, size, i);
      if (send(sv[0], data, size, 0) != (ssize_t)size) sent_ok = 0;
    }
    for (uint32_t i = round * 40; i < round * 40 + 40; ++i) {
      const size_t size = seqpacket_record_size(i);
      const ssize_t n = recv(sv[1], got, sizeof(got), 0);
      if (n != (ssize_t)size || !seqpacket_matches(got, size, i)) read_ok = 0;
    }
  }
  check("200 records of 0..699 bytes are sent", sent_ok);
  check("each arrives whole, once, in order", read_ok);
  errno = 0;
  check("then the queue is empty (EAGAIN)", recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);

  check("an empty record is sent", send(sv[0], "", 0, 0) == 0);
  check("and read as an empty record", recv(sv[1], got, sizeof(got), 0) == 0);
  errno = 0;
  check("which is not end of file", recv(sv[1], got, sizeof(got), 0) < 0 && errno == EAGAIN);

  check("three records for FIONREAD", send(sv[0], "abc", 3, 0) == 3 && send(sv[0], "defghi", 6, 0) == 6 &&
                                          send(sv[0], "", 0, 0) == 0);
  int queued = -1;
  check("FIONREAD counts every queued record's payload",
        ioctl(sv[1], FIONREAD, &queued) == 0 && queued == 9);
  check("MSG_PEEK sees the first record", recv(sv[1], got, sizeof(got), MSG_PEEK) == 3 &&
                                               memcmp(got, "abc", 3) == 0);
  check("MSG_PEEK | MSG_TRUNC reports its length", recv(sv[1], got, 1, MSG_PEEK | MSG_TRUNC) == 3);
  check("a read takes the peeked record", recv(sv[1], got, sizeof(got), 0) == 3 && memcmp(got, "abc", 3) == 0);
  struct iovec io = {got, 4};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  check("a short buffer gets the head of the record", recvmsg(sv[1], &m, 0) == 4 && memcmp(got, "defg", 4) == 0);
  check("with MSG_TRUNC set", (m.msg_flags & MSG_TRUNC) != 0);
  check("and the rest of the record is discarded", recv(sv[1], got, sizeof(got), 0) == 0);
  check("MSG_TRUNC returns a record's full length", send(sv[0], "0123456789", 10, 0) == 10 &&
                                                       recv(sv[1], got, 4, MSG_TRUNC) == 10);
  errno = 0;
  check("FIONREAD of an empty queue is 0", ioctl(sv[1], FIONREAD, &queued) == 0 && queued == 0);

  char p1[3] = {0}, p2[8] = {0};
  struct iovec out[2] = {{(void*)"wx", 2}, {(void*)"yz", 2}};
  struct iovec in[2] = {{p1, 3}, {p2, sizeof(p2)}};
  check("writev() sends one record, readv() scatters it",
        writev(sv[0], out, 2) == 4 && readv(sv[1], in, 2) == 4 && memcmp(p1, "wxy", 3) == 0 && p2[0] == 'z');
  close(sv[0]);
  close(sv[1]);
}

static void seqpacket_large(void) {
  int sv[2];
  check("large: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
  static unsigned char big[200000], back[200001];
  seqpacket_fill(big, sizeof(big), 7);
  check("a 200000-byte record is sent whole", send(sv[0], big, sizeof(big), 0) == (ssize_t)sizeof(big));
  check("and read whole", recv(sv[1], back, sizeof(back), 0) == (ssize_t)sizeof(big) &&
                              seqpacket_matches(back, sizeof(big), 7));
  static unsigned char huge[500000];
  errno = 0;
  check("a record larger than the send buffer allows is EMSGSIZE",
        send(sv[0], huge, sizeof(huge), MSG_DONTWAIT) < 0 && errno == EMSGSIZE);
  errno = 0;
  check("and nothing was sent", recv(sv[1], back, sizeof(back), MSG_DONTWAIT) < 0 && errno == EAGAIN);
  close(sv[0]);
  close(sv[1]);
}

// InputChannel: both ends nonblocking with 32 KiB buffers; the publisher gets
// EAGAIN when the consumer falls behind, then resumes once it has drained.
static void seqpacket_backpressure(void) {
  int sv[2];
  check("backpressure: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const int size = 32 * 1024;
  check("SO_SNDBUF and SO_RCVBUF of 32 KiB, as InputChannel sets them",
        setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0 &&
            setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0 &&
            setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0 &&
            setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == 0);
  int value = 0;
  socklen_t len = sizeof(value);
  check("SO_SNDBUF reads back doubled, as Linux keeps it",
        getsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &value, &len) == 0 && value == 2 * size);
  len = sizeof(value);
  check("SO_RCVBUF reads back doubled too",
        getsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &value, &len) == 0 && value == 2 * size);

  uint32_t next = 0;
  for (int cycle = 0; cycle < 3; ++cycle) {
    const int queued = seqpacket_fill_until_full(sv[0], next, 256);
    char what[96];
    snprintf(what, sizeof(what), "cycle %d: a full peer fails the writer with EAGAIN (no record lost)", cycle);
    check(what, queued > 0 && queued < 100000);
    snprintf(what, sizeof(what), "cycle %d: the full writer is not writable", cycle);
    check(what, seqpacket_revents(sv[0], POLLOUT, 0) == 0);
    snprintf(what, sizeof(what), "cycle %d: the reader is readable", cycle);
    check(what, (seqpacket_revents(sv[1], POLLIN, 0) & POLLIN) != 0);
    snprintf(what, sizeof(what), "cycle %d: every queued record drains whole and in order", cycle);
    check(what, queued > 0 && seqpacket_drain(sv[1], next, queued, 256));
    errno = 0;
    snprintf(what, sizeof(what), "cycle %d: then the reader is empty", cycle);
    char byte;
    check(what, recv(sv[1], &byte, 1, 0) < 0 && errno == EAGAIN);
    snprintf(what, sizeof(what), "cycle %d: and the writer is writable again", cycle);
    check(what, (seqpacket_revents(sv[0], POLLOUT, 2000) & POLLOUT) != 0);
    next += (uint32_t)(queued > 0 ? queued : 0);
  }

  // Closed while full: the reader still gets every record, then end of file.
  const int queued = seqpacket_fill_until_full(sv[0], next, 256);
  check("closed while full: the writer filled the queue", queued > 0);
  close(sv[0]);
  check("closed while full: the reader drains every record", queued > 0 && seqpacket_drain(sv[1], next, queued, 256));
  char byte;
  check("then reads end of file", recv(sv[1], &byte, 1, 0) == 0);
  check("again", recv(sv[1], &byte, 1, 0) == 0);
  close(sv[1]);
}

struct seqpacket_writer {
  int fd, total;
  size_t size;
  volatile int sent;
  int ok;
};

static void* seqpacket_write_all(void* raw) {
  struct seqpacket_writer* w = (struct seqpacket_writer*)raw;
  unsigned char data[4096];
  w->ok = 1;
  for (int i = 0; i < w->total; ++i) {
    seqpacket_fill(data, w->size, (uint32_t)i);
    if (send(w->fd, data, w->size, MSG_NOSIGNAL) != (ssize_t)w->size) { w->ok = 0; break; }
    __atomic_store_n(&w->sent, i + 1, __ATOMIC_SEQ_CST);
  }
  return NULL;
}

struct seqpacket_reader {
  int fd;
  ssize_t result;
  int error;
};

static void* seqpacket_read_one(void* raw) {
  struct seqpacket_reader* r = (struct seqpacket_reader*)raw;
  char data[64];
  r->result = recv(r->fd, data, sizeof(data), 0);
  r->error = errno;
  return NULL;
}

static void seqpacket_blocking(void) {
  int sv[2];
  check("blocking: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const int size = 32 * 1024;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
  const int capacity = seqpacket_fill_until_full(sv[0], 0, 256);
  check("blocking: measure the pair's capacity", capacity > 0);
  check("drain it", capacity > 0 && seqpacket_drain(sv[1], 0, capacity, 256));
  check("make the writer blocking", seqpacket_set_nonblocking(sv[0], 0) == 0);

  struct seqpacket_writer w = {sv[0], capacity + 64, 256, 0, 0};
  pthread_t thread;
  check("a blocking writer sends more than the pair holds",
        pthread_create(&thread, NULL, seqpacket_write_all, &w) == 0);
  seqpacket_sleep_ms(300);
  const int stalled = __atomic_load_n(&w.sent, __ATOMIC_SEQ_CST);
  check("it blocks while the peer is full", stalled < w.total);
  int drained = 1;
  for (int i = 0; i < w.total && drained; ++i) {
    unsigned char data[4096];
    ssize_t n;
    for (int tries = 0; (n = recv(sv[1], data, sizeof(data), 0)) < 0 && errno == EAGAIN && tries < 5000; ++tries) {
      seqpacket_sleep_ms(1);
    }
    if (n != 256 || !seqpacket_matches(data, 256, (uint32_t)i)) drained = 0;
  }
  pthread_join(thread, NULL);
  check("and completes as the reader drains, every record whole and in order", drained && w.ok);

  // A blocking reader wakes for a record, then for the peer's close.
  check("make the reader blocking", seqpacket_set_nonblocking(sv[1], 0) == 0);
  struct seqpacket_reader r = {sv[1], -2, 0};
  check("a blocking reader waits", pthread_create(&thread, NULL, seqpacket_read_one, &r) == 0);
  seqpacket_sleep_ms(100);
  check("until a record arrives", send(sv[0], "wake", 4, 0) == 4);
  pthread_join(thread, NULL);
  check("and returns it", r.result == 4);
  r.result = -2;
  check("a blocking reader waits again", pthread_create(&thread, NULL, seqpacket_read_one, &r) == 0);
  seqpacket_sleep_ms(100);
  close(sv[0]);
  pthread_join(thread, NULL);
  check("the peer's close wakes it with end of file", r.result == 0);

  struct timeval timeout = {0, 100000};
  int other[2];
  check("SO_RCVTIMEO pair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, other) == 0 &&
                               setsockopt(other[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
  char byte;
  errno = 0;
  check("a blocking read with SO_RCVTIMEO times out with EAGAIN",
        recv(other[1], &byte, 1, 0) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
  close(other[0]);
  close(other[1]);
  close(sv[1]);
}

static void seqpacket_close_and_shutdown(void) {
  char buf[64];
  int sv[2];
  check("close: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("two records before the close", send(sv[0], "one", 3, 0) == 3 && send(sv[0], "two", 3, 0) == 3);
  close(sv[0]);
  int revents = seqpacket_revents(sv[1], POLLIN, 1000);
  check("a closed peer is POLLIN | POLLHUP", (revents & POLLIN) && (revents & POLLHUP));
  check("records sent before the close are read", recv(sv[1], buf, sizeof(buf), 0) == 3 &&
                                                     recv(sv[1], buf, sizeof(buf), 0) == 3 &&
                                                     memcmp(buf, "two", 3) == 0);
  check("then end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  errno = 0;
  check("writing to a closed peer is EPIPE", send(sv[1], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  errno = 0;
  check("also with write()", write(sv[1], "x", 1) < 0 && errno == EPIPE);
  close(sv[1]);

  check("half-close: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("a record before shutdown(SHUT_WR)", send(sv[0], "last", 4, 0) == 4);
  check("shutdown(SHUT_WR)", shutdown(sv[0], SHUT_WR) == 0);
  errno = 0;
  check("its own writes are EPIPE", send(sv[0], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  revents = seqpacket_revents(sv[1], POLLIN, 1000);
  check("the peer is readable, not hung up", (revents & POLLIN) && !(revents & POLLHUP));
  check("the peer reads the record", recv(sv[1], buf, sizeof(buf), 0) == 4 && memcmp(buf, "last", 4) == 0);
  check("then end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  check("again", recv(sv[1], buf, sizeof(buf), 0) == 0);
  check("FIONREAD after end of file is 0", ioctl(sv[1], FIONREAD, &revents) == 0 && revents == 0);
  check("the peer can still write back", send(sv[1], "back", 4, 0) == 4);
  check("and the half-closed end reads it", recv(sv[0], buf, sizeof(buf), 0) == 4 && memcmp(buf, "back", 4) == 0);
  close(sv[0]);
  close(sv[1]);

  check("SHUT_RDWR: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("shutdown(SHUT_RDWR)", shutdown(sv[0], SHUT_RDWR) == 0);
  revents = seqpacket_revents(sv[1], POLLIN, 1000);
  check("the peer is POLLHUP", (revents & POLLHUP) != 0);
  check("the peer reads end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  errno = 0;
  check("and its writes are EPIPE", send(sv[1], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  errno = 0;
  check("the shut down end reads end of file", recv(sv[0], buf, sizeof(buf), 0) == 0);
  close(sv[0]);
  close(sv[1]);

  check("SHUT_RD: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("a record before shutdown(SHUT_RD)", send(sv[0], "kept", 4, 0) == 4);
  check("shutdown(SHUT_RD)", shutdown(sv[1], SHUT_RD) == 0);
  check("a queued record is still read", recv(sv[1], buf, sizeof(buf), 0) == 4);
  check("then an empty queue is end of file, not EAGAIN", recv(sv[1], buf, sizeof(buf), 0) == 0);
  close(sv[0]);
  close(sv[1]);

  // A peer that closes with records unread resets the connection.
  check("reset: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("a record the peer never reads", send(sv[1], "unread", 6, 0) == 6);
  close(sv[0]);
  revents = seqpacket_revents(sv[1], POLLIN, 1000);
  check("the reset end is POLLERR | POLLHUP", (revents & POLLERR) && (revents & POLLHUP));
  errno = 0;
  check("its first read reports ECONNRESET", recv(sv[1], buf, sizeof(buf), 0) < 0 && errno == ECONNRESET);
  check("later reads are end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  errno = 0;
  check("and writes are EPIPE", send(sv[1], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  close(sv[1]);
}

static void seqpacket_epoll(void) {
  int sv[2];
  check("epoll: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const int ep = epoll_create1(EPOLL_CLOEXEC);
  struct epoll_event e;
  memset(&e, 0, sizeof(e));
  e.events = EPOLLIN;
  e.data.fd = sv[1];
  check("epoll_ctl(EPOLL_CTL_ADD, EPOLLIN)", ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &e) == 0);
  struct epoll_event out[2];
  check("an empty pair is not ready", epoll_wait(ep, out, 2, 0) == 0);
  check("a record arrives", send(sv[0], "e", 1, 0) == 1);
  check("EPOLLIN once it is queued", epoll_wait(ep, out, 2, 1000) == 1 && (out[0].events & EPOLLIN));
  char buf[8];
  check("level-triggered until it is read", epoll_wait(ep, out, 2, 0) == 1 && recv(sv[1], buf, sizeof(buf), 0) == 1);
  check("then not ready", epoll_wait(ep, out, 2, 0) == 0);
  close(sv[0]);
  check("the peer's close is EPOLLIN | EPOLLHUP",
        epoll_wait(ep, out, 2, 1000) == 1 && (out[0].events & EPOLLIN) && (out[0].events & EPOLLHUP));
  close(ep);
  close(sv[1]);
}

static ssize_t seqpacket_send_fd(int fd, const char* data, size_t size, int carried) {
  char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof(control));
  struct iovec io = {(void*)data, size};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  m.msg_control = control;
  m.msg_controllen = sizeof(control);
  struct cmsghdr* c = CMSG_FIRSTHDR(&m);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &carried, sizeof(int));
  return sendmsg(fd, &m, MSG_NOSIGNAL);
}

// Returns the bytes read; *received the descriptor, or -1; *flags msg_flags.
static ssize_t seqpacket_recv_fd(int fd, char* data, size_t size, int* received, int* flags) {
  char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof(control));
  struct iovec io = {data, size};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  m.msg_control = control;
  m.msg_controllen = sizeof(control);
  const ssize_t n = recvmsg(fd, &m, 0);
  *received = -1;
  *flags = m.msg_flags;
  struct cmsghdr* c = n >= 0 ? CMSG_FIRSTHDR(&m) : NULL;
  if (c != NULL && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
      c->cmsg_len == CMSG_LEN(sizeof(int))) {
    memcpy(received, CMSG_DATA(c), sizeof(int));
  }
  return n;
}

// Does writing to this pipe fail with EPIPE (no reader left anywhere)?
static int seqpacket_pipe_has_no_reader(int write_end) {
  for (int tries = 0; tries < 200; ++tries) {
    errno = 0;
    if (write(write_end, "p", 1) < 0 && errno == EPIPE) return 1;
    seqpacket_sleep_ms(10);
  }
  return 0;
}

static void seqpacket_rights(void) {
  int sv[2], pipefd[2];
  check("rights: socketpair and pipe", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0 &&
                                         pipe(pipefd) == 0);
  if (!seqpacket_rights_available()) {
    errno = 0;
    check("no descriptor broker: SCM_RIGHTS fails with EOPNOTSUPP",
          seqpacket_send_fd(sv[0], "x", 1, pipefd[0]) < 0 && errno == EOPNOTSUPP);
    char byte;
    errno = 0;
    check("and nothing was sent", recv(sv[1], &byte, 1, 0) < 0 && errno == EAGAIN);
    close(pipefd[0]);
    close(pipefd[1]);
    close(sv[0]);
    close(sv[1]);
    return;
  }
  char buf[16];
  int received = -1, flags = 0;
  check("a record carries a pipe's read end", seqpacket_send_fd(sv[0], "fd", 2, pipefd[0]) == 2);
  check("recvmsg delivers it with the record", seqpacket_recv_fd(sv[1], buf, sizeof(buf), &received, &flags) == 2 &&
                                                   received >= 0 && received != pipefd[0]);
  check("it is the same pipe", write(pipefd[1], "q", 1) == 1 && received >= 0 &&
                                   read(received, buf, 1) == 1 && buf[0] == 'q');
  if (received >= 0) close(received);

  check("a truncated record still delivers its descriptor",
        seqpacket_send_fd(sv[0], "0123456789", 10, pipefd[0]) == 10 &&
            seqpacket_recv_fd(sv[1], buf, 4, &received, &flags) == 4 && (flags & MSG_TRUNC) && received >= 0);
  if (received >= 0) close(received);

  check("records keep their own descriptors in order",
        seqpacket_send_fd(sv[0], "a", 1, pipefd[0]) == 1 && send(sv[0], "b", 1, 0) == 1 &&
            seqpacket_send_fd(sv[0], "c", 1, pipefd[1]) == 1);
  int a = -1, c = -1, none = -1;
  check("the first record has the read end",
        seqpacket_recv_fd(sv[1], buf, sizeof(buf), &a, &flags) == 1 && buf[0] == 'a' && a >= 0);
  check("the second none", seqpacket_recv_fd(sv[1], buf, sizeof(buf), &none, &flags) == 1 && buf[0] == 'b' &&
                              none == -1);
  check("the third the write end", seqpacket_recv_fd(sv[1], buf, sizeof(buf), &c, &flags) == 1 &&
                                       buf[0] == 'c' && c >= 0);
  check("they are the pipe's two ends", a >= 0 && c >= 0 && write(c, "r", 1) == 1 && read(a, buf, 1) == 1 &&
                                            buf[0] == 'r');
  if (a >= 0) close(a);
  if (c >= 0) close(c);

  // The in-flight read end is the pipe's last reader once ours is closed: a
  // read without control data discards it with its record, and the pipe has
  // no reader left.
  signal(SIGPIPE, SIG_IGN);
  check("the read end in flight, ours closed", seqpacket_send_fd(sv[0], "z", 1, pipefd[0]) == 1 &&
                                                 close(pipefd[0]) == 0);
  check("while in flight it keeps the pipe readable", write(pipefd[1], "s", 1) == 1);
  check("a read without control data takes the record", recv(sv[1], buf, sizeof(buf), 0) == 1 && buf[0] == 'z');
  check("and discards its descriptor: the pipe has no reader", seqpacket_pipe_has_no_reader(pipefd[1]));
  close(pipefd[1]);
  close(sv[0]);
  close(sv[1]);
}

// After the peer's SHUT_WR this end reads 0 and may still answer; closing it
// afterwards must end the connection cleanly (end of file, not a reset).
static void seqpacket_half_close_exchange(void) {
  char buf[64];
  int sv[2];
  check("exchange: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("A sends a request and shuts down writing",
        send(sv[0], "request", 7, 0) == 7 && shutdown(sv[0], SHUT_WR) == 0);
  check("B reads the request", recv(sv[1], buf, sizeof(buf), 0) == 7 && memcmp(buf, "request", 7) == 0);
  check("then end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  int revents = seqpacket_revents(sv[1], POLLIN | POLLRDHUP, 0);
  check("B stays readable with POLLRDHUP after reading it", (revents & POLLIN) && (revents & POLLRDHUP) &&
                                                            !(revents & POLLHUP));
  check("and still reads end of file", recv(sv[1], buf, sizeof(buf), 0) == 0);
  check("B answers and closes", send(sv[1], "response", 8, 0) == 8 && close(sv[1]) == 0);
  check("A reads the answer", recv(sv[0], buf, sizeof(buf), 0) == 8 && memcmp(buf, "response", 8) == 0);
  errno = 0;
  check("then end of file, not a reset", recv(sv[0], buf, sizeof(buf), 0) == 0);
  close(sv[0]);

  check("exchange SHUT_RDWR: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("A sends a request and shuts down both directions",
        send(sv[0], "request", 7, 0) == 7 && shutdown(sv[0], SHUT_RDWR) == 0);
  check("B reads the request, then end of file",
        recv(sv[1], buf, sizeof(buf), 0) == 7 && recv(sv[1], buf, sizeof(buf), 0) == 0);
  errno = 0;
  check("B's answer is EPIPE", send(sv[1], "response", 8, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  check("B closes", close(sv[1]) == 0);
  errno = 0;
  check("A reads end of file, not a reset", recv(sv[0], buf, sizeof(buf), 0) == 0);
  close(sv[0]);
}

static void seqpacket_readiness(void) {
  char buf[64];
  int sv[2];
  check("readiness: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  struct epoll_event e, out[2];
  memset(&e, 0, sizeof(e));
  e.events = EPOLLIN | EPOLLRDHUP;
  e.data.fd = sv[1];
  check("epoll_ctl(EPOLLIN | EPOLLRDHUP)", ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &e) == 0);
  check("no EPOLLRDHUP on an open pair", send(sv[0], "x", 1, 0) == 1 && epoll_wait(ep, out, 2, 1000) == 1 &&
                                             (out[0].events & EPOLLIN) && !(out[0].events & EPOLLRDHUP));
  check("drain", recv(sv[1], buf, sizeof(buf), 0) == 1);
  check("the peer's SHUT_WR", shutdown(sv[0], SHUT_WR) == 0);
  check("is EPOLLIN | EPOLLRDHUP", epoll_wait(ep, out, 2, 1000) == 1 && (out[0].events & EPOLLIN) &&
                                       (out[0].events & EPOLLRDHUP) && !(out[0].events & EPOLLHUP));
  close(ep);
  close(sv[0]);
  close(sv[1]);

  check("SHUT_RD: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("an empty end is not readable", seqpacket_revents(sv[1], POLLIN | POLLRDHUP, 0) == 0);
  check("its own shutdown(SHUT_RD)", shutdown(sv[1], SHUT_RD) == 0);
  int revents = seqpacket_revents(sv[1], POLLIN | POLLRDHUP, 0);
  check("makes it POLLIN | POLLRDHUP", (revents & POLLIN) && (revents & POLLRDHUP));
  close(sv[0]);
  close(sv[1]);

  check("EPOLLET: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  ep = epoll_create1(EPOLL_CLOEXEC);
  memset(&e, 0, sizeof(e));
  e.events = EPOLLIN | EPOLLET;
  e.data.fd = sv[1];
  check("epoll_ctl(EPOLLIN | EPOLLET)", ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &e) == 0);
  check("a record is one edge", send(sv[0], "1", 1, 0) == 1 && epoll_wait(ep, out, 2, 1000) == 1);
#ifndef SEQPACKET_EPOLL_SOCKET_EDGES_OPEN
  check("not reported again while unread", epoll_wait(ep, out, 2, 100) == 0);
#else
  // Gesher's epoll reports sockets level-triggered even with EPOLLET (an open
  // epoll contract, compat/posix/src/epoll.cc "Other descriptor backends still
  // use level readiness"); the Linux reference checks the edge.
  (void)epoll_wait(ep, out, 2, 0);
#endif
  check("another record is a new edge", send(sv[0], "2", 1, 0) == 1 && epoll_wait(ep, out, 2, 1000) == 1);
  check("both records are queued", recv(sv[1], buf, sizeof(buf), 0) == 1 && buf[0] == '1' &&
                                       recv(sv[1], buf, sizeof(buf), 0) == 1 && buf[0] == '2');
  close(ep);
  close(sv[0]);
  close(sv[1]);

  check("reset readiness: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("a record the peer never reads, then its close", send(sv[1], "u", 1, 0) == 1 && close(sv[0]) == 0);
  revents = seqpacket_revents(sv[1], POLLIN, 1000);
  check("POLLERR before the error is read", (revents & POLLERR) != 0);
  errno = 0;
  check("the read reports ECONNRESET", recv(sv[1], buf, sizeof(buf), 0) < 0 && errno == ECONNRESET);
  revents = seqpacket_revents(sv[1], POLLIN, 0);
  check("then no POLLERR, still POLLIN | POLLHUP", !(revents & POLLERR) && (revents & POLLIN) && (revents & POLLHUP));
  close(sv[1]);

  check("peek: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("a 10-byte record", send(sv[0], "0123456789", 10, 0) == 10);
  struct iovec io = {buf, 4};
  struct msghdr m;
  memset(&m, 0, sizeof(m));
  m.msg_iov = &io;
  m.msg_iovlen = 1;
  check("MSG_PEEK of a truncated record returns its head with MSG_TRUNC",
        recvmsg(sv[1], &m, MSG_PEEK) == 4 && (m.msg_flags & MSG_TRUNC) && memcmp(buf, "0123", 4) == 0);
  check("and leaves the whole record queued", recv(sv[1], buf, sizeof(buf), 0) == 10);
  errno = 0;
  check("MSG_OOB sends are EOPNOTSUPP", send(sv[0], "o", 1, MSG_OOB) < 0 && errno == EOPNOTSUPP);
  errno = 0;
  check("MSG_OOB reads are EOPNOTSUPP", recv(sv[1], buf, sizeof(buf), MSG_OOB) < 0 && errno == EOPNOTSUPP);
  struct sockaddr_un elsewhere;
  memset(&elsewhere, 0, sizeof(elsewhere));
  elsewhere.sun_family = AF_UNIX;
  strcpy(elsewhere.sun_path, "/nonexistent/gesher-seqpacket");
  check("sendto ignores a destination on the connected pair",
        sendto(sv[0], "a", 1, 0, (struct sockaddr*)&elsewhere, sizeof(elsewhere)) == 1 &&
            recv(sv[1], buf, sizeof(buf), 0) == 1 && buf[0] == 'a');
  close(sv[0]);
  close(sv[1]);
}

// SO_SNDBUF bounds a record (Linux: SO_SNDBUF - 32) and what a writer queues.
static void seqpacket_send_buffer(void) {
  int sv[2];
  check("send buffer: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const int size = 32 * 1024;
  int value = 0;
  socklen_t len = sizeof(value);
  check("SO_SNDBUF 32 KiB reads back as 64 KiB",
        setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0 &&
            getsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &value, &len) == 0 && value == 2 * size);
  static unsigned char big[2 * 32 * 1024];
  seqpacket_fill(big, 2 * size - 32, 3);
  errno = 0;
  check("a record of SO_SNDBUF - 31 bytes is EMSGSIZE",
        send(sv[0], big, 2 * size - 31, 0) < 0 && errno == EMSGSIZE);
  static unsigned char back[2 * 32 * 1024];
  check("one of SO_SNDBUF - 32 bytes goes through whole",
        send(sv[0], big, 2 * size - 32, 0) == 2 * size - 32 &&
            recv(sv[1], back, sizeof(back), 0) == 2 * size - 32 && seqpacket_matches(back, 2 * size - 32, 3));
  const int queued = seqpacket_fill_until_full(sv[0], 0, 256);
  check("a full writer has queued no more payload than its SO_SNDBUF (plus one record)",
        queued > 0 && (long)queued * 256 <= 2L * size + 4096);
  check("and every record drains", queued > 0 && seqpacket_drain(sv[1], 0, queued, 256));
  close(sv[0]);
  close(sv[1]);
}

struct seqpacket_contender {
  int fd, id, ok;
};

static void* seqpacket_contend(void* raw) {
  struct seqpacket_contender* c = (struct seqpacket_contender*)raw;
  unsigned char data[300];
  c->ok = 1;
  for (uint32_t i = 0; i < 200; ++i) {
    data[0] = (unsigned char)c->id;
    memcpy(data + 1, &i, sizeof(i));
    seqpacket_fill(data + 8, sizeof(data) - 8, (uint32_t)c->id * 1000u + i);
    if (send(c->fd, data, sizeof(data), MSG_NOSIGNAL) != (ssize_t)sizeof(data)) { c->ok = 0; break; }
  }
  return NULL;
}

// Several threads writing one end: every record arrives whole, each
// writer's records in its order.
static void seqpacket_contention(void) {
  int sv[2];
  check("contention: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
  struct seqpacket_contender writers[4];
  pthread_t threads[4];
  int started = 1;
  for (int i = 0; i < 4; ++i) {
    writers[i].fd = sv[0];
    writers[i].id = i;
    writers[i].ok = 0;
    if (pthread_create(&threads[i], NULL, seqpacket_contend, &writers[i]) != 0) started = 0;
  }
  check("four writers start", started);
  uint32_t next[4] = {0, 0, 0, 0};
  int whole = 1;
  for (int n = 0; n < 800 && whole; ++n) {
    unsigned char data[512];
    const ssize_t got = recv(sv[1], data, sizeof(data), 0);
    uint32_t seq = 0;
    if (got == 300) memcpy(&seq, data + 1, sizeof(seq));
    if (got != 300 || data[0] >= 4 || seq != next[data[0]] ||
        !seqpacket_matches(data + 8, 292, (uint32_t)data[0] * 1000u + seq)) whole = 0;
    else ++next[data[0]];
  }
  // On a failure the writers may be blocked on a full pair: closing the
  // reading end fails their sends (EPIPE) so they can be joined.
  if (!whole) close(sv[1]);
  for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
  check("800 records arrive whole, each writer's in order", whole &&
                                                             writers[0].ok && writers[1].ok && writers[2].ok && writers[3].ok);
  close(sv[0]);
  if (whole) close(sv[1]);
}

#ifdef SEQPACKET_FORK
#include <sys/wait.h>
// Two processes on one pair (the Linux reference forks; Gesher's x86-64 code
// has no fork, see tests/windows/tracks/40-native-libs.ps1).
static void seqpacket_two_processes(void) {
  int sv[2];
  check("processes: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
  pid_t child = fork();
  if (child == 0) {
    close(sv[0]);
    char buf[64];
    int ok = recv(sv[1], buf, sizeof(buf), 0) == 4 && send(sv[1], "pong", 4, 0) == 4 &&
             recv(sv[1], buf, sizeof(buf), 0) == 0;
    _exit(ok ? 0 : 1);
  }
  close(sv[1]);  // the child's end lives only in the child now
  char buf[64];
  check("the parent pings the child", send(sv[0], "ping", 4, 0) == 4);
  check("and reads its answer", recv(sv[0], buf, sizeof(buf), 0) == 4 && memcmp(buf, "pong", 4) == 0);
  check("the parent's SHUT_WR is the child's end of file", shutdown(sv[0], SHUT_WR) == 0);
  int status = 0;
  check("the child saw it and exited cleanly", waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                                                   WEXITSTATUS(status) == 0);
  check("the child's exit is the parent's end of file", recv(sv[0], buf, sizeof(buf), 0) == 0);
  close(sv[0]);
}
#endif

// A close over unread records while the survivor also has records queued:
// the survivor reports ECONNRESET first (the pending error, as on Linux),
// then reads every record the closer sent, then end of file.
static void seqpacket_reset_with_queued(void) {
  int sv[2];
  check("reset with queued records: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("the closer sends two records", send(sv[0], "q1", 2, 0) == 2 && send(sv[0], "q2", 2, 0) == 2);
  check("the survivor sends one the closer never reads", send(sv[1], "u", 1, 0) == 1);
  close(sv[0]);
  char buf[16];
  int records = 0, resets = 0, in_order = 1, eof = 0, reset_first = 0;
  // The order is the survivor's once the closer's end has arrived (POLLHUP):
  // on Gesher that end is a loopback FIN, which can follow close() by a moment.
  int revents = 0;
  for (int i = 0; i < 200; ++i) {
    revents = seqpacket_revents(sv[1], POLLIN, 10);
    if (revents & POLLHUP) break;
    seqpacket_sleep_ms(10);
  }
  check("the closer's end arrives (POLLHUP)", (revents & POLLHUP) != 0);
  check("the survivor sees the pending error (POLLERR)", (revents & POLLERR) != 0);
  for (int i = 0; i < 10 && !eof; ++i) {
    errno = 0;
    const ssize_t n = recv(sv[1], buf, sizeof(buf), 0);
    if (n == 2) {
      if (buf[0] != 'q' || buf[1] != (char)('1' + records)) in_order = 0;
      ++records;
    } else if (n < 0 && errno == ECONNRESET) {
      if (records == 0) reset_first = 1;
      ++resets;
    } else if (n == 0) {
      eof = 1;
    } else if (n < 0 && errno == EAGAIN) {
      seqpacket_sleep_ms(10);
    } else {
      in_order = 0;
    }
  }
  check("the survivor reads both queued records, in order", records == 2 && in_order);
  check("it reports ECONNRESET exactly once, before the records", resets == 1 && reset_first);
  check("then end of file", eof && recv(sv[1], buf, sizeof(buf), 0) == 0);
  errno = 0;
  check("and its writes are EPIPE", send(sv[1], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
  close(sv[1]);
}

// Reads what a closed peer left (`size`-byte records stamped from `first`)
// until end of file, waiting while the queue is momentarily empty: counts
// whole records in order and ECONNRESET reports. 1 if it reached end of file.
static int seqpacket_read_to_end(int fd, uint32_t first, size_t size, int* records, int* resets, int* whole) {
  unsigned char data[4096];
  *records = 0;
  *resets = 0;
  *whole = 1;
  for (int i = 0; i < 100000; ++i) {
    errno = 0;
    const ssize_t n = recv(fd, data, sizeof(data), 0);
    if (n == 0) return 1;
    if (n < 0 && errno == ECONNRESET) {
      ++*resets;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (seqpacket_revents(fd, POLLIN, 5000) == 0) return 0;
    } else if (n == (ssize_t)size && seqpacket_matches(data, size, first + (uint32_t)*records)) {
      ++*records;
    } else {
      *whole = 0;
      return 0;
    }
  }
  return 0;
}

// The closer fills the survivor's queue with large records and closes. The
// survivor reads while the closer's end is still on its way (with both
// buffers full that end can only follow the reads): every record whole and
// in order, then end of file (on Gesher a record whose tail the close could
// not send would be lost, and reported as ECONNRESET; Linux never splits).
static void seqpacket_closed_full_of_large(void) {
  int sv[2];
  check("closed full of large records: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const size_t size = 4000;
  const int queued = seqpacket_fill_until_full(sv[0], 900, size);
  check("the closer fills the queue with 4000-byte records", queued > 0);
  close(sv[0]);
  int records = 0, resets = 0, whole = 1;
  const int eof = seqpacket_read_to_end(sv[1], 900, size, &records, &resets, &whole);
  check("every read is a whole record, in order, then end of file", eof && whole);
  check("every record arrives (or ECONNRESET reports one lost in the close)",
        resets == 0 ? records == queued : resets == 1 && records < queued);
  char byte;
  check("and stays the end", recv(sv[1], &byte, 1, 0) == 0);
  close(sv[1]);
}

// A close over unread records while the closer's queue toward the survivor
// is full: the reset marker has to wait behind those records. The survivor
// still reads every record, reports ECONNRESET at most once, then 0.
static void seqpacket_unread_full_close(void) {
  int sv[2];
  check("unread, full, close: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  const size_t size = 256;
  const int queued = seqpacket_fill_until_full(sv[0], 400, size);
  check("the closer fills the survivor's queue", queued > 0);
  check("the survivor sends one record the closer never reads", send(sv[1], "u", 1, 0) == 1);
  close(sv[0]);
  int records = 0, resets = 0, whole = 1;
  const int eof = seqpacket_read_to_end(sv[1], 400, size, &records, &resets, &whole);
  check("the survivor reads every record, whole and in order, then 0", eof && whole && records == queued);
  check("reporting ECONNRESET at most once", resets <= 1);
  close(sv[1]);
}

// shutdown(SHUT_RDWR), then a close over unread records: nothing the
// survivor had queued is lost. Linux reports ECONNRESET first; on Gesher the
// ended sending side carries no reset marker, and the survivor reads its
// records, then 0 (ADR 0088).
static void seqpacket_unread_shutdown_close(void) {
  int sv[2];
  check("unread, SHUT_RDWR, close: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  unsigned char data[64];
  int sent = 1;
  for (uint32_t i = 0; i < 3; ++i) {
    seqpacket_fill(data, 64, 70 + i);
    sent &= send(sv[0], data, 64, 0) == 64;
  }
  check("the closer sends three records", sent);
  check("the survivor sends one the closer never reads", send(sv[1], "u", 1, 0) == 1);
  check("the closer shuts down both directions", shutdown(sv[0], SHUT_RDWR) == 0);
  close(sv[0]);
  int records = 0, resets = 0, whole = 1;
  const int eof = seqpacket_read_to_end(sv[1], 70, 64, &records, &resets, &whole);
  check("the survivor reads all three records, in order, then 0", eof && whole && records == 3);
  check("reporting ECONNRESET at most once", resets <= 1);
  close(sv[1]);
}

// shutdown(SHUT_WR), then a close over unread records, with nothing queued
// for the survivor: its end-of-records marker is not the last word. Once the
// closer's end has arrived the survivor reports ECONNRESET, then 0.
static void seqpacket_shut_wr_then_reset(void) {
  int sv[2];
  check("SHUT_WR, then reset: socketpair", socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
  check("the closer shuts down its writing side", shutdown(sv[0], SHUT_WR) == 0);
  check("the survivor sends one record the closer never reads", send(sv[1], "u", 1, 0) == 1);
  close(sv[0]);
  int revents = 0;
  for (int i = 0; i < 200; ++i) {
    revents = seqpacket_revents(sv[1], POLLIN, 10);
    if (revents & POLLERR) break;
    seqpacket_sleep_ms(10);
  }
  check("the survivor sees the pending error (POLLERR)", (revents & POLLERR) != 0);
  char byte;
  errno = 0;
  check("its read reports ECONNRESET", recv(sv[1], &byte, 1, 0) < 0 && errno == ECONNRESET);
  check("then end of file", recv(sv[1], &byte, 1, 0) == 0);
  close(sv[1]);
}

static void seqpacket_contract(void) {
  signal(SIGPIPE, SIG_IGN);
  seqpacket_boundaries();
  seqpacket_large();
  seqpacket_backpressure();
  seqpacket_blocking();
  seqpacket_close_and_shutdown();
  seqpacket_epoll();
  seqpacket_rights();
  seqpacket_half_close_exchange();
  seqpacket_readiness();
  seqpacket_send_buffer();
  seqpacket_contention();
  seqpacket_reset_with_queued();
  seqpacket_closed_full_of_large();
  seqpacket_unread_full_close();
  seqpacket_unread_shutdown_close();
  seqpacket_shut_wr_then_reset();
#ifdef SEQPACKET_FORK
  seqpacket_two_processes();
#endif
}
