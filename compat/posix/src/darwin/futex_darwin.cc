// gesher-base: futex on Darwin. Plain WAIT/WAKE go through the kernel's
// ulock (UL_COMPARE_AND_WAIT), which is process-shared capable and does
// the value compare atomically. Bitset waits and priority-inheritance
// futexes use a local wait queue; plain wakes also drain matching queue
// waiters (a plain wait is a bitset wait with all bits set). Requeue is
// wake-and-recontend: waiters woken from the source re-check the word and
// wait on the target themselves, which is correct, if less quiet.
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <pthread.h>
#include <vector>

#include "../internal.h"

#include <gesher/futex_interrupt.h>
#include <gesher/robust_futex.h>
#include <linux/futex.h>

extern "C" {
int __ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us);
int __ulock_wake(uint32_t operation, void* addr, uint64_t wake_value);
}

namespace gesher {
namespace {

constexpr uint32_t kUlCompareAndWait = 1;
constexpr uint32_t kUlWakeAll = 0x00000100;
constexpr uint32_t kUlNoErrno = 0x01000000;

struct QueueWaiter {
  std::condition_variable cv;
  uint32_t bitset = 0xFFFFFFFF;
  bool woken = false;
  // Set (under the queue mutex) by gesher_futex_interrupt_request through
  // the cell registry: this wait ends with EINTR.
  bool interrupted = false;
  bool pi = false;
  int32_t tid = 0;
};

struct AddressQueue {
  std::mutex mutex;
  std::vector<QueueWaiter*> waiters;
  // PI state
  int32_t pi_owner = 0;
};

std::mutex g_queues_mutex;
std::map<const volatile void*, std::shared_ptr<AddressQueue>> g_queues;

std::shared_ptr<AddressQueue> QueueFor(const volatile void* addr, bool create) {
  std::lock_guard<std::mutex> lock(g_queues_mutex);
  auto it = g_queues.find(addr);
  if (it != g_queues.end()) return it->second;
  if (!create) return nullptr;
  auto queue = std::make_shared<AddressQueue>();
  g_queues[addr] = queue;
  return queue;
}

int32_t CurrentTid() {
  // The PI futex word and the robust registry carry Linux tids: the
  // guest compares the word's owner field against its gettid(), which
  // is LinuxTid() (signal_darwin.cc AssignLinuxTid: the pid for the
  // main thread, pid+1, pid+2, ... after). The raw pthread_threadid_np
  // value must never be truncated into the word: low 32 bits above
  // FUTEX_TID_MASK make every masked owner compare miss (unlocks
  // EPERM, waiters time out), and low bits that collide across
  // threads make waiters see EDEADLK or an unowned word and never
  // publish their wait.
  return static_cast<int32_t>(LinuxTid());
}

thread_local gesher_futex_interrupt* g_interrupt_cell = nullptr;

bool ConsumeInterrupt() {
  gesher_futex_interrupt* cell = g_interrupt_cell;
  if (cell == nullptr) return false;
  int32_t expected = 1;
  return __atomic_compare_exchange_n(&cell->requested, &expected, 0, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED);
}

// The interrupt registry (gesher/futex_interrupt.h): a waiting thread
// publishes its current wait in its cell under the cell lock, and
// gesher_futex_interrupt_request wakes exactly that wait. A queue wait
// publishes its QueueWaiter and word; an ulock wait publishes only the word
// (the kernel wakes it). Publication and request are serialized by the cell
// lock, and the waiter rechecks ConsumeInterrupt after publishing, so a
// request racing registration is either delivered to the published wait or
// seen by the recheck — never lost.
void PublishQueueWait(gesher_futex_interrupt* cell, QueueWaiter* waiter, volatile int* addr) {
  pthread_mutex_lock(&cell->lock);
  cell->waiter = waiter;
  cell->address = addr;
  pthread_mutex_unlock(&cell->lock);
}

void PublishUlockWait(gesher_futex_interrupt* cell, volatile int* addr) {
  pthread_mutex_lock(&cell->lock);
  cell->waiter = nullptr;
  cell->address = addr;
  pthread_mutex_unlock(&cell->lock);
}

void UnpublishWait(gesher_futex_interrupt* cell) {
  pthread_mutex_lock(&cell->lock);
  cell->waiter = nullptr;
  cell->address = nullptr;
  pthread_mutex_unlock(&cell->lock);
}

int64_t MonotonicNowNs() {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return now.tv_sec * 1000000000LL + now.tv_nsec;
}

// An absolute deadline in `clock`'s domain, as a steady_clock deadline.
// The conversion goes through the remaining interval: the epochs of
// CLOCK_MONOTONIC / CLOCK_REALTIME and steady_clock are unrelated (on
// macOS they differ by the machine's cumulative sleep time), so an
// absolute nanosecond count must never be reinterpreted as a
// steady_clock time point — on a runner that has slept, that puts the
// deadline in the past and the wait returns ETIMEDOUT at once, before
// any directed interrupt can find the published waiter.
std::chrono::steady_clock::time_point SteadyDeadline(const struct timespec* timeout,
                                                     clockid_t clock) {
  struct timespec now;
  clock_gettime(clock, &now);
  int64_t remaining_ns = (timeout->tv_sec * 1000000000LL + timeout->tv_nsec) -
                         (now.tv_sec * 1000000000LL + now.tv_nsec);
  return std::chrono::steady_clock::now() + std::chrono::nanoseconds(remaining_ns);
}

int UlockWait(volatile int* addr, int expected, const struct timespec* timeout,
              bool absolute, bool realtime) {
  gesher_futex_interrupt* cell = g_interrupt_cell;
  // Value check first: a changed word returns EAGAIN even with an
  // interrupt pending, as in the kernel.
  if (*addr != expected) {
    errno = EAGAIN;
    return -1;
  }
  if (ConsumeInterrupt()) {
    errno = EINTR;
    return -1;
  }
  // One monotonic deadline for the whole wait; an absolute deadline in
  // another clock is converted once, through the clocks' current delta.
  int64_t deadline_ns = -1;
  if (timeout != nullptr) {
    int64_t timeout_ns = timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
    if (absolute) {
      struct timespec source_now;
      clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &source_now);
      int64_t source_ns = source_now.tv_sec * 1000000000LL + source_now.tv_nsec;
      deadline_ns = timeout_ns + (MonotonicNowNs() - source_ns);
    } else {
      deadline_ns = MonotonicNowNs() + timeout_ns;
    }
  }
  if (cell != nullptr) PublishUlockWait(cell, addr);
  // The published word is cleared on every return, so a later request can
  // never wake this (finished) wait's address.
  struct UnpublishGuard {
    gesher_futex_interrupt* cell;
    ~UnpublishGuard() {
      if (cell != nullptr) UnpublishWait(cell);
    }
  } guard{cell};
  while (true) {
    if (*addr != expected) {
      errno = EAGAIN;
      return -1;
    }
    // Post-publication recheck: a request that raced the address-set is
    // seen here, before blocking, instead of sleeping with a pending
    // interrupt.
    if (ConsumeInterrupt()) {
      errno = EINTR;
      return -1;
    }
    uint32_t wait_us;
    if (deadline_ns < 0) {
      wait_us = 3600000000u;  // ~1h chunks; re-looped for infinite waits
    } else {
      int64_t remaining_ns = deadline_ns - MonotonicNowNs();
      if (remaining_ns <= 0) {
        errno = ETIMEDOUT;
        return -1;
      }
      int64_t remaining_us = remaining_ns / 1000;
      if (remaining_us == 0) remaining_us = 1;
      wait_us = remaining_us > 3600000000LL ? 3600000000u
                                            : static_cast<uint32_t>(remaining_us);
    }
    int result = __ulock_wait(kUlCompareAndWait | kUlNoErrno, const_cast<int*>(addr),
                              static_cast<uint64_t>(static_cast<uint32_t>(expected)), wait_us);
    if (result == 0) {
      // __ulock_wait reports no wake cause. An interrupt wake leaves the
      // word unchanged, and so does a legal FUTEX_WAKE without a store —
      // re-waiting on an unchanged word would lose that wakeup forever.
      // Consume first: a consumed interrupt is EINTR; anything else is a
      // genuine wake (a spurious 0 is always legal for futex waiters,
      // which re-check the word).
      if (ConsumeInterrupt()) {
        errno = EINTR;
        return -1;
      }
      return 0;
    }
    int error = -result;
    if (error == ETIMEDOUT) continue;  // the deadline check above decides
    if (error == EINTR) {
      ConsumeInterrupt();
      errno = EINTR;
      return -1;
    }
    if (ConsumeInterrupt()) {
      errno = EINTR;
      return -1;
    }
    if (error == EAGAIN) {
      errno = EAGAIN;
      return -1;
    }
    errno = ErrnoFromHost(error);
    return -1;
  }
}

int UlockWake(volatile int* addr, int count) {
  int woken = 0;
  if (count == INT_MAX) {
    int result = __ulock_wake(kUlCompareAndWait | kUlWakeAll | kUlNoErrno, const_cast<int*>(addr), 0);
    return result == 0 ? 1 : 0;  // count unknown with WAKE_ALL; report at least one
  }
  for (int i = 0; i < count; ++i) {
    int result = __ulock_wake(kUlCompareAndWait | kUlNoErrno, const_cast<int*>(addr), 0);
    if (result != 0) break;
    ++woken;
  }
  return woken;
}

int QueueWake(volatile int* addr, int count, uint32_t bitset) {
  auto queue = QueueFor(addr, false);
  if (queue == nullptr) return 0;
  std::lock_guard<std::mutex> lock(queue->mutex);
  int woken = 0;
  for (QueueWaiter* waiter : queue->waiters) {
    if (woken >= count) break;
    if (waiter->pi) continue;
    if ((waiter->bitset & bitset) == 0) continue;
    waiter->woken = true;
    waiter->cv.notify_one();
    ++woken;
  }
  return woken;
}

// Wakes the one queue waiter a cell registry entry names. The pointer is
// only compared, never dereferenced, until it is found in the queue under
// the queue mutex — a waiter that already exited has erased itself there,
// so a request racing the exit finds nothing and touches nothing. PI
// waiters are included: this is the only path that may wake them for a
// signal (QueueWake keeps skipping them).
int QueueWakeInterrupt(const volatile void* addr, void* waiter_ptr) {
  auto queue = QueueFor(addr, false);
  if (queue == nullptr) return 0;
  std::lock_guard<std::mutex> lock(queue->mutex);
  for (QueueWaiter* waiter : queue->waiters) {
    if (static_cast<void*>(waiter) != waiter_ptr) continue;
    waiter->interrupted = true;
    waiter->cv.notify_one();
    return 1;
  }
  return 0;
}

int QueueWait(volatile int* addr, int expected, uint32_t bitset, const struct timespec* timeout,
              bool realtime) {
  auto queue = QueueFor(addr, true);
  QueueWaiter waiter;
  waiter.bitset = bitset;
  gesher_futex_interrupt* cell = g_interrupt_cell;
  std::unique_lock<std::mutex> lock(queue->mutex);
  // Value check first: EAGAIN outranks a pending interrupt, as in the kernel.
  if (*addr != expected) {
    errno = EAGAIN;
    return -1;
  }
  std::fprintf(stderr, "diag: QueueWait entry cell=%p requested=%d\n", (void*)cell, cell ? (int)cell->requested : -1);
  if (ConsumeInterrupt()) {
    errno = EINTR;
    return -1;
  }
  std::fprintf(stderr, "diag: QueueWait no entry-consume, registering\n");
  queue->waiters.push_back(&waiter);
  if (cell != nullptr) PublishQueueWait(cell, &waiter, addr);
  // Registration recheck, word first (as at entry): a store that landed
  // after the entry value check but before this waiter was listed must
  // not sleep until timeout, and EAGAIN outranks a pending interrupt
  // here exactly as at entry. A request that found no published waiter
  // set `requested` before releasing the cell lock, so the consume
  // recheck below sees it.
  if (*addr != expected) {
    if (cell != nullptr) UnpublishWait(cell);
    auto& waiters = queue->waiters;
    waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
    errno = EAGAIN;
    return -1;
  }
  if (cell != nullptr && ConsumeInterrupt()) {
    UnpublishWait(cell);
    auto& waiters = queue->waiters;
    waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
    errno = EINTR;
    return -1;
  }
  std::fprintf(stderr, "diag: QueueWait blocking\n");
  auto ready = [&] { return waiter.woken || waiter.interrupted; };
  int result = 0;
  if (timeout == nullptr) {
    waiter.cv.wait(lock, ready);
  } else {
    // WAIT_BITSET deadlines are absolute, on CLOCK_REALTIME when the
    // realtime flag is set and on CLOCK_MONOTONIC otherwise; convert
    // through the remaining interval (see SteadyDeadline).
    auto deadline = SteadyDeadline(timeout, realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC);
    if (!waiter.cv.wait_until(lock, deadline, ready)) {
      result = -1;
      errno = ETIMEDOUT;
    }
  }
  auto& waiters = queue->waiters;
  waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
  if (cell != nullptr) UnpublishWait(cell);
  // An interrupt delivered to this wait, or one that raced its wake or
  // timeout, ends it with EINTR. ConsumeInterrupt runs unconditionally:
  // it clears `requested` so the next wait is not poisoned by a signal
  // already handled.
  bool consumed = ConsumeInterrupt();
  if (waiter.interrupted || consumed) {
    errno = EINTR;
    return -1;
  }
  return result;
}

// A PI waiter leaving without the lock clears FUTEX_WAITERS when no PI
// waiter remains; the owner still holds the lock, so the word goes from
// owner|FUTEX_WAITERS back to owner. Caller holds the queue mutex and has
// already erased its waiter.
void ClearWaitersBitIfNoPiWaiters(const std::shared_ptr<AddressQueue>& queue, volatile int* addr) {
  for (QueueWaiter* waiter : queue->waiters) {
    if (waiter->pi) return;
  }
  *addr &= ~FUTEX_WAITERS;
}

// `timeout` is an absolute deadline in `timeout_clock`'s domain:
// FUTEX_LOCK_PI's is on CLOCK_REALTIME, FUTEX_LOCK_PI2's on
// CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME selects that clock, and
// a requeue-PI deadline keeps the wait phase's clock. Bionic's PI
// timedlock passes exactly such a deadline (LOCK_PI2, monotonic), so
// the deadline must be honoured as absolute — a relative reading
// would stretch a timed lock to the machine's uptime and it would
// never report ETIMEDOUT.
int PiLock(volatile int* addr, const struct timespec* timeout, clockid_t timeout_clock,
           bool try_only) {
  int32_t tid = CurrentTid();
  auto queue = QueueFor(addr, true);
  std::unique_lock<std::mutex> lock(queue->mutex);
  int current = *addr;
  if ((current & FUTEX_TID_MASK) == tid) {
    errno = EDEADLK;
    return -1;
  }
  if (current == 0) {
    *addr = tid;
    queue->pi_owner = tid;
    return 0;
  }
  if (try_only) {
    errno = EBUSY;
    return -1;
  }
  *addr = current | FUTEX_WAITERS;
  QueueWaiter waiter;
  waiter.pi = true;
  waiter.tid = tid;
  gesher_futex_interrupt* cell = g_interrupt_cell;
  queue->waiters.push_back(&waiter);
  // The wait is decided only now: the EDEADLK, acquire and EBUSY exits
  // above do not consume an interrupt. Publish, then recheck, as in
  // QueueWait.
  if (cell != nullptr) {
    PublishQueueWait(cell, &waiter, addr);
    if (ConsumeInterrupt()) {
      UnpublishWait(cell);
      auto& waiters = queue->waiters;
      waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
      ClearWaitersBitIfNoPiWaiters(queue, addr);
      errno = EINTR;
      return -1;
    }
  }
  std::fprintf(stderr, "diag: QueueWait blocking\n");
  auto ready = [&] { return waiter.woken || waiter.interrupted; };
  if (timeout == nullptr) {
    waiter.cv.wait(lock, ready);
  } else {
    waiter.cv.wait_until(lock, SteadyDeadline(timeout, timeout_clock), ready);
  }
  auto& waiters = queue->waiters;
  waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
  if (cell != nullptr) UnpublishWait(cell);
  if (waiter.woken) {
    // PiUnlock transferred ownership to this thread. Ownership beats the
    // interrupt: return holding the lock. Consume the interrupt flag
    // here: the shim calls DeliverAfterInterrupt() after every futex
    // return, including this successful one, so a pending directed
    // signal is delivered at this boundary — the flag's record of it
    // must not outlive the delivery. Left set, it would poison the
    // next wait with a spurious EINTR for a signal already delivered.
    ConsumeInterrupt();
    return 0;
  }
  ClearWaitersBitIfNoPiWaiters(queue, addr);
  bool consumed = ConsumeInterrupt();
  if (waiter.interrupted || consumed) {
    errno = EINTR;
    return -1;
  }
  // Not woken, not interrupted: the deadline passed.
  errno = ETIMEDOUT;
  return -1;
}

int PiUnlock(volatile int* addr) {
  int32_t tid = CurrentTid();
  auto queue = QueueFor(addr, false);
  int current = *addr;
  if ((current & FUTEX_TID_MASK) != tid) {
    errno = EPERM;
    return -1;
  }
  if (queue == nullptr) {
    *addr = 0;
    return 0;
  }
  std::lock_guard<std::mutex> lock(queue->mutex);
  QueueWaiter* next = nullptr;
  for (QueueWaiter* waiter : queue->waiters) {
    if (waiter->pi) {
      next = waiter;
      break;
    }
  }
  if (next == nullptr) {
    *addr = 0;
    queue->pi_owner = 0;
    return 0;
  }
  *addr = next->tid | FUTEX_WAITERS;
  queue->pi_owner = next->tid;
  next->woken = true;
  next->cv.notify_one();
  return 0;
}

}  // namespace

