// Linux syscall contracts used by AOSP. Futex queues belong to the executable
// so independently linked PE modules and guest libc share the same waiters.

#include <sys/syscall.h>
#include <gesher/clocks.h>
#include <gesher/futex_interrupt.h>
#include <sys/mman.h>

#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <windows.h>

// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#include <atomic>

namespace {
struct Bucket;
struct Waiter {
  volatile int* address;
  uint32_t mask;
  bool private_key;
  Waiter* next = nullptr;
  Waiter* previous = nullptr;
  // 0 waiting; 1 woken (FUTEX_WAKE/requeue removed it); 2 interrupted
  // (gesher_futex_interrupt_request; still queued until its owner removes it).
  std::atomic<int> ready{0};
  // Requeue can move a sleeping stack node more than once. Its owner must
  // acquire the current bucket before removing it on timeout or returning.
  std::atomic<Bucket*> bucket{nullptr};
};
static_assert(sizeof(std::atomic<int>) == sizeof(int) && std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<Bucket*>::is_always_lock_free);
struct alignas(64) Bucket {
  SRWLOCK lock = SRWLOCK_INIT;
  Waiter* first = nullptr;
  Waiter* last = nullptr;
};
Bucket g_futex_buckets[64];
Bucket& BucketFor(const volatile int* address) {
  uintptr_t key = reinterpret_cast<uintptr_t>(address) >> 2;
  return g_futex_buckets[(key ^ (key >> 7)) % 64];
}
// Both pointers name elements of the same static array. Acquiring them in
// array order prevents A->B and B->A requeues from deadlocking. Hash collisions
// and same-address requeues acquire a single lock.
class BucketLocks {
 public:
  BucketLocks(Bucket& a, Bucket& b)
      : first_(&a < &b ? &a : &b), second_(&a < &b ? &b : &a) {
    AcquireSRWLockExclusive(&first_->lock);
    if (first_ != second_) AcquireSRWLockExclusive(&second_->lock);
  }
  ~BucketLocks() {
    if (first_ != second_) ReleaseSRWLockExclusive(&second_->lock);
    ReleaseSRWLockExclusive(&first_->lock);
  }
  BucketLocks(const BucketLocks&) = delete;
  BucketLocks& operator=(const BucketLocks&) = delete;

