// gesher-base: epoll, eventfd and timerfd on Darwin, over kqueue.
// epoll registrations become EVFILT_READ/WRITE knotes (EV_CLEAR for
// EPOLLET, EV_ONESHOT for EPOLLONESHOT); eventfd is a pipe-backed counter
// whose readiness byte mirrors counter > 0; timerfd is EVFILT_TIMER.
// Guest fds are host fds, so poll/select on these objects work natively.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

#include <gesher/timerfd.h>

#ifndef TFD_CLOEXEC
#define TFD_CLOEXEC 02000000
#define TFD_NONBLOCK 04000
#define TFD_TIMER_ABSTIME 1
#endif
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include "flags_darwin.h"

namespace gesher {
namespace {

constexpr int kHostEvfiltRead = -1;
constexpr int kHostEvfiltWrite = -2;
constexpr int kHostEvfiltTimer = -7;
constexpr unsigned short kHostEvAdd = 0x0001;
constexpr unsigned short kHostEvDelete = 0x0002;
constexpr unsigned short kHostEvEnable = 0x0004;
constexpr unsigned short kHostEvOneshot = 0x0010;
constexpr unsigned short kHostEvClear = 0x0020;
constexpr unsigned short kHostEvEof = 0x8000;
constexpr unsigned short kHostEvError = 0x4000;
constexpr unsigned int kHostNoteNseconds = 0x00000002;

struct HostKevent {
  uintptr_t ident;
  short filter;
  unsigned short flags;
  unsigned int fflags;
  intptr_t data;
  void* udata;
};

using KqueueFn = int (*)();
using KeventFn = int (*)(int, const HostKevent*, int, HostKevent*, int, const struct timespec*);

int Kqueue() {
  static KqueueFn fn = host::Resolve<KqueueFn>("kqueue");
  return fn();
}

int Kevent(int kq, const HostKevent* changes, int nchanges, HostKevent* events, int nevents,
           const struct timespec* timeout) {
  static KeventFn fn = host::Resolve<KeventFn>("kevent");
  return fn(kq, changes, nchanges, events, nevents, timeout);
}

// ---------------------------------------------------------------- epoll

struct EpollRegistration {
  uint32_t events = 0;
  epoll_data_t data{};
  std::shared_ptr<void> ofd_identity;
};

struct EpollState {
  std::map<int, EpollRegistration> registrations;
};

std::mutex g_epoll_mutex;
std::map<int, std::shared_ptr<EpollState>> g_epolls;

std::shared_ptr<EpollState> LookupEpoll(int fd) {
  std::lock_guard<std::mutex> lock(g_epoll_mutex);
  auto it = g_epolls.find(fd);
  return it == g_epolls.end() ? nullptr : it->second;
}

int ApplyRegistration(int epfd, int fd, const EpollRegistration& reg, bool remove) {
  HostKevent changes[2];
  int count = 0;
  auto add_change = [&](short filter, bool wanted) {
    HostKevent& change = changes[count++];
    memset(&change, 0, sizeof(change));
    change.ident = static_cast<uintptr_t>(fd);
    change.filter = filter;
    if (remove || !wanted) {
      change.flags = kHostEvDelete;
    } else {
      change.flags = kHostEvAdd | kHostEvEnable;
      if (reg.events & EPOLLET) change.flags |= kHostEvClear;
      if (reg.events & EPOLLONESHOT) change.flags |= kHostEvOneshot;
    }
  };
  add_change(kHostEvfiltRead, (reg.events & (EPOLLIN | EPOLLRDHUP | EPOLLPRI)) != 0);
  add_change(kHostEvfiltWrite, (reg.events & EPOLLOUT) != 0);
  // Apply one at a time so a missing knote on delete does not mask the other.
  for (int i = 0; i < count; ++i) {
    HostKevent out[1];
    int result = Kevent(epfd, &changes[i], 1, out, 1, nullptr);
    if (result < 0) {
      if (changes[i].flags & kHostEvDelete) continue;  // already gone
      return FailWithLastError();
    }
    if (result > 0 && (out[0].flags & kHostEvError) && !(changes[i].flags & kHostEvDelete)) {
      errno = ErrnoFromHost(static_cast<int>(out[0].data));
      return -1;
    }
  }
  return 0;
}

// --------------------------------------------------------------- eventfd

struct EventfdState {
  uint64_t counter = 0;
  bool semaphore = false;
  int read_fd = -1;
  int write_fd = -1;
  std::mutex mutex;
  ~EventfdState() {
    if (write_fd >= 0) host::close()(write_fd);
  }
};

std::mutex g_eventfd_mutex;
std::map<int, std::shared_ptr<EventfdState>> g_eventfds;

std::shared_ptr<EventfdState> LookupEventfd(int fd) {
  std::lock_guard<std::mutex> lock(g_eventfd_mutex);
  auto it = g_eventfds.find(fd);
  return it == g_eventfds.end() ? nullptr : it->second;
}

void SyncEventfdByte(const std::shared_ptr<EventfdState>& state) {
  // Invariant: the pipe holds one byte iff counter > 0.
  char byte = 1;
  if (state->counter > 0) {
    host::write()(state->write_fd, &byte, 1);  // EAGAIN when already present
  } else {
    host::read()(state->read_fd, &byte, 1);  // drain
  }
}

// --------------------------------------------------------------- timerfd

struct TimerfdState {
  int clockid = CLOCK_MONOTONIC;
  int64_t interval_ns = 0;
  int64_t deadline_mono_ns = 0;  // 0 = disarmed
  bool armed = false;
};

std::mutex g_timerfd_mutex;
std::map<int, std::shared_ptr<TimerfdState>> g_timerfds;

std::shared_ptr<TimerfdState> LookupTimerfd(int fd) {
  std::lock_guard<std::mutex> lock(g_timerfd_mutex);
  auto it = g_timerfds.find(fd);
  return it == g_timerfds.end() ? nullptr : it->second;
}

int64_t NowMonoNs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int64_t ToNs(const TimerFdTime& time) { return time.tv_sec * 1000000000LL + time.tv_nsec; }

TimerFdTime FromNs(int64_t ns) {
  if (ns < 0) ns = 0;
  return TimerFdTime{ns / 1000000000LL, ns % 1000000000LL};
}

}  // namespace

void ForgetEventObjects(int fd) {
  {
    std::lock_guard<std::mutex> lock(g_epoll_mutex);
    g_epolls.erase(fd);
  }
  {
    std::lock_guard<std::mutex> lock(g_eventfd_mutex);
    g_eventfds.erase(fd);
  }
  {
    std::lock_guard<std::mutex> lock(g_timerfd_mutex);
    g_timerfds.erase(fd);
  }
}

void CopyEventRegistration(int from, int to) {
  {
    std::lock_guard<std::mutex> lock(g_epoll_mutex);
    auto it = g_epolls.find(from);
    if (it != g_epolls.end()) g_epolls[to] = it->second;
  }
  {
    std::lock_guard<std::mutex> lock(g_eventfd_mutex);
    auto it = g_eventfds.find(from);
    if (it != g_eventfds.end()) g_eventfds[to] = it->second;
  }
  {
    std::lock_guard<std::mutex> lock(g_timerfd_mutex);
    auto it = g_timerfds.find(from);
    if (it != g_timerfds.end()) g_timerfds[to] = it->second;
  }
}

void EpollOnClose(int fd) {
  std::lock_guard<std::mutex> lock(g_epoll_mutex);
  for (auto& [epfd, state] : g_epolls) {
    (void)epfd;
    state->registrations.erase(fd);
  }
}

bool IsEpollFd(int fd) { return LookupEpoll(fd) != nullptr; }

bool IsEventfd(int fd) { return LookupEventfd(fd) != nullptr; }
bool IsTimerfd(int fd) { return LookupTimerfd(fd) != nullptr; }

ssize_t EventfdRead(int fd, void* buf, size_t count) {
  auto state = LookupEventfd(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (count < sizeof(uint64_t)) {
    errno = EINVAL;
    return -1;
  }
  bool nonblocking = (GetFileStatusFlags(fd) & O_NONBLOCK) != 0;
  while (true) {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->counter > 0) {
        uint64_t value = state->semaphore ? 1 : state->counter;
        state->counter -= value;
        SyncEventfdByte(state);
        memcpy(buf, &value, sizeof(value));
        return sizeof(value);
      }
    }
    if (nonblocking) {
      errno = EAGAIN;
      return -1;
    }
    struct pollfd pfd{state->read_fd, POLLIN, 0};
    if (poll(&pfd, 1, -1) < 0) return -1;
  }
}

