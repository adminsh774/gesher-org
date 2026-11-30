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
#ifdef _WIN32
#include <optional>
#include "futex_internal.h"
#include "shared_futex.h"
#endif

namespace {
struct Bucket;
struct Waiter {
  volatile int* address;
  uint32_t mask;
  bool private_key;
  // A FUTEX_LOCK_PI waiter: an unlock gives it the word (its TID), never a
  // FUTEX_WAKE or requeue.
  bool pi = false;
  int32_t tid = 0;
  Waiter* next = nullptr;
  Waiter* previous = nullptr;
  // 0 waiting; 1 woken (FUTEX_WAKE/requeue removed it); 2 interrupted
  // (gesher_futex_interrupt_request; still queued until its owner removes it).
  std::atomic<int> ready{0};
  // Requeue can move a sleeping stack node more than once. Its owner must
  // acquire the current bucket before removing it on timeout or returning.
  std::atomic<Bucket*> bucket{nullptr};
#ifdef _WIN32
  HANDLE event = nullptr;  // the interrupt target for a shared file or PI wait
#endif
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
#ifdef _WIN32
long SharedWait(const gesher::SharedFutexMapping& mapping, volatile int* address,
                int expected, uint32_t mask, const Deadline& deadline) {
  gesher_futex_interrupt* cell = t_interrupt;
  if (TakeInterrupt(cell)) return errno = EINTR, -1;

  gesher::SharedFutexQueue queue(mapping);
  const int opened = queue.Open(true);
  if (opened < 0) return errno = -opened, -1;
  gesher::SharedFutexWaiter shared;
  for (;;) {
    const int error = queue.Enqueue(address, expected, mask, &shared);
    if (error == 0) break;
    if (error != ENOMEM) return errno = error, -1;
    // Every slot of this word's queue belongs to a live waiter. Linux has no
    // such limit, so this is not an error: wait for a slot. Each attempt
    // compares the word again, so a changed value still ends the wait.
    if (TakeInterrupt(cell)) return errno = EINTR, -1;
    if (Remaining(deadline) == 0) return errno = ETIMEDOUT, -1;
    Sleep(1);
  }

  Waiter interrupt{address, mask, false};
  interrupt.event = shared.event;
  if (cell != nullptr) {
    AcquireSRWLockExclusive(&cell->lock);
    cell->waiter = &interrupt;
    ReleaseSRWLockExclusive(&cell->lock);
  }
  int error = 0;
  for (;;) {
    if (TakeInterrupt(cell)) error = EINTR;
    if (error == 0) {
      const DWORD millis = Remaining(deadline);
      if (millis == 0) error = ETIMEDOUT;
      else {
        const DWORD status = WaitForSingleObject(shared.event, millis);
        if (status != WAIT_OBJECT_0 && status != WAIT_TIMEOUT) error = EIO;
        if (TakeInterrupt(cell)) error = EINTR;
      }
    }
    const int status = queue.Complete(shared, error != 0);
    if (status > 0) { error = 0; break; }
    if (status < 0) error = -status;
    if (error != 0) break;
  }
  if (cell != nullptr) {
    AcquireSRWLockExclusive(&cell->lock);
    cell->waiter = nullptr;
    ReleaseSRWLockExclusive(&cell->lock);
  }
  if (error != 0) return errno = error, -1;
  return 0;
}
#endif

long WakeOrRequeueLocked(volatile int* address, int command, int count, uint32_t mask,
                         bool private_key, volatile int* target, int requeue_count, int compare) {
  bool requeue = command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE;
  Bucket& source = BucketFor(address);
  if (command == FUTEX_CMP_REQUEUE && __atomic_load_n(address, __ATOMIC_SEQ_CST) != compare) {
    return errno = EAGAIN, -1;
  }
  // Linux's non-PI wake loop can wake one waiter even for a nonpositive count.
  int wake_limit = !requeue && count <= 0 ? 1 : count;
  int woken = 0, moved = 0;
  for (Waiter* node = source.first; node;) {
    Waiter* next = node->next;
    if (node->address == address && node->private_key == private_key && (node->mask & mask)) {
      if (node->pi) return errno = EINVAL, -1;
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

long WakeOrRequeue(volatile int* address, int command, int count, uint32_t mask,
                   bool private_key, volatile int* target, int requeue_count, int compare) {
  const bool requeue = command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE;
  Bucket& source = BucketFor(address);
  BucketLocks locks(source, requeue ? BucketFor(target) : source);
  return WakeOrRequeueLocked(address, command, count, mask, private_key, target, requeue_count,
                             compare);
}

#ifdef _WIN32
int SignedFutexOperand(uint32_t value) {
  return static_cast<int>((value & 0xfff) ^ 0x800) - 0x800;
}

int CompareFutexOperand(int original, unsigned comparison, int operand) {
  switch (comparison) {
    case FUTEX_OP_CMP_EQ: return original == operand;
    case FUTEX_OP_CMP_NE: return original != operand;
    case FUTEX_OP_CMP_LT: return original < operand;
    case FUTEX_OP_CMP_LE: return original <= operand;
    case FUTEX_OP_CMP_GT: return original > operand;
    case FUTEX_OP_CMP_GE: return original >= operand;
    default: return -ENOSYS;
  }
}

long WakeOp(volatile int* address, volatile int* target, int count, int count2, bool private_key,
            uint32_t encoded) {
  if (!Aligned(target)) return errno = EINVAL, -1;
  gesher::SharedFutexMapping source, destination;
  std::optional<gesher::SharedFutexQueue> first, second;
  if (!private_key) {
    const int shared = gesher::GetSharedFutexMapping(address, &source);
    if (shared < 0) return errno = -shared, -1;
    const int target_shared = gesher::GetSharedFutexMapping(target, &destination);
    if (target_shared < 0) return errno = -target_shared, -1;
    // Create both queues before locking. A late waiter must either enroll
    // before the operation or see the new word when it compares after it.
    if (shared) {
      first.emplace(source);
      if (const int error = first->Open(true); error < 0) return errno = -error, -1;
    }
    if (target_shared) {
      second.emplace(destination);
      if (const int error = second->Open(true); error < 0) return errno = -error, -1;
    }
  }
  const unsigned operation = (encoded >> 28) & 7;
  const unsigned comparison = (encoded >> 24) & 15;
  int operand = SignedFutexOperand(encoded >> 12);
  if (encoded & (static_cast<uint32_t>(FUTEX_OP_OPARG_SHIFT) << 28)) {
    // Linux masks even out-of-range shift counts to five bits.
    operand = static_cast<int>(uint32_t{1} << (operand & 31));
  }

  BucketLocks buckets(BucketFor(address), BucketFor(target));
  gesher::SharedFutexPairLock queues(first ? &*first : nullptr, second ? &*second : nullptr);
  if (queues.Error() != 0) return errno = queues.Error(), -1;
  int previous;
  if (int error = gesher::UpdateFutexWord(target, second ? &destination.key : nullptr,
                                         private_key, operation, operand, &previous)) {
    return errno = error, -1;
  }
  const int selected = CompareFutexOperand(previous, comparison, SignedFutexOperand(encoded));
  if (selected < 0) return errno = -selected, -1;

  const auto wake = [private_key](volatile int* address, int count,
                                  std::optional<gesher::SharedFutexQueue>& queue) {
    return queue ? queue->WakeLocked(count, UINT32_MAX) :
        WakeOrRequeueLocked(address, FUTEX_WAKE, count, UINT32_MAX, private_key, nullptr, 0, 0);
  };
  const long woken = wake(address, count, first);
  if (woken < 0) return errno = static_cast<int>(-woken), -1;
  if (!selected) return woken;
  const long other = wake(target, count2, second);
  if (other < 0) return errno = static_cast<int>(-other), -1;
  return woken + other;
}

// --- priority inheritance (FUTEX_LOCK_PI, FUTEX_LOCK_PI2, FUTEX_TRYLOCK_PI,
// FUTEX_UNLOCK_PI). The word holds the owner's Linux TID, FUTEX_WAITERS and
// FUTEX_OWNER_DIED, as the kernel's futex_lock_pi_atomic and wake_futex_pi
// keep it. An unlock gives the word to the first waiter in arrival order
// (its TID | FUTEX_WAITERS) and wakes it owning the lock. A waiter also
// watches the owner thread: when it ends without a robust list releasing the
// word, the lock passes on as Linux's exit_pi_state_list passes it. Windows
// gives its threads no priority inheritance: the owner's priority is not
// raised while a higher-priority thread waits.
constexpr int kTidMask = FUTEX_TID_MASK;
constexpr int kWaiters = static_cast<int>(FUTEX_WAITERS);
constexpr int kOwnerDied = FUTEX_OWNER_DIED;

// The PI operations store to the word: a missing or read-only page is EFAULT.
int CheckWritable(const volatile int* address) {
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(const_cast<const int*>(address), &info, sizeof(info)) == 0 ||
      info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return EFAULT;
  constexpr DWORD kWrite = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE |
      PAGE_EXECUTE_WRITECOPY;
  return (info.Protect & kWrite) != 0 ? 0 : EFAULT;
}

bool CasWord(volatile int* address, int expected, int desired) {
  return __atomic_compare_exchange_n(address, &expected, desired, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST);
}

// A PI word in a local bucket (private memory, or a non-private key on it).
class LocalPi {
 public:
  LocalPi(volatile int* address, bool private_key)
      : node_{address, UINT32_MAX, private_key}, bucket_(BucketFor(address)) {
    node_.pi = true;
  }
  ~LocalPi() { if (node_.event != nullptr) CloseHandle(node_.event); }
  LocalPi(const LocalPi&) = delete;
  LocalPi& operator=(const LocalPi&) = delete;

  int Prepare() {
    node_.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return node_.event == nullptr ? EAGAIN : 0;
  }
  class Lock {
   public:
    explicit Lock(Bucket& bucket) : bucket_(bucket) { AcquireSRWLockExclusive(&bucket_.lock); }
    ~Lock() { ReleaseSRWLockExclusive(&bucket_.lock); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    int Error() const { return 0; }

   private:
    Bucket& bucket_;
  };
  Bucket& Queue() { return bucket_; }
  int Load(int* value) {
    if (int error = CheckWritable(node_.address)) return error;
    *value = __atomic_load_n(node_.address, __ATOMIC_SEQ_CST);
    return 0;
  }
  bool Cas(int expected, int desired) { return CasWord(node_.address, expected, desired); }
  bool Queued() const { return queued_; }
  bool HasWaitersLocked() { return First(false) != nullptr; }
  int EnqueueLocked(int32_t tid) {
    node_.tid = tid;
    node_.ready.store(0, std::memory_order_relaxed);
    Append(&node_);
    queued_ = true;
    return 0;
  }
  // 1 if an unlock gave this waiter the word (it is then off the queue).
  int CompleteLocked(bool retire) {
    if (!queued_) return 0;
    if (node_.ready.load(std::memory_order_acquire) == 1) {
      queued_ = false;
      return 1;
    }
    if (retire) {
      Remove(&node_);
      queued_ = false;
    }
    return 0;
  }
  // Gives the word to the first waiter: 1 done, 0 no waiter, -1 the word
  // changed (the caller reads it again).
  int HandOffLocked(int observed, int owner_died, bool any_key = false) {
    Waiter* first = First(any_key);
    if (first == nullptr) return 0;
    if (!Cas(observed, first->tid | kWaiters | owner_died)) return -1;
    Remove(first);
    first->ready.store(1, std::memory_order_release);
    SetEvent(first->event);
    return 1;
  }
  HANDLE Event() const { return node_.event; }
  Waiter* Node() { return &node_; }

 private:
  Waiter* First(bool any_key) {
    for (Waiter* node = bucket_.first; node != nullptr; node = node->next) {
      if (node->pi && node->address == node_.address &&
          (any_key || node->private_key == node_.private_key)) return node;
    }
    return nullptr;
  }
  Waiter node_;
  Bucket& bucket_;
  bool queued_ = false;
};

// A PI word in a shared file mapping: the queue shared between processes.
class SharedPi {
 public:
  SharedPi(volatile int* address, const gesher::SharedFutexMapping& mapping)
      : address_(address), queue_(mapping) {}
  SharedPi(const SharedPi&) = delete;
  SharedPi& operator=(const SharedPi&) = delete;

  int Open(bool create) { return queue_.Open(create); }
  int Prepare() { return queue_.PrepareEvent(&event_); }
  using Lock = gesher::SharedFutexLock;
  gesher::SharedFutexQueue& Queue() { return queue_; }
  int Load(int* value) {
    if (int error = gesher::ReadSharedFutexWord(address_, queue_.key(), value)) return error;
    return CheckWritable(address_);
  }
  bool Cas(int expected, int desired) { return CasWord(address_, expected, desired); }
  bool Queued() const { return queued_; }
  bool HasWaitersLocked() {
    gesher::SharedFutexPiWaiter first;
    return queue_.FirstPiLocked(&first);
  }
  int EnqueueLocked(int32_t tid) {
    if (int error = queue_.EnqueuePiLocked(tid, event_, &slot_)) return error;
    queued_ = true;
    return 0;
  }
  int CompleteLocked(bool retire) {
    if (!queued_) return 0;
    const int granted = queue_.CompletePiLocked(slot_, retire);
    if (granted || retire) queued_ = false;
    return granted;
  }
  int HandOffLocked(int observed, int owner_died, bool = false) {
    gesher::SharedFutexPiWaiter first;
    if (!queue_.FirstPiLocked(&first)) return 0;
    if (!Cas(observed, first.tid | kWaiters | owner_died)) return -1;
    (void)queue_.GrantPiLocked(first);
    return 1;
  }
  HANDLE Event() const { return event_.event; }
  Waiter* Node() { return nullptr; }

 private:
  volatile int* address_;
  gesher::SharedFutexQueue queue_;
  gesher::SharedFutexWaiter event_;
  gesher::SharedFutexPiWaiter slot_;
  bool queued_ = false;
};

// FUTEX_LOCK_PI/LOCK_PI2 (FUTEX_TRYLOCK_PI with `trylock`). EINTR only when
// a directed signal interrupts the wait (futex_interrupt.h): the bionic shim
// then runs the handler and restarts the operation, as Linux restarts it.
template <typename Backend>
long PiLock(Backend& backend, const Deadline& deadline, bool trylock) {
  const int32_t self = static_cast<int32_t>(gettid());
  gesher_futex_interrupt* cell = trylock ? nullptr : t_interrupt;
  if (TakeInterrupt(cell)) return errno = EINTR, -1;
  if (!trylock) {
    if (int error = backend.Prepare()) return errno = error, -1;
  }
  HANDLE owner = nullptr;
  int32_t owner_tid = 0;
  bool owner_exists = false;
  bool published = false;
  Waiter interrupt{nullptr, UINT32_MAX, false};
  interrupt.event = backend.Event();
  Waiter* node = backend.Node() != nullptr ? backend.Node() : &interrupt;
  const auto finish = [&](long result, int error) {
    if (published) {
      AcquireSRWLockExclusive(&cell->lock);
      cell->waiter = nullptr;
      ReleaseSRWLockExclusive(&cell->lock);
    }
    if (owner != nullptr) CloseHandle(owner);
    if (result != 0) errno = error;
    return result;
  };
  int error = 0;
  bool slot_wait = false;
  for (;;) {
    {
      typename Backend::Lock lock(backend.Queue());
      if (lock.Error() != 0) return finish(-1, lock.Error());
      // A grant wins over a timeout or interrupt that raced with it.
      if (backend.CompleteLocked(error != 0) == 1) return finish(0, 0);
      if (error != 0) return finish(-1, error);
      int value;
      if (const int load = backend.Load(&value)) {
        backend.CompleteLocked(true);
        return finish(-1, load);
      }
      const int32_t holder = value & kTidMask;
      if (holder == 0) {
        // Free (perhaps marked FUTEX_OWNER_DIED by a robust list, which the
        // new owner sees): take it, keeping FUTEX_WAITERS while others wait.
        backend.CompleteLocked(true);
        const int desired = self | (value & kOwnerDied) | (backend.HasWaitersLocked() ? kWaiters : 0);
        if (backend.Cas(value, desired)) return finish(0, 0);
        continue;
      }
      if (holder == self) {
        backend.CompleteLocked(true);
        return finish(-1, EDEADLK);
      }
      if (holder != owner_tid) {
        if (owner != nullptr) CloseHandle(owner);
        owner = gesher::OpenLinuxThread(holder, &owner_exists);
        owner_tid = holder;
      } else if (owner != nullptr && WaitForSingleObject(owner, 0) == WAIT_OBJECT_0) {
        owner_exists = false;
      }
      if (!owner_exists) {
        // The owner ended holding the word and no robust list released it.
        // With waiters the first one takes it, marked FUTEX_OWNER_DIED as
        // Linux's exit_pi_state_list and fixup_pi_state_owner leave it;
        // without, Linux reports the dead owner.
        if (!backend.HasWaitersLocked()) return finish(-1, ESRCH);
        if (backend.HandOffLocked(value, kOwnerDied) == 0) return finish(-1, ESRCH);
        continue;
      }
      // Linux's FUTEX_TRYLOCK_PI fails with EWOULDBLOCK (EAGAIN) here.
      if (trylock) return finish(-1, EAGAIN);
      if ((value & kWaiters) == 0 && !backend.Cas(value, value | kWaiters)) continue;
      if (!backend.Queued()) {
        const int enqueue = backend.EnqueueLocked(self);
        // Every slot of a shared queue belongs to a live waiter. Linux has
        // no such limit: wait for a slot, as a FUTEX_WAIT does.
        if (enqueue == ENOMEM) slot_wait = true;
        else if (enqueue != 0) return finish(-1, enqueue);
      }
    }
    if (slot_wait) {
      slot_wait = false;
      if (TakeInterrupt(cell)) error = EINTR;
      else if (Remaining(deadline) == 0) error = ETIMEDOUT;
      else Sleep(1);
      continue;
    }
    if (cell != nullptr && !published) {
      AcquireSRWLockExclusive(&cell->lock);
      cell->waiter = node;
      ReleaseSRWLockExclusive(&cell->lock);
      published = true;
    }
    if (TakeInterrupt(cell)) { error = EINTR; continue; }
    DWORD millis = Remaining(deadline);
    if (millis == 0) { error = ETIMEDOUT; continue; }
    // An owner that exists but cannot be opened is polled.
    if (owner == nullptr && millis > 100) millis = 100;
    HANDLE handles[2] = {backend.Event(), owner};
    const DWORD status = WaitForMultipleObjects(owner != nullptr ? 2 : 1, handles, FALSE, millis);
    if (status == WAIT_FAILED) error = EIO;
    else if (TakeInterrupt(cell)) error = EINTR;
    else if (status == WAIT_TIMEOUT && Remaining(deadline) == 0) error = ETIMEDOUT;
  }
}

template <typename Backend>
long PiUnlockLocked(Backend& backend, int32_t self) {
  for (;;) {
    int value;
    if (int error = backend.Load(&value)) return errno = error, -1;
    if ((value & kTidMask) != self) return errno = EPERM, -1;
    const int handed = backend.HandOffLocked(value, 0);
    if (handed > 0) return 0;
    if (handed < 0) continue;
    // No waiter: the word becomes free, FUTEX_OWNER_DIED included (Linux).
    if (backend.Cas(value, 0)) return 0;
  }
}

long PiUnlock(volatile int* address, bool private_key, const gesher::SharedFutexMapping* mapping) {
  const int32_t self = static_cast<int32_t>(gettid());
  if (mapping == nullptr) {
    LocalPi backend(address, private_key);
    LocalPi::Lock lock(backend.Queue());
    return PiUnlockLocked(backend, self);
  }
  for (;;) {
    SharedPi backend(address, *mapping);
    const int opened = backend.Open(false);
    if (opened < 0) return errno = -opened, -1;
    if (opened > 0) {
      SharedPi::Lock lock(backend.Queue());
      if (lock.Error() != 0) return errno = lock.Error(), -1;
      return PiUnlockLocked(backend, self);
    }
    // No queue: no waiter in any process. One creating the queue now sets
    // FUTEX_WAITERS under it first, which fails this exchange; look again.
    int value;
    if (int error = backend.Load(&value)) return errno = error, -1;
    if ((value & kTidMask) != self) return errno = EPERM, -1;
    if (backend.Cas(value, 0)) return 0;
  }
}

long PiOperation(volatile int* address, int command, bool private_key, const Deadline& deadline) {
  if (!private_key) {
    gesher::SharedFutexMapping mapping;
    const int shared = gesher::GetSharedFutexMapping(address, &mapping);
    if (shared < 0) return errno = -shared, -1;
    if (shared > 0) {
      if (command == FUTEX_UNLOCK_PI) return PiUnlock(address, false, &mapping);
      SharedPi backend(address, mapping);
      const int opened = backend.Open(true);
      if (opened < 0) return errno = -opened, -1;
      return PiLock(backend, deadline, command == FUTEX_TRYLOCK_PI);
    }
  }
  if (command == FUTEX_UNLOCK_PI) return PiUnlock(address, private_key, nullptr);
  LocalPi backend(address, private_key);
  return PiLock(backend, deadline, command == FUTEX_TRYLOCK_PI);
}

// FUTEX_REQUEUE/CMP_REQUEUE with a file-backed word on both sides. Waiters,
// in any process, move to the target word's queue and stay asleep.
long SharedRequeue(volatile int* address, const gesher::SharedFutexMapping& source,
                   const gesher::SharedFutexMapping& target, bool compare_value, int compare,
                   int count, int requeue_count) {
  gesher::SharedFutexQueue from(source), to(target);
  const int opened = from.Open(true);
  if (opened < 0) return errno = -opened, -1;
  const bool same = source.key == target.key;
  if (!same) {
    if (const int error = to.Open(true); error < 0) return errno = -error, -1;
  }
  gesher::SharedFutexPairLock queues(&from, same ? nullptr : &to);
  if (queues.Error() != 0) return errno = queues.Error(), -1;
  if (compare_value) {
    int value;
    if (int error = gesher::ReadSharedFutexWord(address, source.key, &value)) return errno = error, -1;
    if (value != compare) return errno = EAGAIN, -1;
  }
  const long woken = from.WakeLocked(count, UINT32_MAX, false);
  if (woken < 0) return errno = static_cast<int>(-woken), -1;
  const long moved = same ? from.CountLocked(requeue_count) : from.MoveLocked(to, requeue_count);
  if (moved < 0) return errno = static_cast<int>(-moved), -1;
  return woken + moved;
}
#endif
long FutexOwned(volatile int* address, int op, int value, const timespec* time,
                volatile int* target, int value3) {
  int command = op & FUTEX_CMD_MASK;
  bool realtime = (op & FUTEX_CLOCK_REALTIME) != 0;
  bool private_key = (op & FUTEX_PRIVATE_FLAG) != 0;
  bool wait = command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET;
  // FUTEX_LOCK_PI's absolute timeout is on CLOCK_REALTIME; FUTEX_LOCK_PI2's
  // on CLOCK_MONOTONIC unless FUTEX_CLOCK_REALTIME selects that clock.
  const bool pi_lock = command == FUTEX_LOCK_PI || command == FUTEX_LOCK_PI2;
  Deadline deadline;
  if (wait && !SetDeadline(time, command, realtime, &deadline)) return -1;
  if (pi_lock && !SetDeadline(time, command, realtime || command == FUTEX_LOCK_PI, &deadline))
    return -1;
  if (realtime && command != FUTEX_WAIT_BITSET && command != FUTEX_LOCK_PI2)
    return errno = ENOSYS, -1;
#ifdef _WIN32
  if (pi_lock || command == FUTEX_TRYLOCK_PI || command == FUTEX_UNLOCK_PI) {
    if (!Aligned(address)) return errno = EINVAL, -1;
    if (!address) return errno = EFAULT, -1;
    return PiOperation(address, command, private_key, deadline);
  }
  if (command == FUTEX_WAKE_OP) {
    if (!Aligned(address)) return errno = EINVAL, -1;
    return WakeOp(address, target, value, static_cast<int>(reinterpret_cast<intptr_t>(time)),
                  private_key, static_cast<uint32_t>(value3));
  }
#endif
  if (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET && command != FUTEX_WAKE &&
      command != FUTEX_WAKE_BITSET && command != FUTEX_REQUEUE && command != FUTEX_CMP_REQUEUE)
    return errno = ENOSYS, -1;
  uint32_t mask = (command == FUTEX_WAIT_BITSET || command == FUTEX_WAKE_BITSET)
                      ? static_cast<uint32_t>(value3) : UINT32_MAX;
  if (mask == 0 || !Aligned(address)) return errno = EINVAL, -1;
  if (!address && (wait || !private_key || command == FUTEX_CMP_REQUEUE)) return errno = EFAULT, -1;
  int requeue_count = 0;
  const bool requeue = command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE;
  if (requeue) {
    requeue_count = static_cast<int>(reinterpret_cast<intptr_t>(time));
    if (value < 0 || requeue_count < 0 || !Aligned(target)) return errno = EINVAL, -1;
    if (!target && !private_key) return errno = EFAULT, -1;
  }
#ifdef _WIN32
  if (!private_key) {
    gesher::SharedFutexMapping mapping;
    const int shared = gesher::GetSharedFutexMapping(address, &mapping);
    if (shared < 0) return errno = -shared, -1;
    if (requeue) {
      gesher::SharedFutexMapping destination;
      const int to_shared = gesher::GetSharedFutexMapping(target, &destination);
      if (to_shared < 0) return errno = -to_shared, -1;
      if (shared && to_shared) {
        return SharedRequeue(address, mapping, destination, command == FUTEX_CMP_REQUEUE, value3,
                             value, requeue_count);
      }
      // One file-backed word and one private word: not supported.
      if (shared || to_shared) return errno = ENOSYS, -1;
    }
    if (shared) {
      if (wait) return SharedWait(mapping, address, value, mask, deadline);
      // Order the caller's stores before checking whether a wait queue
      // exists, even on the wake path that has no queue mutex to acquire.
      std::atomic_thread_fence(std::memory_order_seq_cst);
      gesher::SharedFutexQueue queue(mapping);
      const int opened = queue.Open(false);
      if (opened < 0) return errno = -opened, -1;
      if (opened == 0) return 0;
      const long woken = queue.Wake(value, mask);
      if (woken < 0) return errno = static_cast<int>(-woken), -1;
      return woken;
    }
  }
#endif
  if (wait) return Wait(address, value, mask, private_key, deadline);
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
#ifdef _WIN32
// set_robust_list/get_robust_list: the executable's registry (robust_list.cc),
// whose exits walk the lists, whichever module makes the call.
long RobustListCall(long number, intptr_t first, intptr_t second, intptr_t third) {
  using RobustOwner = long (*)(long, intptr_t, intptr_t, intptr_t);
  static auto owner = reinterpret_cast<RobustOwner>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(nullptr), "gesher_robust_list_syscall_v1")));
  if (!owner) return errno = ENOSYS, -1;
  return owner(number, first, second, third);
}
#endif
}  // namespace

#ifdef _WIN32
namespace gesher::futex {

void HandleDeath(volatile int* address, int32_t tid, bool pi, bool pending) {
  if (address == nullptr || !Aligned(address) || CheckWritable(address) != 0) return;
  if (pi) {
    // Linux marks the word FUTEX_OWNER_DIED with no owner, then hands the
    // lock to the first PI waiter (exit_pi_state_list), which keeps the mark.
    const auto died = [tid](auto& backend) {
      for (;;) {
        int value;
        if (backend.Load(&value) != 0 || (value & kTidMask) != tid) return;
        const int handed = backend.HandOffLocked(value, kOwnerDied, true);
        if (handed > 0) return;
        if (handed < 0) continue;
        if (backend.Cas(value, (value & kWaiters) | kOwnerDied)) return;
      }
    };
    gesher::SharedFutexMapping mapping;
    const int shared = gesher::GetSharedFutexMapping(address, &mapping);
    if (shared < 0) return;
    if (shared > 0) {
      SharedPi backend(address, mapping);
      const int opened = backend.Open(false);
      if (opened < 0) return;
      if (opened == 0) {
        died(backend);  // no queue: no waiter to hand on to
        return;
      }
      SharedPi::Lock lock(backend.Queue());
      if (lock.Error() == 0) died(backend);
      return;
    }
    LocalPi backend(address, false);
    LocalPi::Lock lock(backend.Queue());
    died(backend);
    return;
  }
  for (;;) {
    int value = __atomic_load_n(address, __ATOMIC_SEQ_CST);
    // An operation the thread had pending on a free word (list_op_pending):
    // a waiter may depend on its wake.
    if (pending && value == 0) {
      FutexOwned(address, FUTEX_WAKE, 1, nullptr, nullptr, 0);
      return;
    }
    if ((value & kTidMask) != tid) return;
    if (!CasWord(address, value, (value & kWaiters) | kOwnerDied)) continue;
    // Linux wakes with the non-private key, as glibc's robust mutexes wait.
    if ((value & kWaiters) != 0) FutexOwned(address, FUTEX_WAKE, 1, nullptr, nullptr, 0);
    return;
  }
}

}  // namespace gesher::futex
#endif

// Link the private anchor, not the public export: an import library can satisfy
// -u on the public name without extracting the executable's archive member.
#ifdef _WIN32
// The robust list registry and its exports come with the futex owner.
extern "C" void gesher_robust_list_anchor_v1();
extern "C" void gesher_futex_owner_anchor_v1() { gesher_robust_list_anchor_v1(); }
#else
extern "C" void gesher_futex_owner_anchor_v1() {}
#endif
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
  if (woken < 0) woken = 0;  // a PI word: no FUTEX_WAKE waiter to wake
  if (woken < count) {
    const long shared = WakeOrRequeue(address, FUTEX_WAKE, count - static_cast<int>(woken),
                                      UINT32_MAX, false, nullptr, 0, 0);
    if (shared > 0) woken += shared;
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
#ifdef _WIN32
    if (waiter->event != nullptr) {
      SetEvent(waiter->event);
    } else
#endif
    {
      int expected = 0;
      if (waiter->ready.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
        InterlockedExchange(&cell->requested, 0);
        WakeByAddressSingle(&waiter->ready);
      }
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
#ifdef _WIN32
    case SYS_set_robust_list:
    case SYS_get_robust_list: {
      // Pointers and sizes: full 64-bit arguments (long is 32-bit here).
      const intptr_t first = va_arg(args, intptr_t);
      const intptr_t second = va_arg(args, intptr_t);
      const intptr_t third = va_arg(args, intptr_t);
      result = RobustListCall(number, first, second, third);
      break;
    }
#endif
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