 private:
  Bucket* first_;
  Bucket* second_;
};

Bucket* LockWaiter(Waiter* waiter) {
  for (;;) {
    Bucket* bucket = waiter->bucket.load(std::memory_order_acquire);
    AcquireSRWLockExclusive(&bucket->lock);
    if (bucket == waiter->bucket.load(std::memory_order_relaxed)) return bucket;
    // The node moved while we acquired its old bucket. Do not inspect its
    // address/links under that lock; retry with the published destination.
    ReleaseSRWLockExclusive(&bucket->lock);
  }
}
void Append(Waiter* waiter) {
  Bucket& b = BucketFor(waiter->address);
  waiter->previous = b.last; waiter->next = nullptr;
  if (b.last) b.last->next = waiter; else b.first = waiter;
  b.last = waiter;
  waiter->bucket.store(&b, std::memory_order_release);
}
void Remove(Waiter* waiter) {
  Bucket& b = BucketFor(waiter->address);
  if (waiter->previous) waiter->previous->next = waiter->next; else b.first = waiter->next;
  if (waiter->next) waiter->next->previous = waiter->previous; else b.last = waiter->previous;
}
bool Aligned(const volatile int* address) {
  return (reinterpret_cast<uintptr_t>(address) & 3) == 0;
}
struct Deadline {
  bool timed = false;
  clockid_t clock = CLOCK_MONOTONIC;
  __int128 nanoseconds = 0;
};
bool SetDeadline(const timespec* time, int command, bool realtime, Deadline* out) {
  if (!time) return true;
  if (time->tv_sec < 0 || time->tv_nsec < 0 || time->tv_nsec >= 1000000000)
    return errno = EINVAL, false;
  out->timed = true;
  out->clock = realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC;
  out->nanoseconds = static_cast<__int128>(time->tv_sec) * 1000000000 + time->tv_nsec;
  if (command == FUTEX_WAIT) {
    timespec now;
    if (gesher::AndroidClockGettime(CLOCK_MONOTONIC, &now) != 0) return false;
    out->nanoseconds += static_cast<__int128>(now.tv_sec) * 1000000000 + now.tv_nsec;
  }
  return true;
}
DWORD Remaining(const Deadline& deadline) {
  if (!deadline.timed) return INFINITE;
  timespec now;
  if (gesher::AndroidClockGettime(deadline.clock, &now) != 0) return 0;
  __int128 remaining = deadline.nanoseconds -
      (static_cast<__int128>(now.tv_sec) * 1000000000 + now.tv_nsec);
  if (remaining <= 0) return 0;
  __int128 millis = (remaining + 999999) / 1000000;
  DWORD cap = deadline.clock == CLOCK_REALTIME ? 1000 : INFINITE - 1;
  return millis > cap ? cap : static_cast<DWORD>(millis);
}
// The calling thread's attached interrupt cell (futex_interrupt.h), if any.
thread_local gesher_futex_interrupt* t_interrupt = nullptr;

// Consumes a pending interrupt request of `cell`.
bool TakeInterrupt(gesher_futex_interrupt* cell) {
  return cell != nullptr && InterlockedExchange(&cell->requested, 0) != 0;
}

long Wait(volatile int* address, int value, uint32_t mask, bool private_key,
          const Deadline& deadline) {
  gesher_futex_interrupt* cell = t_interrupt;
  if (TakeInterrupt(cell)) return errno = EINTR, -1;
  Bucket& bucket = BucketFor(address);
  AcquireSRWLockExclusive(&bucket.lock);
  if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != value) {
    ReleaseSRWLockExclusive(&bucket.lock);
    return errno = EAGAIN, -1;
  }
  // The common expected-value mismatch needs no stack waiter initialization.
  Waiter waiter{address, mask, private_key};
  Append(&waiter);
  ReleaseSRWLockExclusive(&bucket.lock);
  if (cell != nullptr) {
    // Published before the request check below: a requester that sets the
    // flag after that check finds this node and marks it interrupted.
    AcquireSRWLockExclusive(&cell->lock);
    cell->waiter = &waiter;
    ReleaseSRWLockExclusive(&cell->lock);
    if (TakeInterrupt(cell)) {
      int expected = 0;
      waiter.ready.compare_exchange_strong(expected, 2, std::memory_order_acq_rel);
    }
  }
  int result = 0, error = 0;
  for (;;) {
    DWORD millis = Remaining(deadline);
    if (waiter.ready.load(std::memory_order_acquire)) break;
    if (millis == 0) { result = -1; error = ETIMEDOUT; break; }
    int compare = 0;
    if (!WaitOnAddress(&waiter.ready, &compare, sizeof(compare), millis)) {
      DWORD last_error = GetLastError();
      if (last_error != ERROR_TIMEOUT) { result = -1; error = EIO; break; }
    }
    // Timeouts are slices (and address waits may wake spuriously). Recompute
    // against the original full-width deadline, including realtime clock steps.
  }
  if (cell != nullptr) {
    // No requester touches this stack node after it is unpublished.
    AcquireSRWLockExclusive(&cell->lock);
    cell->waiter = nullptr;
    ReleaseSRWLockExclusive(&cell->lock);
  }
  Bucket* current = LockWaiter(&waiter);
  const int state = waiter.ready.load(std::memory_order_relaxed);
  if (state == 1) {
    result = 0;  // a wake that raced with an interrupt is still consumed
  } else {
    Remove(&waiter);
    if (state == 2) { result = -1; error = EINTR; }
  }
  // Wakers signal while holding this lock, so none can access this stack node
  // after the waiting thread releases the lock and returns.
  ReleaseSRWLockExclusive(&current->lock);
  if (result != 0) errno = error;
  return result;
}
long WakeOrRequeue(volatile int* address, int command, int count, uint32_t mask,
                   bool private_key, volatile int* target, int requeue_count, int compare) {
  bool requeue = command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE;
  Bucket& source = BucketFor(address);
  BucketLocks locks(source, requeue ? BucketFor(target) : source);
  if (command == FUTEX_CMP_REQUEUE && __atomic_load_n(address, __ATOMIC_SEQ_CST) != compare) {
    return errno = EAGAIN, -1;
  }
  // Linux's non-PI wake loop can wake one waiter even for a nonpositive count.
  int wake_limit = !requeue && count <= 0 ? 1 : count;
  int woken = 0, moved = 0;
  for (Waiter* node = source.first; node;) {
    Waiter* next = node->next;
    if (node->address == address && node->private_key == private_key && (node->mask & mask)) {
      if (woken < wake_limit) {
        Remove(node);
        node->ready.store(1, std::memory_order_release);
        WakeByAddressSingle(&node->ready);
        ++woken;
      } else if (requeue && moved < requeue_count) {
        if (address != target) { Remove(node); node->address = target; Append(node); }
        ++moved;
      } else break;
    }
    node = next;
  }
  return static_cast<long>(woken) + moved;
}
long FutexOwned(volatile int* address, int op, int value, const timespec* time,
                volatile int* target, int value3) {
  int command = op & FUTEX_CMD_MASK;
  bool realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
  bool private_key = (op & FUTEX_PRIVATE_FLAG) != 0;
  bool wait = command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET;
  Deadline deadline;
  if (wait && !SetDeadline(time, command, realtime, &deadline)) return -1;
  if (realtime && command != FUTEX_WAIT_BITSET) return errno = ENOSYS, -1;
  if (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET && command != FUTEX_WAKE &&
      command != FUTEX_WAKE_BITSET && command != FUTEX_REQUEUE && command != FUTEX_CMP_REQUEUE)
    return errno = ENOSYS, -1;
  uint32_t mask = (command == FUTEX_WAIT_BITSET || command == FUTEX_WAKE_BITSET)
                      ? static_cast<uint32_t>(value3) : UINT32_MAX;
  if (mask == 0 || !Aligned(address)) return errno = EINVAL, -1;
  if (!address && (wait || !private_key || command == FUTEX_CMP_REQUEUE)) return errno = EFAULT, -1;
  if (wait) return Wait(address, value, mask, private_key, deadline);
  int requeue_count = 0;
  const bool requeue = command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE;
  if (requeue) {
    requeue_count = static_cast<int>(reinterpret_cast<intptr_t>(time));
    if (value < 0 || requeue_count < 0 || !Aligned(target)) return errno = EINVAL, -1;
    if (!target && !private_key) return errno = EFAULT, -1;
  }
  long woken = WakeOrRequeue(address, command, value, mask, private_key, target, requeue_count, value3);
  // The bionic shim's pthread objects wait on their words with WaitOnAddress
  // (compat/bionic pthread_bionic.cc), and code with its own copy of bionic's
  // mutex functions wakes them with this system call. They recheck the word.
  if (woken >= 0 && address != nullptr) {
    if (value == 1 && !requeue) {
      WakeByAddressSingle(const_cast<int*>(address));
    } else {
      WakeByAddressAll(const_cast<int*>(address));
    }
  }
  return woken;
}
using FutexOwner = long (*)(volatile int*, int, int, const timespec*, volatile int*, int);
long Futex(volatile int* address, int op, int value, const timespec* time,
           volatile int* target, int value3) {
  // Never fall back to this DLL's copy: that would partition waiters silently.
  static auto owner = reinterpret_cast<FutexOwner>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_futex_owner_v1"));
  if (!owner) return errno = ENOSYS, -1;
  return owner(address, op, value, time, target, value3);
}
}  // namespace

