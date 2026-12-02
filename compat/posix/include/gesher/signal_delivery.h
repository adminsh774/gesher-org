// gesher: the signal layer's delivery entry points for the bionic adapter.
#pragma once

#include <signal.h>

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

}  // namespace gesher
