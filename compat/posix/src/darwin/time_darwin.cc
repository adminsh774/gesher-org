// gesher-base: clocks and timers on Darwin. Linux clock ids translate to
// Darwin's (CLOCK_MONOTONIC is mach_absolute_time-based; BOOTTIME uses
// mach_continuous_time so suspend counts, as Linux's does). POSIX timers
// ride kqueue EVFILT_TIMER and deliver through the signal layer.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "../internal.h"
#include <gesher/signal_delivery.h>
#include "host_libc.h"

extern "C" {
uint64_t mach_absolute_time(void);
uint64_t mach_continuous_time(void);
struct mach_timebase_info {
  uint32_t numer;
  uint32_t denom;
};
int mach_timebase_info(struct mach_timebase_info* info);
}

namespace gesher {
namespace {

constexpr int kHostClockRealtime = 0;
constexpr int kHostClockMonotonicRaw = 4;
constexpr int kHostClockMonotonic = 6;
[[maybe_unused]] constexpr int kHostClockUptimeRaw = 8;  // CLOCK_UPTIME_RAW; no guest clock maps to it
constexpr int kHostClockProcessCputime = 12;
constexpr int kHostClockThreadCputime = 16;

int64_t MachToNs(uint64_t mach) {
  static struct mach_timebase_info info = [] {
    struct mach_timebase_info value{};
    mach_timebase_info(&value);
    return value;
  }();
  __int128 ns = static_cast<__int128>(mach) * info.numer / info.denom;
  return static_cast<int64_t>(ns);
}

int HostClock(int clockid, int* host_clock) {
  switch (clockid) {
    case CLOCK_REALTIME:
    case 5:  // CLOCK_REALTIME_COARSE
      *host_clock = kHostClockRealtime;
      return 0;
    case CLOCK_MONOTONIC:
    case 6:  // CLOCK_MONOTONIC_COARSE
      *host_clock = kHostClockMonotonic;
      return 0;
    case CLOCK_PROCESS_CPUTIME_ID:
      *host_clock = kHostClockProcessCputime;
      return 0;
    case CLOCK_THREAD_CPUTIME_ID:
      *host_clock = kHostClockThreadCputime;
      return 0;
    case 4:  // CLOCK_MONOTONIC_RAW
      *host_clock = kHostClockMonotonicRaw;
      return 0;
    case 7:  // CLOCK_BOOTTIME (handled via mach_continuous_time)
      *host_clock = -2;
      return 0;
    case 8:  // CLOCK_REALTIME_ALARM
    case 9:  // CLOCK_BOOTTIME_ALARM
      *host_clock = kHostClockRealtime;
      return 0;
    default:
      // Per-thread/process CPU clocks encoded by pthread_getcpuclockid and
      // clock_getcpuclockid arrive as the plain ids above.
      return -1;
  }
}

int HostClockGettime(int host_clock, struct timespec* ts) {
  using Fn = int (*)(int, struct timespec*);
  static Fn fn = host::Resolve<Fn>("clock_gettime");
  return fn(host_clock, ts);
}

}  // namespace
}  // namespace gesher