// Link the private anchor, not the public export: an import library can satisfy
// -u on the public name without extracting the executable's archive member.
extern "C" void gesher_futex_owner_anchor_v1() {}
extern "C" __declspec(dllexport) long gesher_futex_owner_v1(
    volatile int* address, int op, int value, const timespec* time, volatile int* target, int value3) {
  return FutexOwned(address, op, value, time, target, value3);
}

// Wakes up to `count` threads in a futex system call on `address`, of either
// key, and no WaitOnAddress waiter: the bionic shim wakes its own waiters.
extern "C" __declspec(dllexport) long gesher_futex_wake_syscall_waiters_v1(volatile int* address,
                                                                           int count) {
  if (address == nullptr || !Aligned(address) || count <= 0) return 0;
  long woken = WakeOrRequeue(address, FUTEX_WAKE, count, UINT32_MAX, true, nullptr, 0, 0);
  if (woken < count) {
    woken += WakeOrRequeue(address, FUTEX_WAKE, count - static_cast<int>(woken), UINT32_MAX,
                           false, nullptr, 0, 0);
  }
  return woken;
}

extern "C" __declspec(dllexport) void gesher_futex_interrupt_attach_v1(gesher_futex_interrupt* cell) {
  t_interrupt = cell;
}
extern "C" __declspec(dllexport) void gesher_futex_interrupt_request_v1(gesher_futex_interrupt* cell) {
  InterlockedExchange(&cell->requested, 1);
  AcquireSRWLockExclusive(&cell->lock);
  if (cell->waiter != nullptr) {
    auto* waiter = static_cast<Waiter*>(cell->waiter);
    int expected = 0;
    if (waiter->ready.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
      InterlockedExchange(&cell->requested, 0);
      WakeByAddressSingle(&waiter->ready);
    }
  }
  // A WaitOnAddress waiter (the shim's pthread waits) wakes and rechecks.
  if (cell->address != nullptr) WakeByAddressAll(const_cast<void*>(cell->address));
  ReleaseSRWLockExclusive(&cell->lock);
}

