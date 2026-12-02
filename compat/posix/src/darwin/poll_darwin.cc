// gesher-base: poll and select on Darwin. Guest fds are host fds and the
// pollfd/fd_set layouts match, so these pass through with POLLRDHUP
// synthesized from POLLHUP and ppoll's signal mask honored around the wait.
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

#include "../internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

using PollFn = int (*)(struct pollfd*, nfds_t, int);
using SelectFn = int (*)(int, fd_set* __restrict, fd_set* __restrict, fd_set* __restrict,
                         struct timeval* __restrict);

int DoPoll(struct pollfd* fds, nfds_t nfds, int timeout_ms) {
  static PollFn fn = host::Resolve<PollFn>("poll");
  // POLLRDHUP: ask for POLLIN as well, report RDHUP when the peer hung up.
  bool wants_rdhup[1024] = {};
  nfds_t tracked = nfds < 1024 ? nfds : 1024;
  for (nfds_t i = 0; i < tracked; ++i) {
    if (fds[i].events & POLLRDHUP) {
      wants_rdhup[i] = true;
      fds[i].events = static_cast<short>((fds[i].events & ~POLLRDHUP) | POLLIN);
    }
  }
  int result = fn(fds, nfds, timeout_ms);
  if (result < 0) return FailWithLastError();
  for (nfds_t i = 0; i < tracked; ++i) {
    if (wants_rdhup[i] && (fds[i].revents & POLLHUP)) fds[i].revents |= POLLRDHUP;
  }
  return result;
}

int TimeoutMs(const struct timespec* timeout) {
  if (timeout == nullptr) return -1;
  int64_t ms = timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000;
  return ms > INT_MAX ? INT_MAX : static_cast<int>(ms);
}

}  // namespace
}  // namespace gesher

extern "C" {

int poll(struct pollfd* fds, nfds_t nfds, int timeout) {
  return gesher::DoPoll(fds, nfds, timeout);
}

int ppoll(struct pollfd* fds, nfds_t nfds, const struct timespec* timeout, const void* sigmask) {
  sigset_t old_mask{};
  bool swapped = false;
  if (sigmask != nullptr) {
    sigset_t new_mask = *reinterpret_cast<const sigset_t*>(sigmask);
    sigprocmask(SIG_SETMASK, &new_mask, &old_mask);
    swapped = true;
  }
  int result = gesher::DoPoll(fds, nfds, gesher::TimeoutMs(timeout));
  int saved = errno;
  if (swapped) sigprocmask(SIG_SETMASK, &old_mask, nullptr);
  errno = saved;
  return result;
}

int select(int nfds, fd_set* __restrict readfds, fd_set* __restrict writefds,
           fd_set* __restrict exceptfds, struct timeval* __restrict timeout) {
  static gesher::SelectFn fn = gesher::host::Resolve<gesher::SelectFn>("select");
  int result = fn(nfds, readfds, writefds, exceptfds, timeout);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int pselect(int nfds, fd_set* __restrict readfds, fd_set* __restrict writefds,
            fd_set* __restrict exceptfds, const struct timespec* __restrict timeout,
            const sigset_t* __restrict sigmask) {
  sigset_t old_mask{};
  bool swapped = false;
  if (sigmask != nullptr) {
    sigset_t new_mask = *reinterpret_cast<const sigset_t*>(sigmask);
    sigprocmask(SIG_SETMASK, &new_mask, &old_mask);
    swapped = true;
  }
  struct timeval tv;
  struct timeval* tv_ptr = nullptr;
  if (timeout != nullptr) {
    tv.tv_sec = timeout->tv_sec;
    tv.tv_usec = timeout->tv_nsec / 1000;
    tv_ptr = &tv;
  }
  int result = select(nfds, readfds, writefds, exceptfds, tv_ptr);
  int saved = errno;
  if (swapped) sigprocmask(SIG_SETMASK, &old_mask, nullptr);
  errno = saved;
  return result;
}

}  // extern "C"