int Futex(volatile int* addr, int op, int val, const struct timespec* timeout,
          volatile int* addr2, int val3) {
  int command = op & FUTEX_CMD_MASK;
  bool realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
  switch (command) {
    case FUTEX_WAIT: {
      if (*addr != val) {
        errno = EAGAIN;
        return -1;
      }
      return UlockWait(addr, val, timeout, false, realtime);
    }
    case FUTEX_WAIT_BITSET: {
      if (val3 == 0) {
        errno = EINVAL;
        return -1;
      }
      if (*addr != val) {
        errno = EAGAIN;
        return -1;
      }
      if (static_cast<uint32_t>(val3) == 0xFFFFFFFFu) {
        return UlockWait(addr, val, timeout, true, realtime);
      }
      return QueueWait(addr, val, static_cast<uint32_t>(val3), timeout, realtime);
    }
    case FUTEX_WAKE: {
      int woken = UlockWake(addr, val);
      woken += QueueWake(addr, val == INT_MAX ? INT_MAX : val - woken, 0xFFFFFFFFu);
      return woken;
    }
    case FUTEX_WAKE_BITSET: {
      if (val3 == 0) {
        errno = EINVAL;
        return -1;
      }
      int woken = UlockWake(addr, val);  // plain waiters match every bitset
      woken += QueueWake(addr, val == INT_MAX ? INT_MAX : val - woken,
                         static_cast<uint32_t>(val3));
      return woken;
    }
    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
      if (command == FUTEX_CMP_REQUEUE && *addr != val3) {
        errno = EAGAIN;
        return -1;
      }
      int wake_count = val;
      int requeue_count = timeout != nullptr
                              ? static_cast<int>(reinterpret_cast<intptr_t>(timeout))
                              : 0;
      int woken = UlockWake(addr, wake_count);
      woken += QueueWake(addr, wake_count - woken, 0xFFFFFFFFu);
      // Requeue approximated by waking the rest; they re-wait on addr2.
      int extra = UlockWake(addr, requeue_count == INT_MAX ? INT_MAX : requeue_count);
      extra += QueueWake(addr, requeue_count == INT_MAX ? INT_MAX : requeue_count - extra,
                         0xFFFFFFFFu);
      return woken + extra;
    }
    case FUTEX_WAKE_OP: {
      int op_code = (val3 >> 28) & 0xF;
      int cmp = (val3 >> 24) & 0xF;
      int oparg = (val3 >> 12) & 0xFFF;
      int cmparg = val3 & 0xFFF;
      if (op_code & FUTEX_OP_OPARG_SHIFT) oparg = 1 << oparg;
      int old_value = *addr2;
      int new_value = old_value;
      switch (op_code & 0x7) {
        case FUTEX_OP_SET: new_value = oparg; break;
        case FUTEX_OP_ADD: new_value = old_value + oparg; break;
        case FUTEX_OP_OR: new_value = old_value | oparg; break;
        case FUTEX_OP_ANDN: new_value = old_value & ~oparg; break;
        case FUTEX_OP_XOR: new_value = old_value ^ oparg; break;
        default:
          errno = EINVAL;
          return -1;
      }
      *addr2 = new_value;
      int woken = UlockWake(addr, val) + QueueWake(addr, val, 0xFFFFFFFFu);
      bool condition = false;
      switch (cmp) {
        case FUTEX_OP_CMP_EQ: condition = old_value == cmparg; break;
        case FUTEX_OP_CMP_NE: condition = old_value != cmparg; break;
        case FUTEX_OP_CMP_LT: condition = old_value < cmparg; break;
        case FUTEX_OP_CMP_LE: condition = old_value <= cmparg; break;
        case FUTEX_OP_CMP_GT: condition = old_value > cmparg; break;
        case FUTEX_OP_CMP_GE: condition = old_value >= cmparg; break;
        default:
          errno = EINVAL;
          return -1;
      }
      if (condition) {
        int val2 = timeout != nullptr ? static_cast<int>(reinterpret_cast<intptr_t>(timeout)) : 0;
        woken += UlockWake(addr2, val2) + QueueWake(addr2, val2, 0xFFFFFFFFu);
      }
      return woken;
    }
    case FUTEX_LOCK_PI:
      return PiLock(addr, timeout, CLOCK_REALTIME, false);
    case FUTEX_LOCK_PI2:
      // Bionic's PI timedlock arrives here (monotonic deadline, or
      // realtime under FUTEX_CLOCK_REALTIME); without this case it
      // fell through to ENOSYS whenever the lock was contended.
      return PiLock(addr, timeout, realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, false);
    case FUTEX_TRYLOCK_PI:
      return PiLock(addr, nullptr, CLOCK_MONOTONIC, true);
    case FUTEX_UNLOCK_PI:
      return PiUnlock(addr);
    case FUTEX_CMP_REQUEUE_PI: {
      // The timeout slot is val2 (the requeue count), not a timespec —
      // dereferencing it as one crashes on the small integer a caller
      // passes (bionic's PI condvar broadcast passes val2 this way).
      // Requeue is approximated by waking, as for FUTEX_CMP_REQUEUE:
      // each woken FUTEX_WAIT_REQUEUE_PI waiter proceeds to PiLock(addr2)
      // itself, so the broadcaster neither waits nor takes the lock.
      if (*addr != val3) {
        errno = EAGAIN;
        return -1;
      }
      int requeue_count = timeout != nullptr
                              ? static_cast<int>(reinterpret_cast<intptr_t>(timeout))
                              : 0;
      if (val < 0 || requeue_count < 0) {
        errno = EINVAL;
        return -1;
      }
      int woken = UlockWake(addr, val);
      woken += QueueWake(addr, val == INT_MAX ? INT_MAX : val - woken, 0xFFFFFFFFu);
      int extra = UlockWake(addr, requeue_count == INT_MAX ? INT_MAX : requeue_count);
      extra += QueueWake(addr, requeue_count == INT_MAX ? INT_MAX : requeue_count - extra,
                         0xFFFFFFFFu);
      return woken + extra;
    }
    case FUTEX_WAIT_REQUEUE_PI: {
      // Wait on addr, then take the PI lock at addr2.
      int wait_result = UlockWait(addr, val, timeout, true, realtime);
      if (wait_result < 0) return wait_result;
      // The PI phase keeps the wait phase's absolute deadline and clock.
      return PiLock(addr2, timeout, realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, false);
    }
    default:
      errno = ENOSYS;
      return -1;
  }
}