namespace {
template <typename Fn>
Fn FutexOwnerExport(const char* name) {
  return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), name)));
}
}  // namespace

extern "C" void gesher_futex_interrupt_attach(gesher_futex_interrupt* cell) {
  using Fn = void (*)(gesher_futex_interrupt*);
  static Fn owner = FutexOwnerExport<Fn>("gesher_futex_interrupt_attach_v1");
  if (owner != nullptr) owner(cell);
}
extern "C" void gesher_futex_interrupt_request(gesher_futex_interrupt* cell) {
  using Fn = void (*)(gesher_futex_interrupt*);
  static Fn owner = FutexOwnerExport<Fn>("gesher_futex_interrupt_request_v1");
  if (owner != nullptr) owner(cell);
}

extern "C" long syscall(long number, ...) {
  va_list args;
  va_start(args, number);
  long result;
  switch (number) {
    case SYS_memfd_create: {
      const char* name = va_arg(args, const char*);
      unsigned int flags = va_arg(args, unsigned int);
      result = memfd_create(name, flags);
      break;
    }
    case SYS_futex: {
      auto addr = va_arg(args, volatile int*);
      int op = va_arg(args, int);
      int val = va_arg(args, int);
      auto timeout = va_arg(args, const timespec*);
      auto addr2 = va_arg(args, volatile int*);
      int val3 = va_arg(args, int);
      result = Futex(addr, op, val, timeout, addr2, val3);
      break;
    }
    case SYS_gettid:
      result = static_cast<long>(gettid());
      break;
    case SYS_getpid:
      result = static_cast<long>(GetCurrentProcessId());
      break;
    default:
      errno = ENOSYS;
      result = -1;
      break;
  }
  va_end(args);
  return result;
}

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the futex buckets. The child's copies of the lists
// hold the parent's other threads' waiters, which the child does not have: a
// wake there must not be spent on them.
namespace {
bool FutexBucketsTryLock(void*) {
  for (size_t i = 0; i < 64; ++i) {
    if (!TryAcquireSRWLockExclusive(&g_futex_buckets[i].lock)) {
      while (i-- > 0) ReleaseSRWLockExclusive(&g_futex_buckets[i].lock);
      return false;
    }
  }
  return true;
}
void FutexBucketsUnlock(void*) {
  for (Bucket& bucket : g_futex_buckets) ReleaseSRWLockExclusive(&bucket.lock);
}
void FutexBucketsChild(void*) {
  for (Bucket& bucket : g_futex_buckets) {
    InitializeSRWLock(&bucket.lock);
    bucket.first = bucket.last = nullptr;
  }
}
const gesher::ForkLockOps kFutexBucketOps = {&FutexBucketsTryLock, &FutexBucketsUnlock,
                                             &FutexBucketsChild};
const gesher::ForkLockRegistration g_fork_futex_buckets(
    gesher::kForkOrderLeaf, "futex buckets", []() -> void* { return g_futex_buckets; },
    &kFutexBucketOps);
}  // namespace
#endif