extern "C" {

int clock_gettime(clockid_t clockid, struct timespec* ts) {
  if (ts == nullptr) {
    errno = EINVAL;
    return -1;
  }
  int host_clock = 0;
  if (gesher::HostClock(clockid, &host_clock) < 0) {
    errno = EINVAL;
    return -1;
  }
  if (host_clock == -2) {
    int64_t ns = gesher::MachToNs(mach_continuous_time());
    ts->tv_sec = ns / 1000000000LL;
    ts->tv_nsec = ns % 1000000000LL;
    return 0;
  }
  if (gesher::HostClockGettime(host_clock, ts) < 0) return gesher::FailWithLastError();
  return 0;
}

int clock_getres(clockid_t clockid, struct timespec* res) {
  int host_clock = 0;
  if (gesher::HostClock(clockid, &host_clock) < 0) {
    errno = EINVAL;
    return -1;
  }
  if (res != nullptr) {
    res->tv_sec = 0;
    res->tv_nsec = 1;
  }
  return 0;
}

int clock_settime(clockid_t clockid, const struct timespec*) {
  if (clockid != CLOCK_REALTIME) {
    errno = EINVAL;
    return -1;
  }
  errno = EPERM;  // setting the host clock is not Gesher's to do
  return -1;
}

int gettimeofday(struct timeval* tv, void*) {
  using Fn = int (*)(struct timeval*, void*);
  static Fn fn = gesher::host::Resolve<Fn>("gettimeofday");
  if (fn(tv, nullptr) < 0) return gesher::FailWithLastError();
  return 0;
}

int settimeofday(const struct timeval*, const struct timezone*) {
  errno = EPERM;
  return -1;
}

int nanosleep(const struct timespec* req, struct timespec* rem) {
  using Fn = int (*)(const struct timespec*, struct timespec*);
  static Fn fn = gesher::host::Resolve<Fn>("nanosleep");
  int result = fn(req, rem);
  if (result < 0) {
    int saved = errno;
    gesher::DeliverPendingSignals();
    errno = gesher::ErrnoFromHost(saved);
    return -1;
  }
  return 0;
}

int clock_nanosleep(clockid_t clockid, int flags, const struct timespec* req,
                    struct timespec* rem) {
  if (req == nullptr) return EINVAL;
  int host_clock = 0;
  if (gesher::HostClock(clockid, &host_clock) < 0) return EINVAL;
  struct timespec remaining = *req;
  if (flags & TIMER_ABSTIME) {
    struct timespec now;
    if (clock_gettime(clockid, &now) < 0) return errno;
    int64_t diff = (req->tv_sec - now.tv_sec) * 1000000000LL + (req->tv_nsec - now.tv_nsec);
    if (diff <= 0) return 0;
    remaining.tv_sec = diff / 1000000000LL;
    remaining.tv_nsec = diff % 1000000000LL;
  }
  struct timespec rem_local;
  if (nanosleep(&remaining, &rem_local) < 0) {
    if (rem != nullptr && !(flags & TIMER_ABSTIME)) *rem = rem_local;
    return errno;
  }
  return 0;
}

unsigned int sleep(unsigned int seconds) {
  struct timespec req{static_cast<time_t>(seconds), 0};
  struct timespec rem;
  if (nanosleep(&req, &rem) < 0) return static_cast<unsigned int>(rem.tv_sec);
  return 0;
}

int usleep(useconds_t usec) {
  struct timespec req{static_cast<time_t>(usec / 1000000), static_cast<long>(usec % 1000000) * 1000};
  return nanosleep(&req, nullptr);
}

}  // extern "C"