// ------------------------------------------------------------ robust lists

namespace {

struct RobustListHead {
  void* list = nullptr;
  long futex_offset = 0;
  void* list_op_pending = nullptr;
};

thread_local RobustListHead g_robust_head;
thread_local bool g_robust_registered = false;

// Every registered head, by owner tid, so process-exit and exec walks can
// reach other threads' lists.
std::mutex g_robust_registry_mutex;
std::map<int32_t, RobustListHead> g_robust_registry;

void ProcessRobustList() {
  if (!g_robust_registered || g_robust_head.list == nullptr) return;
  int32_t tid = CurrentTid();
  auto* entry = static_cast<void**>(g_robust_head.list);
  // The list is circular through the head; entries are futex addresses
  // offset by futex_offset from the list node.
  for (int guard = 0; guard < 100000; ++guard) {
    void* next = *entry;
    if (next == g_robust_head.list || next == nullptr) break;
    auto* futex_word = reinterpret_cast<volatile int*>(
        reinterpret_cast<char*>(entry) + g_robust_head.futex_offset);
    int current = *futex_word;
    if ((current & FUTEX_TID_MASK) == tid) {
      *futex_word = (current & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
      if (current & FUTEX_WAITERS) {
        // Wake one PI waiter and hand it the lock with OWNER_DIED set.
        auto queue = QueueFor(futex_word, false);
        if (queue != nullptr) {
          std::lock_guard<std::mutex> lock(queue->mutex);
          for (QueueWaiter* waiter : queue->waiters) {
            if (waiter->pi) {
              *futex_word = waiter->tid | FUTEX_WAITERS | FUTEX_OWNER_DIED;
              waiter->woken = true;
              waiter->cv.notify_one();
              break;
            }
          }
        }
      }
    }
    entry = static_cast<void**>(next);
  }
}

}  // namespace

int SetRobustList(void* head, size_t length) {
  if (length != sizeof(RobustListHead)) {
    errno = EINVAL;
    return -1;
  }
  if (head == nullptr) {
    g_robust_registered = false;
    g_robust_head = RobustListHead{};
    std::lock_guard<std::mutex> lock(gesher::g_robust_registry_mutex);
    g_robust_registry.erase(CurrentTid());
    return 0;
  }
  g_robust_head = *static_cast<RobustListHead*>(head);
  g_robust_registered = true;
  std::lock_guard<std::mutex> lock(g_robust_registry_mutex);
  g_robust_registry[CurrentTid()] = g_robust_head;
  return 0;
}

int GetRobustList(int pid, void** head, size_t* length) {
  if (pid != 0 && pid != getpid()) {
    errno = EPERM;
    return -1;
  }
  *head = g_robust_registered ? &g_robust_head : nullptr;
  *length = sizeof(RobustListHead);
  return 0;
}

void OnThreadExit() { ProcessRobustList(); }

void FutexWake(const volatile void* addr, int count) {
  Futex(static_cast<volatile int*>(const_cast<void*>(addr)), FUTEX_WAKE, count, nullptr, nullptr,
        0);
}

}  // namespace gesher

