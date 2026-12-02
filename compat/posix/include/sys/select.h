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
// Claim the host <sys/_select.h> guard as well: that header declares
// select with a versioned asm label (_select$1050) which collides with
// Gesher's declaration below and would propagate to poll_darwin.cc's
// definition, emitting the wrong symbol. The host header is reached
// through <sys/time.h> (and <unistd.h>), so claiming its guard keeps
// the host declaration out in any include order; this header provides
// fd_set and the declarations itself.
#ifndef _SYS__SELECT_H_
#define _SYS__SELECT_H_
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
// <sys/time.h> stays included on Darwin: the _SYS__SELECT_H_ claims
// (above, and in <sys/time.h> and <unistd.h>) make the host's pull-in
// of <sys/_select.h> a no-op, so the include is safe and translation
// units keep the complete struct timeval they may rely on.
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

#if defined(__APPLE__)
#ifdef __cplusplus
extern "C" {
#endif

// Gesher's own declarations stand alone: the _SYS__SELECT_H_ claim
// above keeps the host's asm-labelled select out, and the host pselect
// (Darwin's 32-bit sigset_t) is never declared because this header
// shadows <sys/select.h>. pselect keeps the wide Linux sigset_t;
// poll_darwin.cc converts.
int select(int nfds, fd_set* __restrict readfds, fd_set* __restrict writefds,
           fd_set* __restrict exceptfds, struct timeval* __restrict timeout);
int pselect(int nfds, fd_set* __restrict readfds, fd_set* __restrict writefds,
            fd_set* __restrict exceptfds, const struct timespec* __restrict timeout,
            const sigset_t* __restrict sigmask);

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