namespace gesher {
namespace {

// ------------------------------------------------------------ POSIX timers

struct PosixTimer {
  int clockid = CLOCK_REALTIME;
  struct sigevent event {};
  int kqueue_fd = -1;
  int64_t interval_ns = 0;
  int64_t deadline_ns = 0;
  int overrun = 0;
  std::thread thread;
  std::atomic<bool> stop{false};
  std::once_flag join_once;
  // Stop the timer thread and join it exactly once. timer_delete, the
  // destructor and the atexit sweep can race each other (a guest thread
  // deleting a timer while another thread exits the process); joining
  // one std::thread from two threads at once is undefined behaviour,
  // so the join itself is serialised through join_once. Callers that
  // lose the race block until the winner's join completes, which keeps
  // timer_delete's "thread is gone on return" guarantee.
  void StopAndJoin() {
    stop.store(true);
    std::call_once(join_once, [this] {
      if (thread.joinable()) thread.join();
    });
  }
  ~PosixTimer() {
    // A timer the guest never deletes is destroyed with g_timers at
    // exit; a joinable std::thread member would call std::terminate.
    StopAndJoin();
  }
};

std::mutex g_timers_mutex;
std::map<timer_t, std::shared_ptr<PosixTimer>> g_timers;

// TimerThread holds a shared_ptr to its own PosixTimer, so destroying
// g_timers at exit only drops each refcount to 1: ~PosixTimer never runs
// and the threads keep firing EnqueueProcess through static destruction.
// Stop and join every live timer from an atexit handler instead (the
// destructor stays as the backstop for timer_delete). The handler is
// registered after g_timers is constructed, so it runs while the map is
// still alive; in a forked child the inherited handler sees the cleared
// map and no-ops until the child creates timers of its own.
void StopAllTimersAtExit() {
  std::map<timer_t, std::shared_ptr<PosixTimer>> timers;
  {
    std::lock_guard<std::mutex> lock(g_timers_mutex);
    timers.swap(g_timers);
  }
  for (auto& [id, timer] : timers) {
    timer->stop.store(true);
  }
  for (auto& [id, timer] : timers) {
    timer->StopAndJoin();
  }
}

std::once_flag g_timers_atexit_once;

void TimerThread(std::shared_ptr<PosixTimer> timer) {
  while (!timer->stop.load()) {
    int64_t now_ns;
    struct timespec now;
    clock_gettime(timer->clockid, &now);
    now_ns = now.tv_sec * 1000000000LL + now.tv_nsec;
    int64_t delay_ns = timer->deadline_ns - now_ns;
    if (timer->deadline_ns == 0) {
      struct timespec pause{0, 10000000};
      nanosleep(&pause, nullptr);
      continue;
    }
    if (delay_ns > 0) {
      // Cap the pause so timer_delete's join (and the destructor's)
      // completes promptly instead of waiting out a long deadline.
      if (delay_ns > 10000000LL) delay_ns = 10000000LL;
      struct timespec pause{static_cast<time_t>(delay_ns / 1000000000LL),
                             static_cast<long>(delay_ns % 1000000000LL)};
      struct timespec rem;
      using Fn = int (*)(const struct timespec*, struct timespec*);
      static Fn fn = host::Resolve<Fn>("nanosleep");
      fn(&pause, &rem);
      continue;
    }
    // Fire.
    if (timer->interval_ns > 0) {
      int64_t missed = (-delay_ns) / timer->interval_ns;
      timer->overrun = static_cast<int>(missed);
      timer->deadline_ns += (missed + 1) * timer->interval_ns;
    } else {
      timer->deadline_ns = 0;
      timer->overrun = 0;
    }
    switch (timer->event.sigev_notify) {
      case SIGEV_SIGNAL: {
        PendingSignal pending;
        pending.signo = timer->event.sigev_signo;
        pending.info.si_signo = pending.signo;
        pending.info.si_code = SI_TIMER;
        pending.info.si_value = timer->event.sigev_value;
        EnqueueProcess(pending);
        break;
      }
      case SIGEV_THREAD: {
        auto fn = timer->event.sigev_notify_function;
        union sigval value = timer->event.sigev_value;
        std::thread([fn, value] { fn(value); }).detach();
        break;
      }
      default:
        break;
    }
  }
}

}  // namespace

}  // namespace gesher