namespace gesher {
void FutexForkLock() { g_queues_mutex.lock(); }
void FutexForkUnlock() { g_queues_mutex.unlock(); }
// The child has one thread and no robust list; waiters belonged to
// threads the child does not have.
void FutexAfterFork() {
  g_queues.clear();
  g_robust_head = RobustListHead{};
  g_robust_registered = false;
}
}  // namespace gesher

// --- gesher/futex_interrupt.h + gesher/robust_futex.h (Darwin) ----------------

extern "C" void gesher_futex_interrupt_attach(gesher_futex_interrupt* cell) {
  // Serialized with gesher_futex_interrupt_request under the cell lock:
  // a request that lands in the detach window sets `requested` on the
  // unhooked cell, and the next attach clears it here instead of letting
  // it poison the next wait as a spurious EINTR.
  gesher_futex_interrupt* old = gesher::g_interrupt_cell;
  if (old != nullptr && old != cell) {
    pthread_mutex_lock(&old->lock);
    old->waiter = nullptr;
    old->address = nullptr;
    pthread_mutex_unlock(&old->lock);
  }
  if (cell != nullptr) {
    pthread_mutex_lock(&cell->lock);
    __atomic_store_n(&cell->requested, 0, __ATOMIC_RELEASE);
    cell->waiter = nullptr;
    cell->address = nullptr;
    pthread_mutex_unlock(&cell->lock);
  }
  gesher::g_interrupt_cell = cell;
}

