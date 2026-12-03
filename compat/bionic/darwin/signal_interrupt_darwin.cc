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
#include <vector>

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

// The attach brackets nest: a guest handler runs on the waiting thread,
// inside the bracket (signal_darwin.cc's NudgeHandler delivers
// synchronously), and a handler that blocks re-attaches. A single baseline
// and a real detach per bracket would let the inner bracket overwrite the
// outer baseline and unhook the outer wait (ConsumeInterrupt reads the
// hooked cell fresh, so after an inner detach the outer wait could no
// longer be interrupted). The brackets therefore form a per-thread stack:
// only the outermost attach hooks the cell and only the outermost detach
// unhooks it; every attach pushes the handler counts as its baseline and
// DeliverAfterInterrupt pops the top one. RestartRecordLockWait's
// detach -> deliver -> attach cycle is a balanced pop/push, so the
// re-attach re-baselines after the delivery consumed the old baseline.
// Noted limit, the same class a single baseline had: a handler that
// longjmps out of a nested wait skips its detach and leaves the depth
// elevated; there is no cheap mitigation.
thread_local int t_attach_depth = 0;
thread_local std::vector<HandlerCounts> t_baselines;
thread_local ::gesher_futex_interrupt* t_cell = nullptr;

}  // namespace

void InstallSignalHook(bool /*authoritative*/) {}

::gesher_futex_interrupt* AttachSignalInterrupt() {
  const HandlerCounts baseline = HandlerCounts::Now();
  if (t_attach_depth == 0) t_cell = gesher::AttachThreadFutexInterrupt();
  ++t_attach_depth;
  t_baselines.push_back(baseline);
  return t_cell;
}

void DetachSignalInterrupt() {
  if (t_attach_depth > 0) --t_attach_depth;
  if (t_attach_depth == 0) {
    gesher::DetachThreadFutexInterrupt();
    t_cell = nullptr;
  }
}

int DeliverAfterInterrupt() {
  // Pop before delivering: a handler run by the delivery may itself attach
  // and deliver, and its bracket must not be mistaken for this one.
  const bool have_baseline = !t_baselines.empty();
  const HandlerCounts before = have_baseline ? t_baselines.back() : HandlerCounts{};
  if (have_baseline) t_baselines.pop_back();
  gesher::DeliverPendingSignals();
  if (!have_baseline) return kNoHandler;
  const HandlerCounts after = HandlerCounts::Now();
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
