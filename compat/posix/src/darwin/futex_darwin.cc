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
#include <linux/futex.h>

extern "C" {
int pthread_threadid_np(pthread_t thread, uint64_t* thread_id);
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
  uint64_t tid = 0;
  pthread_threadid_np(nullptr, &tid);
  return static_cast<int32_t>(tid);
}

thread_local gesher_futex_interrupt* g_interrupt_cell = nullptr;

bool ConsumeInterrupt() {
  gesher_futex_interrupt* cell = g_interrupt_cell;
  if (cell == nullptr) return false;
  int32_t expected = 1;
  return __atomic_compare_exchange_n(&cell->requested, &expected, 0, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_RELAXED);
}

int UlockWait(volatile int* addr, int expected, const struct timespec* timeout,
              bool absolute, bool realtime) {
  if (ConsumeInterrupt()) {
    errno = EINTR;
    return -1;
  }
  if (g_interrupt_cell != nullptr) g_interrupt_cell->address = addr;
  int64_t remaining_us;
  if (timeout == nullptr) {
    remaining_us = -1;
  } else if (absolute) {
    struct timespec now;
    clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now);
    int64_t deadline_ns = timeout->tv_sec * 1000000000LL + timeout->tv_nsec;
    int64_t now_ns = now.tv_sec * 1000000000LL + now.tv_nsec;
    remaining_us = (deadline_ns - now_ns) / 1000;
    if (remaining_us < 0) remaining_us = 0;
  } else {
    remaining_us = (timeout->tv_sec * 1000000000LL + timeout->tv_nsec) / 1000;
  }
  while (true) {
    if (*addr != expected) {
      errno = EAGAIN;
      return -1;
    }
    uint32_t wait_us;
    if (remaining_us < 0) {
      wait_us = 3600000000u;  // ~1h chunks; re-looped for infinite waits
    } else if (remaining_us > 3600000000LL) {
      wait_us = 3600000000u;
    } else {
      wait_us = static_cast<uint32_t>(remaining_us);
    }
    int result = __ulock_wait(kUlCompareAndWait | kUlNoErrno, const_cast<int*>(addr),
                              static_cast<uint64_t>(static_cast<uint32_t>(expected)), wait_us);
    if (result == 0) return 0;
    int error = -result;
    if (error == ETIMEDOUT) {
      if (remaining_us < 0) continue;
      if (remaining_us > 3600000000LL) {
        remaining_us -= 3600000000LL;
        continue;
      }
      errno = ETIMEDOUT;
      return -1;
    }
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

int QueueWait(volatile int* addr, int expected, uint32_t bitset, const struct timespec* timeout,
              bool realtime) {
  auto queue = QueueFor(addr, true);
  QueueWaiter waiter;
  waiter.bitset = bitset;
  std::unique_lock<std::mutex> lock(queue->mutex);
  if (*addr != expected) {
    errno = EAGAIN;
    return -1;
  }
  queue->waiters.push_back(&waiter);
  int result = 0;
  if (timeout == nullptr) {
    waiter.cv.wait(lock, [&] { return waiter.woken; });
  } else {
    auto deadline = std::chrono::steady_clock::now();
    if (realtime) {
      struct timespec now;
      clock_gettime(CLOCK_REALTIME, &now);
      int64_t remaining_ns = (timeout->tv_sec * 1000000000LL + timeout->tv_nsec) -
                             (now.tv_sec * 1000000000LL + now.tv_nsec);
      deadline += std::chrono::nanoseconds(remaining_ns);
    } else {
      deadline = std::chrono::steady_clock::time_point(
          std::chrono::nanoseconds(timeout->tv_sec * 1000000000LL + timeout->tv_nsec));
    }
    if (!waiter.cv.wait_until(lock, deadline, [&] { return waiter.woken; })) {
      result = -1;
      errno = ETIMEDOUT;
    }
  }
  auto& waiters = queue->waiters;
  waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
  return result;
}

int PiLock(volatile int* addr, const struct timespec* timeout, bool try_only) {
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
  queue->waiters.push_back(&waiter);
  int result = 0;
  if (timeout == nullptr) {
    waiter.cv.wait(lock, [&] { return waiter.woken; });
  } else {
    auto deadline = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(timeout->tv_sec * 1000000000LL + timeout->tv_nsec));
    if (!waiter.cv.wait_until(lock, deadline, [&] { return waiter.woken; })) {
      result = -1;
      errno = ETIMEDOUT;
    }
  }
  auto& waiters = queue->waiters;
  waiters.erase(std::remove(waiters.begin(), waiters.end(), &waiter), waiters.end());
  return result;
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
      return PiLock(addr, timeout, false);
    case FUTEX_TRYLOCK_PI:
      return PiLock(addr, nullptr, true);
    case FUTEX_UNLOCK_PI:
      return PiUnlock(addr);
    case FUTEX_WAIT_REQUEUE_PI:
    case FUTEX_CMP_REQUEUE_PI: {
      // Wait on addr, then take the PI lock at addr2 (requeue approximated
      // by waking; the waiter then contends for addr2's PI lock).
      if (command == FUTEX_CMP_REQUEUE_PI && *addr != val3) {
        errno = EAGAIN;
        return -1;
      }
      int wait_result = UlockWait(addr, val, timeout, true, realtime);
      if (wait_result < 0) return wait_result;
      return PiLock(addr2, timeout, false);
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
  gesher::g_interrupt_cell = cell;
  if (cell != nullptr) cell->address = nullptr;
}

extern "C" void gesher_futex_interrupt_request(gesher_futex_interrupt* cell) {
  if (cell == nullptr) return;
  __atomic_store_n(&cell->requested, 1, __ATOMIC_RELEASE);
  const volatile void* address = cell->address;
  if (address != nullptr) {
    __ulock_wake(gesher::kUlCompareAndWait | gesher::kUlNoErrno,
                 const_cast<void*>(address), 0);
    gesher::QueueWake(
        const_cast<volatile int*>(static_cast<const volatile int*>(address)), 1,
        0xFFFFFFFF);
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