extern "C" {

int timer_create(clockid_t clockid, struct sigevent* sevp, timer_t* timerid) {
  if (timerid == nullptr) {
    errno = EINVAL;
    return -1;
  }
  int host_clock = 0;
  if (gesher::HostClock(clockid, &host_clock) < 0) {
    errno = EINVAL;
    return -1;
  }
  std::call_once(gesher::g_timers_atexit_once,
                 [] { std::atexit(gesher::StopAllTimersAtExit); });
  auto timer = std::make_shared<gesher::PosixTimer>();
  timer->clockid = clockid;
  if (sevp != nullptr) {
    timer->event = *sevp;
  } else {
    timer->event.sigev_notify = SIGEV_SIGNAL;
    timer->event.sigev_signo = SIGALRM;
  }
  timer->thread = std::thread(gesher::TimerThread, timer);
  std::lock_guard<std::mutex> lock(gesher::g_timers_mutex);
  *timerid = reinterpret_cast<timer_t>(timer.get());
  gesher::g_timers[*timerid] = timer;
  return 0;
}

int timer_settime(timer_t timerid, int flags, const struct itimerspec* value,
                  struct itimerspec* old_value) {
  std::shared_ptr<gesher::PosixTimer> timer;
  {
    std::lock_guard<std::mutex> lock(gesher::g_timers_mutex);
    auto it = gesher::g_timers.find(timerid);
    if (it == gesher::g_timers.end()) {
      errno = EINVAL;
      return -1;
    }
    timer = it->second;
  }
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  struct timespec now;
  clock_gettime(timer->clockid, &now);
  int64_t now_ns = now.tv_sec * 1000000000LL + now.tv_nsec;
  if (old_value != nullptr) {
    int64_t remaining = timer->deadline_ns == 0 ? 0 : timer->deadline_ns - now_ns;
    if (remaining < 0) remaining = 0;
    old_value->it_value.tv_sec = remaining / 1000000000LL;
    old_value->it_value.tv_nsec = remaining % 1000000000LL;
    old_value->it_interval.tv_sec = timer->interval_ns / 1000000000LL;
    old_value->it_interval.tv_nsec = timer->interval_ns % 1000000000LL;
  }
  int64_t value_ns = value->it_value.tv_sec * 1000000000LL + value->it_value.tv_nsec;
  timer->interval_ns = value->it_interval.tv_sec * 1000000000LL + value->it_interval.tv_nsec;
  if (value_ns == 0) {
    timer->deadline_ns = 0;
  } else if (flags & TIMER_ABSTIME) {
    timer->deadline_ns = value_ns;
  } else {
    timer->deadline_ns = now_ns + value_ns;
  }
  return 0;
}

int timer_gettime(timer_t timerid, struct itimerspec* value) {
  std::shared_ptr<gesher::PosixTimer> timer;
  {
    std::lock_guard<std::mutex> lock(gesher::g_timers_mutex);
    auto it = gesher::g_timers.find(timerid);
    if (it == gesher::g_timers.end()) {
      errno = EINVAL;
      return -1;
    }
    timer = it->second;
  }
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  struct timespec now;
  clock_gettime(timer->clockid, &now);
  int64_t remaining = timer->deadline_ns == 0
                          ? 0
                          : timer->deadline_ns - (now.tv_sec * 1000000000LL + now.tv_nsec);
  if (remaining < 0) remaining = 0;
  value->it_value.tv_sec = remaining / 1000000000LL;
  value->it_value.tv_nsec = remaining % 1000000000LL;
  value->it_interval.tv_sec = timer->interval_ns / 1000000000LL;
  value->it_interval.tv_nsec = timer->interval_ns % 1000000000LL;
  return 0;
}

int timer_getoverrun(timer_t timerid) {
  std::lock_guard<std::mutex> lock(gesher::g_timers_mutex);
  auto it = gesher::g_timers.find(timerid);
  if (it == gesher::g_timers.end()) {
    errno = EINVAL;
    return -1;
  }
  return it->second->overrun;
}

int timer_delete(timer_t timerid) {
  std::shared_ptr<gesher::PosixTimer> timer;
  {
    std::lock_guard<std::mutex> lock(gesher::g_timers_mutex);
    auto it = gesher::g_timers.find(timerid);
    if (it == gesher::g_timers.end()) {
      errno = EINVAL;
      return -1;
    }
    timer = it->second;
    gesher::g_timers.erase(it);
  }
  timer->StopAndJoin();
  return 0;
}

// ------------------------------------------------------------ interval timers

namespace {

struct IntervalTimer {
  int64_t interval_ns = 0;
  int64_t deadline_ns = 0;
  std::thread thread;
  std::atomic<bool> stop{false};
};

IntervalTimer g_itimer_real;
std::once_flag g_itimer_once;

void ItimerThread(IntervalTimer* timer) {
  while (!timer->stop.load()) {
    if (timer->deadline_ns == 0) {
      struct timespec pause{0, 10000000};
      nanosleep(&pause, nullptr);
      continue;
    }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t delay_ns = timer->deadline_ns - (now.tv_sec * 1000000000LL + now.tv_nsec);
    if (delay_ns > 0) {
      // Cap the pause so the atexit join below completes promptly
      // instead of waiting out a long alarm.
      if (delay_ns > 10000000LL) delay_ns = 10000000LL;
      struct timespec pause{static_cast<time_t>(delay_ns / 1000000000LL),
                             static_cast<long>(delay_ns % 1000000000LL)};
      struct timespec rem;
      using Fn = int (*)(const struct timespec*, struct timespec*);
      static Fn fn = gesher::host::Resolve<Fn>("nanosleep");
      fn(&pause, &rem);
      continue;
    }
    if (timer->interval_ns > 0) {
      timer->deadline_ns += timer->interval_ns;
    } else {
      timer->deadline_ns = 0;
    }
    gesher::PendingSignal pending;
    pending.signo = SIGALRM;
    pending.info.si_signo = SIGALRM;
    pending.info.si_code = SI_KERNEL;
    gesher::EnqueueProcess(pending);
  }
}

}  // namespace

unsigned int alarm(unsigned int seconds) {
  struct itimerval value {};
  struct itimerval old {};
  value.it_value.tv_sec = seconds;
  setitimer(ITIMER_REAL, &value, &old);
  return static_cast<unsigned int>(old.it_value.tv_sec);
}

int setitimer(int which, const struct itimerval* value, struct itimerval* old_value) {
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  if (which != ITIMER_REAL) {
    // ITIMER_VIRTUAL/PROF measure CPU time; approximated as real time
    // (profilers see wall-clock cadence instead of CPU cadence).
    which = ITIMER_REAL;
  }
  std::call_once(g_itimer_once, [] {
    g_itimer_real.thread = std::thread(ItimerThread, &g_itimer_real);
    // A joinable std::thread member in a static calls std::terminate
    // from its destructor at exit (probe 122's teardown abort: the
    // smoke test's alarm(60) spawned this thread). Stop and join it
    // while the statics are still alive.
    std::atexit([] {
      g_itimer_real.stop.store(true);
      if (g_itimer_real.thread.joinable()) g_itimer_real.thread.join();
    });
  });
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t now_ns = now.tv_sec * 1000000000LL + now.tv_nsec;
  if (old_value != nullptr) {
    int64_t remaining = g_itimer_real.deadline_ns == 0 ? 0 : g_itimer_real.deadline_ns - now_ns;
    if (remaining < 0) remaining = 0;
    old_value->it_value.tv_sec = remaining / 1000000000LL;
    old_value->it_value.tv_usec = (remaining % 1000000000LL) / 1000;
    old_value->it_interval.tv_sec = g_itimer_real.interval_ns / 1000000000LL;
    old_value->it_interval.tv_usec = (g_itimer_real.interval_ns % 1000000000LL) / 1000;
  }
  int64_t value_ns = value->it_value.tv_sec * 1000000000LL + value->it_value.tv_usec * 1000;
  g_itimer_real.interval_ns =
      value->it_interval.tv_sec * 1000000000LL + value->it_interval.tv_usec * 1000;
  g_itimer_real.deadline_ns = value_ns == 0 ? 0 : now_ns + value_ns;
  return 0;
}

int getitimer(int which, struct itimerval* value) {
  if (value == nullptr) {
    errno = EINVAL;
    return -1;
  }
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  int64_t remaining = g_itimer_real.deadline_ns == 0
                          ? 0
                          : g_itimer_real.deadline_ns - (now.tv_sec * 1000000000LL + now.tv_nsec);
  if (remaining < 0) remaining = 0;
  value->it_value.tv_sec = remaining / 1000000000LL;
  value->it_value.tv_usec = (remaining % 1000000000LL) / 1000;
  value->it_interval.tv_sec = g_itimer_real.interval_ns / 1000000000LL;
  value->it_interval.tv_usec = (g_itimer_real.interval_ns % 1000000000LL) / 1000;
  (void)which;
  return 0;
}

}  // extern "C"

namespace gesher {
void TimerForkLock() { g_timers_mutex.lock(); }
void TimerForkUnlock() { g_timers_mutex.unlock(); }
// POSIX timers and interval timers are not inherited; their threads do
// not exist in the child.
void TimerAfterFork() {
  g_timers.clear();
  g_itimer_real.interval_ns = 0;
  g_itimer_real.deadline_ns = 0;
  g_itimer_real.stop.store(true);
  if (g_itimer_real.thread.joinable()) g_itimer_real.thread.detach();
  new (&g_itimer_once) std::once_flag();
}
}  // namespace gesher

// gesher/clocks.h: CLOCK_BOOTTIME nanoseconds (sleep included).
extern "C" int64_t gesher_boottime_nanos(void) {
  return gesher::MachToNs(mach_continuous_time());
}
