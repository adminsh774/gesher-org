// gesher: the signal layer's delivery entry points for the bionic adapter.
#pragma once

#include <signal.h>

#if defined(__APPLE__)
#include <stdint.h>

#include <gesher/futex_interrupt.h>
#endif

namespace gesher {

// Delivers this thread's pending signals (handlers run before returning).
void DeliverPendingSignals();

struct PendingSignal {
  int signo = 0;
  siginfo_t info{};
};

// Queues a process-directed signal with its siginfo (sigqueue's value
// rides in info). Returns 0, or -1 with errno set.
int EnqueueProcess(const PendingSignal& pending);

#if defined(__APPLE__)
// What the bionic shim's blocking waits need to be interruptible by a signal
// directed at the waiting thread (compat/bionic/darwin/signal_interrupt_darwin.cc).
//
// The guest handlers this thread has run so far, and how many of those lacked
// SA_RESTART. Delivery runs in a host nudge handler too, so a wait that a
// signal ended has usually had its handler run already: the wait compares the
// counts from before it began.
void SignalHandlerCounts(uint64_t* ran, uint64_t* without_restart);

// The calling thread's futex waits through ::syscall(SYS_futex) end with EINTR
// when a signal is directed at it (gesher/futex_interrupt.h). Attach returns
// the thread's cell; Detach undoes it.
gesher_futex_interrupt* AttachThreadFutexInterrupt();
void DetachThreadFutexInterrupt();
#endif

}  // namespace gesher