extern "C" void gesher_futex_interrupt_request(gesher_futex_interrupt* cell) {
  if (cell == nullptr) return;
  void* waiter;
  const volatile void* address;
  pthread_mutex_lock(&cell->lock);
  __atomic_store_n(&cell->requested, 1, __ATOMIC_RELEASE);
  waiter = cell->waiter;
  address = cell->address;
  pthread_mutex_unlock(&cell->lock);
  // The wake happens after the cell lock is released: the waiting thread
  // publishes under the queue mutex then the cell lock, so holding the
  // cell lock across the queue mutex would invert the order. The wait
  // kind is recorded in the cell itself: a published waiter means a
  // queue wait (woken directly, replacing any QueueWake); an address
  // with no waiter means an ulock wait.
  if (waiter != nullptr && address != nullptr) {
    gesher::QueueWakeInterrupt(address, waiter);
  } else if (address != nullptr) {
    // Wake every ulock sleeper on the word: __ulock_wake otherwise picks
    // an arbitrary one, and the directed target could be missed. The
    // co-waiters see a spurious wake, which futex semantics allow.
    __ulock_wake(gesher::kUlCompareAndWait | gesher::kUlWakeAll | gesher::kUlNoErrno,
                 const_cast<void*>(address), 0);
  }
}

namespace gesher {

void RobustListThreadExit() { gesher::ProcessRobustList(); }

namespace {
// Walks one registered head for owner `tid` (ProcessRobustList's walk,
// parameterized for other threads' lists at process exit / exec).
void ProcessRobustHead(int32_t tid, const gesher::RobustListHead& head) {
  if (head.list == nullptr) return;
  auto* entry = static_cast<void**>(head.list);
  for (int guard = 0; guard < 100000; ++guard) {
    void* next = *entry;
    if (next == head.list || next == nullptr) break;
    auto* futex_word =
        reinterpret_cast<volatile int*>(reinterpret_cast<char*>(entry) + head.futex_offset);
    int current = *futex_word;
    if ((current & FUTEX_TID_MASK) == tid) {
      *futex_word = (current & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
      if (current & FUTEX_WAITERS) gesher::UlockWake(futex_word, 1);
    }
    entry = static_cast<void**>(next);
  }
}

void ProcessAllRobustLists() {
  std::map<int32_t, gesher::RobustListHead> heads;
  {
    std::lock_guard<std::mutex> lock(gesher::g_robust_registry_mutex);
    heads = gesher::g_robust_registry;
  }
  for (const auto& [tid, head] : heads) ProcessRobustHead(tid, head);
}
}  // namespace

void RobustListProcessExit(uint32_t) { ProcessAllRobustLists(); }
void RobustListExecRelease() { ProcessAllRobustLists(); }
void RobustListBeforeKill(uint32_t) {
  // Another process's lists are walked by its own exit paths; a host
  // SIGKILL cannot be intercepted, as the header documents for TerminateProcess.
}

}  // namespace gesher