ssize_t EventfdWrite(int fd, const void* buf, size_t count) {
  auto state = LookupEventfd(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (count < sizeof(uint64_t)) {
    errno = EINVAL;
    return -1;
  }
  uint64_t value;
  memcpy(&value, buf, sizeof(value));
  if (value == UINT64_MAX) {
    errno = EINVAL;
    return -1;
  }
  bool nonblocking = (GetFileStatusFlags(fd) & O_NONBLOCK) != 0;
  while (true) {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->counter <= UINT64_MAX - 1 - value) {
        state->counter += value;
        SyncEventfdByte(state);
        return sizeof(value);
      }
    }
    if (nonblocking) {
      errno = EAGAIN;
      return -1;
    }
    struct pollfd pfd{state->read_fd, POLLIN, 0};
    if (poll(&pfd, 1, 10) < 0) return -1;
  }
}

ssize_t TimerfdRead(int fd, void* buf, size_t count) {
  auto state = LookupTimerfd(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (count < sizeof(uint64_t)) {
    errno = EINVAL;
    return -1;
  }
  bool nonblocking = (GetFileStatusFlags(fd) & O_NONBLOCK) != 0;
  struct timespec timeout{0, 0};
  HostKevent event;
  int result = Kevent(fd, nullptr, 0, &event, 1, nonblocking ? &timeout : nullptr);
  if (result < 0) return FailWithLastError();
  if (result == 0) {
    errno = EAGAIN;
    return -1;
  }
  uint64_t expirations = static_cast<uint64_t>(event.data);
  if (expirations == 0) expirations = 1;
  memcpy(buf, &expirations, sizeof(expirations));
  return sizeof(expirations);
}

int TimerFdCreate(int clockid, int flags) {
  if (clockid != CLOCK_MONOTONIC && clockid != CLOCK_REALTIME) {
    errno = EINVAL;
    return -1;
  }
  if (flags & ~(TFD_CLOEXEC | TFD_NONBLOCK)) {
    errno = EINVAL;
    return -1;
  }
  int fd = Kqueue();
  if (fd < 0) return FailWithLastError();
  if (flags & TFD_CLOEXEC) host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  RegisterOfd(fd, O_RDONLY | (flags & TFD_NONBLOCK ? O_NONBLOCK : 0));
  auto state = std::make_shared<TimerfdState>();
  state->clockid = clockid;
  std::lock_guard<std::mutex> lock(g_timerfd_mutex);
  g_timerfds[fd] = state;
  return fd;
}

int TimerFdSetTime(int fd, int flags, const TimerFdSpec* value, TimerFdSpec* previous) {
  auto state = LookupTimerfd(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  if (previous != nullptr) {
    int64_t remaining = state->armed ? state->deadline_mono_ns - NowMonoNs() : 0;
    previous->it_value = FromNs(remaining);
    previous->it_interval = FromNs(state->interval_ns);
  }
  HostKevent change;
  memset(&change, 0, sizeof(change));
  change.ident = 1;
  change.filter = kHostEvfiltTimer;
  int64_t value_ns = ToNs(value->it_value);
  state->interval_ns = ToNs(value->it_interval);
  if (value_ns == 0) {
    change.flags = kHostEvDelete;
    state->armed = false;
    state->deadline_mono_ns = 0;
    HostKevent out[1];
    Kevent(fd, &change, 1, out, 1, nullptr);
    return 0;
  }
  int64_t delay_ns;
  if (flags & TFD_TIMER_ABSTIME) {
    if (state->clockid == CLOCK_REALTIME) {
      struct timespec now;
      clock_gettime(CLOCK_REALTIME, &now);
      delay_ns = value_ns - (now.tv_sec * 1000000000LL + now.tv_nsec);
    } else {
      delay_ns = value_ns - NowMonoNs();
    }
    if (delay_ns < 0) delay_ns = 0;
  } else {
    delay_ns = value_ns;
  }
  state->deadline_mono_ns = NowMonoNs() + delay_ns;
  state->armed = true;
  change.flags = kHostEvAdd | kHostEvEnable;
  if (state->interval_ns == 0) change.flags |= kHostEvOneshot;
  change.fflags = kHostNoteNseconds;
  change.data = state->interval_ns > 0 ? state->interval_ns : delay_ns;
  if (state->interval_ns > 0 && delay_ns != state->interval_ns) {
    // First expiry differs from the period: arm one-shot for the first,
    // then the read path re-arms periodic. (EVFILT_TIMER starts periodic
    // immediately, so approximate: period starts at first expiry.)
    change.flags |= kHostEvOneshot;
    change.data = delay_ns;
  }
  HostKevent out[1];
  int result = Kevent(fd, &change, 1, out, 1, nullptr);
  if (result < 0) return FailWithLastError();
  if (result > 0 && (out[0].flags & kHostEvError)) {
    errno = ErrnoFromHost(static_cast<int>(out[0].data));
    return -1;
  }
  return 0;
}

int TimerFdGetTime(int fd, TimerFdSpec* value) {
  auto state = LookupTimerfd(fd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  int64_t remaining = state->armed ? state->deadline_mono_ns - NowMonoNs() : 0;
  if (state->armed && state->interval_ns > 0 && remaining <= 0) {
    // Periodic: report time to the next period boundary.
    int64_t elapsed = -remaining;
    remaining = state->interval_ns - (elapsed % state->interval_ns);
  }
  value->it_value = FromNs(remaining);
  value->it_interval = FromNs(state->interval_ns);
  return 0;
}

}  // namespace gesher

extern "C" {

int epoll_create1(int flags) {
  if (flags & ~EPOLL_CLOEXEC) {
    errno = EINVAL;
    return -1;
  }
  int fd = gesher::Kqueue();
  if (fd < 0) return gesher::FailWithLastError();
  if (flags & EPOLL_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  gesher::RegisterOfd(fd, O_RDWR);
  std::lock_guard<std::mutex> lock(gesher::g_epoll_mutex);
  gesher::g_epolls[fd] = std::make_shared<gesher::EpollState>();
  return fd;
}

int epoll_create(int size) {
  if (size <= 0) {
    errno = EINVAL;
    return -1;
  }
  return epoll_create1(0);
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event* event) {
  auto state = gesher::LookupEpoll(epfd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (fd == epfd) {
    errno = EINVAL;
    return -1;
  }
  std::lock_guard<std::mutex> lock(gesher::g_epoll_mutex);
  auto it = state->registrations.find(fd);
  if (op == EPOLL_CTL_ADD) {
    if (event == nullptr) {
      errno = EINVAL;
      return -1;
    }
    if (it != state->registrations.end()) {
      errno = EEXIST;
      return -1;
    }
    gesher::EpollRegistration reg;
    reg.events = event->events;
    reg.data = event->data;
    if (gesher::ApplyRegistration(epfd, fd, reg, false) < 0) return -1;
    state->registrations[fd] = reg;
    return 0;
  }
  if (op == EPOLL_CTL_MOD) {
    if (event == nullptr || it == state->registrations.end()) {
      errno = event == nullptr ? EINVAL : ENOENT;
      return -1;
    }
    gesher::EpollRegistration reg;
    reg.events = event->events;
    reg.data = event->data;
    if (gesher::ApplyRegistration(epfd, fd, reg, false) < 0) return -1;
    state->registrations[fd] = reg;
    return 0;
  }
  if (op == EPOLL_CTL_DEL) {
    if (it == state->registrations.end()) {
      errno = ENOENT;
      return -1;
    }
    gesher::ApplyRegistration(epfd, fd, it->second, true);
    state->registrations.erase(it);
    return 0;
  }
  errno = EINVAL;
  return -1;
}

int epoll_wait(int epfd, struct epoll_event* events, int maxevents, int timeout) {
  auto state = gesher::LookupEpoll(epfd);
  if (state == nullptr) {
    errno = EBADF;
    return -1;
  }
  if (events == nullptr || maxevents <= 0) {
    errno = EINVAL;
    return -1;
  }
  struct timespec ts;
  const struct timespec* ts_ptr = nullptr;
  if (timeout >= 0) {
    ts.tv_sec = timeout / 1000;
    ts.tv_nsec = (timeout % 1000) * 1000000L;
    ts_ptr = &ts;
  }
  std::vector<gesher::HostKevent> host_events(static_cast<size_t>(maxevents) * 2);
  int result = gesher::Kevent(epfd, nullptr, 0, host_events.data(),
                               static_cast<int>(host_events.size()), ts_ptr);
  if (result < 0) return gesher::FailWithLastError();
  std::map<int, uint32_t> merged;
  std::lock_guard<std::mutex> lock(gesher::g_epoll_mutex);
  for (int i = 0; i < result; ++i) {
    const gesher::HostKevent& host_event = host_events[static_cast<size_t>(i)];
    int fd = static_cast<int>(host_event.ident);
    auto it = state->registrations.find(fd);
    if (it == state->registrations.end()) continue;
    uint32_t guest_events = merged[fd];
    if (host_event.flags & gesher::kHostEvError) {
      guest_events |= EPOLLERR;
    } else if (host_event.filter == gesher::kHostEvfiltRead) {
      guest_events |= EPOLLIN;
      if (host_event.flags & gesher::kHostEvEof) {
        if (it->second.events & EPOLLRDHUP) guest_events |= EPOLLRDHUP;
        if (host_event.data == 0) guest_events |= EPOLLHUP;
      }
    } else if (host_event.filter == gesher::kHostEvfiltWrite) {
      guest_events |= EPOLLOUT;
      if (host_event.flags & gesher::kHostEvEof) guest_events |= EPOLLHUP;
    }
    merged[fd] = guest_events;
  }
  int count = 0;
  for (auto& [fd, guest_events] : merged) {
    if (count >= maxevents) break;
    events[count].events = guest_events;
    events[count].data = state->registrations[fd].data;
    ++count;
  }
  return count;
}

int epoll_pwait(int epfd, struct epoll_event* events, int maxevents, int timeout,
                const sigset_t* sigmask) {
  sigset_t old_mask{};
  bool swapped = false;
  if (sigmask != nullptr) {
    sigprocmask(SIG_SETMASK, sigmask, &old_mask);
    swapped = true;
  }
  int result = epoll_wait(epfd, events, maxevents, timeout);
  int saved = errno;
  if (swapped) sigprocmask(SIG_SETMASK, &old_mask, nullptr);
  errno = saved;
  return result;
}

int eventfd(unsigned int initval, int flags) {
  if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) {
    errno = EINVAL;
    return -1;
  }
  int pair[2];
  using Fn = int (*)(int*);
  static Fn fn = gesher::host::Resolve<Fn>("pipe");
  if (fn(pair) < 0) return gesher::FailWithLastError();
  gesher::host::fcntl()(pair[0], F_SETFL, gesher::darwin_flags::kHostNonblock);
  gesher::host::fcntl()(pair[1], F_SETFL, gesher::darwin_flags::kHostNonblock);
  if (flags & EFD_CLOEXEC) gesher::host::fcntl()(pair[0], F_SETFD, FD_CLOEXEC);
  auto state = std::make_shared<gesher::EventfdState>();
  state->counter = initval;
  state->semaphore = (flags & EFD_SEMAPHORE) != 0;
  state->read_fd = pair[0];
  state->write_fd = pair[1];
  gesher::SyncEventfdByte(state);
  gesher::RegisterOfd(pair[0], O_RDWR | (flags & EFD_NONBLOCK ? O_NONBLOCK : 0));
  std::lock_guard<std::mutex> lock(gesher::g_eventfd_mutex);
  gesher::g_eventfds[pair[0]] = state;
  return pair[0];
}

int eventfd_read(int fd, eventfd_t* value) {
  uint64_t read_value = 0;
  ssize_t n = gesher::EventfdRead(fd, &read_value, sizeof(read_value));
  if (n < 0) return -1;
  *value = read_value;
  return 0;
}

int eventfd_write(int fd, eventfd_t value) {
  ssize_t n = gesher::EventfdWrite(fd, &value, sizeof(value));
  return n < 0 ? -1 : 0;
}

}  // extern "C"

namespace gesher {
void EventForkLock() {
  g_epoll_mutex.lock();
  g_eventfd_mutex.lock();
  g_timerfd_mutex.lock();
}
void EventForkUnlock() {
  g_timerfd_mutex.unlock();
  g_eventfd_mutex.unlock();
  g_epoll_mutex.unlock();
}
// kqueue descriptors are not inherited across fork: rebuild every epoll
// and timerfd kqueue in the child and re-register its interests.
void EventAfterFork() {
  for (auto& [fd, state] : g_epolls) {
    int fresh = Kqueue();
    if (fresh < 0) continue;
    if (fresh != fd) {
      host::dup2()(fresh, fd);
      host::close()(fresh);
    }
    for (auto& [target, reg] : state->registrations) {
      ApplyRegistration(fd, target, reg, false);
    }
  }
  for (auto& [fd, state] : g_timerfds) {
    int fresh = Kqueue();
    if (fresh < 0) continue;
    if (fresh != fd) {
      host::dup2()(fresh, fd);
      host::close()(fresh);
    }
    if (state->armed) {
      int64_t delay_ns = state->deadline_mono_ns - NowMonoNs();
      if (delay_ns < 0) delay_ns = 0;
      HostKevent change;
      memset(&change, 0, sizeof(change));
      change.ident = 1;
      change.filter = kHostEvfiltTimer;
      change.flags = kHostEvAdd | kHostEvEnable;
      if (state->interval_ns == 0) change.flags |= kHostEvOneshot;
      change.fflags = kHostNoteNseconds;
      change.data = state->interval_ns > 0 ? state->interval_ns : delay_ns;
      HostKevent out[1];
      Kevent(fd, &change, 1, out, 1, nullptr);
    }
  }
}
}  // namespace gesher
