// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "record_lock_ranges.h"

#include <windows.h>

namespace gesher {

struct SharedFutexKey {
  record_locks::File file{};
  uint64_t offset = 0;
  bool operator==(const SharedFutexKey&) const = default;
};

// Keep the file section alive even if the descriptor or entire view is
// retired during a wait. NTFS cannot recycle the file identity while the
// section retains the underlying file.
struct SharedFutexResources;
struct SharedFutexMapping {
  SharedFutexKey key;
  int Pin(HANDLE section);
  SharedFutexMapping() = default;
  ~SharedFutexMapping();
  SharedFutexMapping(const SharedFutexMapping&) = delete;
  SharedFutexMapping& operator=(const SharedFutexMapping&) = delete;

 private:
  friend class SharedFutexQueue;
  SharedFutexResources* resources_ = nullptr;
};

// Positive for a live shared file view, zero for a local address, negative
// errno on failure. Reading during enrollment checks the same key again
// under the mmap registry lock in case the virtual address was replaced.
int GetSharedFutexMapping(const volatile int* address, SharedFutexMapping* mapping);
int ReadSharedFutexWord(const volatile int* address, const SharedFutexKey& key, int* value);
int UpdateFutexWord(volatile int* address, const SharedFutexKey* key, bool private_key,
                    int operation, int operand, int* previous);

// A waiter's slot. `hop` is the queue a requeue moved it to, if any: the
// requeuing process duplicated that queue's section into this process.
struct SharedFutexWaiter {
  HANDLE event = nullptr;
  uint64_t token[2] = {};  // names the event for wakers in other processes
  unsigned index = 0;
  SharedFutexResources* hop = nullptr;
};

// A slot of a priority-inheritance waiter (FUTEX_LOCK_PI). Its owner is
// granted the lock word, never woken by FUTEX_WAKE or moved by a requeue.
struct SharedFutexPiWaiter {
  unsigned index = 0;
  int32_t tid = 0;
};

class SharedFutexQueue {
 public:
  explicit SharedFutexQueue(const SharedFutexMapping& mapping)
      : key_(mapping.key), resources_(*mapping.resources_) {}
  SharedFutexQueue(const SharedFutexQueue&) = delete;
  SharedFutexQueue& operator=(const SharedFutexQueue&) = delete;

  const SharedFutexKey& key() const { return key_; }
  // Positive with a queue, zero if there are no waiters and create is false,
  // or negative errno.
  int Open(bool create);
  // Creates the waiter's wake event (before any queue lock is held).
  int PrepareEvent(SharedFutexWaiter* waiter);
  int Enqueue(const volatile int* address, int expected, uint32_t mask,
              SharedFutexWaiter* waiter);
  // 1 for a completed wake, 0 otherwise, negative errno on failure. A wake
  // wins a race with retirement, which removes the slot before returning.
  // A slot a requeue moved is followed to its new queue.
  int Complete(SharedFutexWaiter& waiter, bool retire);
  long Wake(int count, uint32_t mask);
  // Same selection as Wake, while the caller holds this queue's mutex. With
  // `at_least_one`, a nonpositive count still selects one waiter (Linux's
  // FUTEX_WAKE); a requeue's wake count is exact. -EINVAL if a PI waiter
  // waits on the word, as Linux reports for a non-PI operation on it.
  long WakeLocked(int count, uint32_t mask, bool at_least_one = true);
  // Moves up to `count` waiting slots to `target` (both queues locked).
  // Returns the number moved, or negative errno.
  long MoveLocked(SharedFutexQueue& target, int count);
  // Counts up to `count` waiting non-PI slots (a requeue to the same word).
  long CountLocked(int count);

  // Priority inheritance; the caller holds this queue's mutex.
  int EnqueuePiLocked(int32_t tid, const SharedFutexWaiter& event, SharedFutexPiWaiter* waiter);
  // The first live PI waiter in arrival order, or false.
  bool FirstPiLocked(SharedFutexPiWaiter* waiter);
  // Wakes a PI waiter after the caller gave it the word.
  int GrantPiLocked(const SharedFutexPiWaiter& waiter);
  // 1 if granted (and retired), 0 if still waiting (retired if `retire`).
  int CompletePiLocked(const SharedFutexPiWaiter& waiter, bool retire);
  HANDLE Mutex() const;

 private:
  friend class SharedFutexPairLock;
  int AllocateSlotLocked(unsigned* index);
  const SharedFutexKey& key_;
  SharedFutexResources& resources_;
};

// Holds one queue's mutex (WAIT_ABANDONED counts as acquired: the slots stay
// consistent because every state change is a single interlocked store).
class SharedFutexLock {
 public:
  explicit SharedFutexLock(const SharedFutexQueue& queue);
  ~SharedFutexLock();
  SharedFutexLock(const SharedFutexLock&) = delete;
  SharedFutexLock& operator=(const SharedFutexLock&) = delete;
  int Error() const { return error_; }

 private:
  HANDLE mutex_ = nullptr;
  int error_ = 0;
};

// A two-key operation locks both queues before changing the futex word or
// selecting waiters. A null argument means that key uses a local bucket.
class SharedFutexPairLock {
 public:
  SharedFutexPairLock(const SharedFutexQueue* first, const SharedFutexQueue* second);
  ~SharedFutexPairLock();
  SharedFutexPairLock(const SharedFutexPairLock&) = delete;
  SharedFutexPairLock& operator=(const SharedFutexPairLock&) = delete;
  int Error() const { return error_; }

 private:
  HANDLE first_ = nullptr;
  HANDLE second_ = nullptr;
  int error_ = 0;
};

// Opens the thread whose Linux TID is `tid` (in any process) for SYNCHRONIZE,
// to wait for its exit. A thread group leader's TID is its process ID, so its
// process stands for it. Returns the handle; nullptr with *exists false when
// no such live thread exists, or with *exists true when it exists but cannot
// be opened (the caller then polls).
HANDLE OpenLinuxThread(int32_t tid, bool* exists);

}  // namespace gesher
