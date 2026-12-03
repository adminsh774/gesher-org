// gesher bionic shim: waits a signal interrupts, Darwin backend.
//
// The shim's blocking calls (nanosleep and clock_nanosleep, the futex waits
// under pthread mutexes, condition variables and semaphores, F_SETLKW) end
// early when a signal directed at the waiting thread runs a handler, as on
// Linux. Windows keeps the signals in user space (signal_bionic.cc) and so owns
// the whole wait; here gesher_posix's signal layer (signal_darwin.cc) already
// queues, masks and delivers them, and a host nudge interrupts the target
// thread. What the shim needs on top of that, shim_internal.h's contract:
//
//   * a thread's futex waits end with EINTR when a signal is directed at it
//     (AttachSignalInterrupt / DetachSignalInterrupt, over the futex interrupt
//     cell of gesher_posix);
//   * DeliverAfterInterrupt runs what is still deliverable and says whether a
//     handler ran during the wait (and whether one lacked SA_RESTART), told
//     from the thread's handler counts because the nudge usually delivers the
//     handler before the interrupted wait returns;
//   * sleeps that end when a handler runs, with the instant observed.
//
// InstallSignalHook has no work to do: on Windows it routes other processes'
// signals into the shim, while gesher_posix's own host handlers receive them
// here (SignalsAuthoritative, signal_bionic_darwin.cc, is always true).

#include "../shim_internal.h"

#include <gesher/bionic_shim.h>
#include <gesher/clocks.h>
#include <gesher/signal_delivery.h>

#include <errno.h>
#include <stdint.h>
#include <time.h>

#include <algorithm>

namespace gesher::bionic {
namespace {

// A wait on the BOOTTIME clock is cut into slices this long: nanosleep counts
// awake time only, so after the machine slept the deadline is rechecked.
constexpr int64_t kBoottimeSliceNs = 1000000000;

// Sleeps up to `ns` nanoseconds; true when the host ended it early (EINTR).
bool HostSleep(int64_t ns) {
  struct timespec request;
  request.tv_sec = static_cast<time_t>(ns / 1000000000);
  request.tv_nsec = static_cast<long>(ns % 1000000000);
  // gesher_posix's nanosleep also delivers the signals pending at that point.
  return ::nanosleep(&request, nullptr) != 0 && errno == EINTR;
}

struct HandlerCounts {
  uint64_t ran = 0, without_restart = 0;
  static HandlerCounts Now() {
    HandlerCounts counts;
    gesher::SignalHandlerCounts(&counts.ran, &counts.without_restart);
    return counts;
  }
};

// Sleeps until `deadline` (on `now`'s clock), or until a signal handler runs on
// this thread. Returns true if one did, after `observe` has recorded the wake.
// An EINTR whose signal ran no handler (ignored, or blocked by the time it was
// looked at) does not end the sleep, as on Linux.
template <typename Now>
bool SleepUntil(int64_t deadline, Now now, int64_t slice_ns, void (*observe)(void*),
                void* context) {
  const HandlerCounts before = HandlerCounts::Now();
  // A signal already pending is delivered first, and a handler it runs
  // interrupts the sleep that would have followed.
  gesher::DeliverPendingSignals();
  for (;;) {
    if (HandlerCounts::Now().ran != before.ran) {
      if (observe != nullptr) observe(context);
      return true;
    }
    const int64_t left = deadline - now();
    if (left <= 0) return false;
    const bool interrupted = HostSleep(std::min(left, slice_ns));
    if (interrupted) gesher::DeliverPendingSignals();
  }
}

// What DeliverAfterInterrupt compares against: the thread's handler counts at
// its last attach (or last delivery).
thread_local HandlerCounts t_counts_at_attach;

}  // namespace

void InstallSignalHook(bool /*authoritative*/) {}

::gesher_futex_interrupt* AttachSignalInterrupt() {
  t_counts_at_attach = HandlerCounts::Now();
  return gesher::AttachThreadFutexInterrupt();
}

void DetachSignalInterrupt() { gesher::DetachThreadFutexInterrupt(); }

int DeliverAfterInterrupt() {
  gesher::DeliverPendingSignals();
  const HandlerCounts after = HandlerCounts::Now();
  const HandlerCounts before = t_counts_at_attach;
  t_counts_at_attach = after;
  if (after.ran == before.ran) return kNoHandler;
  return after.without_restart != before.without_restart ? kHandlersWithoutRestart
                                                         : kHandlersRestart;
}

void DeliverPendingSignals() { gesher::DeliverPendingSignals(); }

bool InterruptibleSleepObserved(uint32_t ms, void (*observe)(void*), void* context, int* error) {
  if (error != nullptr) *error = 0;
  const int64_t deadline = gesher::MonotonicNanos() + static_cast<int64_t>(ms) * 1000000;
  return SleepUntil(deadline, [] { return gesher::MonotonicNanos(); },
                    static_cast<int64_t>(ms) * 1000000 + 1, observe, context);
}

int InterruptibleBoottimeSleepObserved(int64_t deadline, void (*observe)(void*), void* context) {
  // A resume from sleep needs no notification here: the slices recheck the
  // BOOTTIME clock, which counts the time the machine slept.
  return SleepUntil(deadline, [] { return gesher::BoottimeNanos(); }, kBoottimeSliceNs, observe,
                    context)
             ? EINTR
             : 0;
}

}  // namespace gesher::bionic
