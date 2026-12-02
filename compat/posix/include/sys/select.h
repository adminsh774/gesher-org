// gesher-base: <sys/select.h>, Linux's fd_set (FD_SETSIZE descriptors in a
// bit array) over gesher-base's descriptors: select and pselect wait through
// poll (src/select.cc), so they take files, pipes, sockets, eventfds and
// epoll descriptors alike.
//
// Do not include <winsock2.h> in the same file: it defines its own fd_set
// (an array of SOCKET handles) and select.
#pragma once

#if defined(__APPLE__)
// Darwin's fd_set layout (32-bit words, FD_SETSIZE 1024, bit n in word
// n/32 at bit n%32) is declared here rather than adopted from the host
// header: the host's select/pselect declarations carry __restrict and
// Darwin's 32-bit sigset_t, which collide with Gesher's definitions
// (src/darwin/poll_darwin.cc passes the fd_set straight to the host
// select, so the layout must stay Darwin's). Claim Darwin's _FD_SET guard
// before <sys/time.h> pulls its typedef in; if a host header already
// defined it, the host's fd_set has the same layout and stands.
#ifndef _FD_SET
#define _FD_SET
typedef struct fd_set {
  int fds_bits[1024 / 32];
} fd_set;
#endif
#undef FD_SETSIZE
#define FD_SETSIZE 1024
#undef FD_ZERO
#define FD_ZERO(set) __builtin_memset((set), 0, sizeof(fd_set))
#undef FD_SET
#define FD_SET(fd, set) ((void) ((set)->fds_bits[(fd) / 32] |= (1 << ((fd) % 32))))
#undef FD_CLR
#define FD_CLR(fd, set) ((void) ((set)->fds_bits[(fd) / 32] &= ~(1 << ((fd) % 32))))
#undef FD_ISSET
#define FD_ISSET(fd, set) (((set)->fds_bits[(fd) / 32] & (1 << ((fd) % 32))) != 0)
#endif

#include <signal.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

#if defined(__APPLE__)
// Adopt the host's select declaration instead of redeclaring it: the host
// header is reached anyway through <unistd.h>, and a second declaration
// with Gesher's types collides with it (different language linkage). The
// _FD_SET claim above suppresses the host fd_set typedef, so the host
// declaration takes Gesher's fd_set, whose layout is Darwin's.
#include_next <sys/select.h>

#ifdef __cplusplus
extern "C" {
#endif

// pselect keeps Gesher's declaration: the host's carries Darwin's 32-bit
// sigset_t, while guests pass the wide Linux sigset (poll_darwin.cc
// converts). The host pselect declaration is feature-guarded off in this
// build, so this declaration stands alone.
int pselect(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds,
            const struct timespec* timeout, const sigset_t* sigmask);

#ifdef __cplusplus
}
#endif

#else

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FD_SETSIZE
#define FD_SETSIZE 1024
#endif

typedef unsigned long long __fd_mask;
#define __NFDBITS (8 * (int) sizeof(__fd_mask))

typedef struct {
  __fd_mask fds_bits[FD_SETSIZE / __NFDBITS];
} fd_set;

#define __FD_ELT(fd) ((fd) / __NFDBITS)
#define __FD_MASK(fd) ((__fd_mask) 1 << ((fd) % __NFDBITS))

#define FD_ZERO(set) __builtin_memset((set), 0, sizeof(fd_set))
#define FD_SET(fd, set) ((void) ((set)->fds_bits[__FD_ELT(fd)] |= __FD_MASK(fd)))
#define FD_CLR(fd, set) ((void) ((set)->fds_bits[__FD_ELT(fd)] &= ~__FD_MASK(fd)))
#define FD_ISSET(fd, set) (((set)->fds_bits[__FD_ELT(fd)] & __FD_MASK(fd)) != 0)

int select(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds,
           struct timeval* timeout);
int pselect(int nfds, fd_set* readfds, fd_set* writefds, fd_set* exceptfds,
            const struct timespec* timeout, const sigset_t* sigmask);

#ifdef __cplusplus
}
#endif

#endif  // __APPLE__
