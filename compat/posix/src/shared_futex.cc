// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

#include "shared_futex.h"

#include "internal.h"
#include "record_lock_liveness.h"

#include <bcrypt.h>
#include <errno.h>
#include <gesher/fork.h>
#include <gesher/tid.h>
#include <wchar.h>

#include <new>
#include <tuple>
#include <utility>

namespace gesher {
namespace {

constexpr unsigned kSlotCount = 256;
// kMoved: a requeue moved the waiter to the queue named in the slot's
// forward fields; only its owner reads them and frees the slot.
enum SlotState : LONG { kFree, kWaiting, kWoken, kMoved };
constexpr uint32_t kSlotPi = 1;

struct EventToken {
  uint64_t low;
  uint64_t high;
};

void EventName(const EventToken& token, wchar_t (&out)[80]) {
  swprintf(out, 80, L"Local\\Gesher.Futex.Wait.v1.%016llx.%016llx",
           static_cast<unsigned long long>(token.low), static_cast<unsigned long long>(token.high));
}

// v2: the section starts with a header and slots carry PI and requeue fields.
void QueueName(const SharedFutexKey& key, wchar_t kind, wchar_t (&out)[120]) {
  swprintf(out, 120, L"Local\\Gesher.Futex.v2.%lc.%016llx.%016llx.%016llx.%016llx", kind,
           static_cast<unsigned long long>(key.file.volume),
           static_cast<unsigned long long>(key.file.id_low),
           static_cast<unsigned long long>(key.file.id_high),
           static_cast<unsigned long long>(key.offset));
}

int LastError() { return ErrnoFromWin32(GetLastError()); }

int LockQueue(HANDLE mutex) {
  const DWORD result = WaitForSingleObject(mutex, INFINITE);
  if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) return 0;
  return result == WAIT_FAILED ? LastError() : EIO;
}

class QueueLock {
 public:
  explicit QueueLock(HANDLE mutex) : mutex_(mutex), error_(LockQueue(mutex)) {}
  ~QueueLock() { if (error_ == 0) ReleaseMutex(mutex_); }
  QueueLock(const QueueLock&) = delete;
  QueueLock& operator=(const QueueLock&) = delete;

  int Error() const { return error_; }

 private:
  HANDLE mutex_;
  int error_ = 0;
};

int NewEvent(EventToken* token, HANDLE* event) {
  for (unsigned attempt = 0; attempt < 4; ++attempt) {
    const auto status = BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(token),
                                       sizeof(*token), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) return EIO;
    wchar_t name[80];
    EventName(*token, name);
    HANDLE result = CreateEventW(nullptr, FALSE, FALSE, name);
    if (result == nullptr) return LastError();
    if (GetLastError() != ERROR_ALREADY_EXISTS) {
      *event = result;
      return 0;
    }
    CloseHandle(result);
  }
  return EIO;
}

}  // namespace

// A slot is published by changing its state under the mutex. A process can
// die while holding that mutex. A free slot's other fields are then ignored
// and a published slot still has enough identity to check for owner death.
struct SharedFutexSlot {
  record_locks::ThreadIdentity owner;
  EventToken event;
  uint32_t mask;
  volatile LONG state;
  int32_t tid;     // the waiter's Linux TID (a PI waiter is granted the word)
  uint32_t flags;  // kSlotPi
  uint64_t ticket;  // arrival order
  // kMoved: the queue now holding the waiter, and that queue's section as a
  // handle the requeuing process duplicated into the waiter's process.
  SharedFutexKey forward_key;
  uint64_t forward_section;
  uint32_t forward_index;
  uint32_t reserved;
};
static_assert(sizeof(SharedFutexSlot) == 120);

struct SharedFutexHeader {
  volatile LONG64 next_ticket;
  uint64_t reserved[7];
};
static_assert(sizeof(SharedFutexHeader) == 64);
constexpr DWORD kSectionBytes = sizeof(SharedFutexHeader) + kSlotCount * sizeof(SharedFutexSlot);

// CloneProcess temporarily makes Win32 handles inheritable. Keep the queue
// views and handles of other threads reachable so the fork child can drop
// its copies, without changing any wait slot owned by a parent thread.
struct SharedFutexResources {
  SharedFutexResources* previous = nullptr;
  SharedFutexResources* next = nullptr;
  HANDLE file = nullptr;
  HANDLE mutex = nullptr;
  HANDLE section = nullptr;
  HANDLE event = nullptr;
  SharedFutexHeader* header = nullptr;
  SharedFutexSlot* slots = nullptr;

  void Close(bool fork_child) const {
    if (header != nullptr) UnmapViewOfFile(header);
    for (HANDLE handle : {event, section, mutex, file}) {
      if (handle != nullptr && (!fork_child || InheritedAtFork(handle))) CloseHandle(handle);
    }
  }
  bool Map() {
    header = static_cast<SharedFutexHeader*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kSectionBytes));
    if (header == nullptr) return false;
    slots = reinterpret_cast<SharedFutexSlot*>(header + 1);
    return true;
  }
};

namespace {
std::mutex g_shared_futex_resources_lock;
SharedFutexResources* g_shared_futex_resources = nullptr;

bool FutexResourcesTryLock(void*) { return g_shared_futex_resources_lock.try_lock(); }
void FutexResourcesUnlock(void*) { g_shared_futex_resources_lock.unlock(); }
void FutexResourcesChild(void*) {
  while (g_shared_futex_resources != nullptr) {
    auto* record = g_shared_futex_resources;
    g_shared_futex_resources = record->next;
    record->Close(true);
    delete record;
  }
  new (&g_shared_futex_resources_lock) std::mutex;
}
const ForkLockOps kFutexResourcesOps = {&FutexResourcesTryLock, &FutexResourcesUnlock,
                                       &FutexResourcesChild};
const ForkLockRegistration g_fork_shared_futex_resources(
    kForkOrderLeaf, "shared futex resources", []() -> void* { return &g_shared_futex_resources_lock; },
    &kFutexResourcesOps);

// Caller holds g_shared_futex_resources_lock.
void LinkLocked(SharedFutexResources* record) {
  record->next = g_shared_futex_resources;
  if (record->next != nullptr) record->next->previous = record;
  g_shared_futex_resources = record;
}
void Retire(SharedFutexResources* record) {
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  if (record->previous != nullptr) record->previous->next = record->next;
  else g_shared_futex_resources = record->next;
  if (record->next != nullptr) record->next->previous = record->previous;
  record->Close(false);
  delete record;
}

// The queue a requeue moved a waiter to. `section` is already this process's
// handle; the record owns it.
int OpenHop(const SharedFutexKey& key, HANDLE section, SharedFutexResources** out) {
  auto* record = new (std::nothrow) SharedFutexResources;
  if (record == nullptr) {
    CloseHandle(section);
    return ENOMEM;
  }
  record->section = section;
  wchar_t name[120];
  QueueName(key, L'm', name);
  record->mutex = CreateMutexW(nullptr, FALSE, name);
  int error = record->mutex == nullptr ? LastError() : 0;
  if (error == 0 && !record->Map()) error = LastError();
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  LinkLocked(record);
  *out = record;
  return error;
}

// Signals a slot's waiter. 0, ESRCH if its owner closed the event (it is
// gone), or another errno.
int SignalSlot(const SharedFutexSlot& slot) {
  wchar_t name[80];
  EventName(slot.event, name);
  HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
  if (event == nullptr) {
    // The owner closed its last event handle, for example during process
    // termination between a liveness probe and this open.
    return GetLastError() == ERROR_FILE_NOT_FOUND ? ESRCH : LastError();
  }
  const BOOL signaled = SetEvent(event);
  const int error = signaled ? 0 : LastError();
  CloseHandle(event);
  return error;
}

bool SlotOwnerDead(const SharedFutexSlot& slot) {
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  return record_locks::ProbeThread(slot.owner) == record_locks::Liveness::kDead;
}

// The section handle as a handle of process `pid` (which a live waiter of
// the slot runs in).
bool DuplicateInto(uint32_t pid, HANDLE handle, HANDLE* remote) {
  if (pid == GetCurrentProcessId()) {
    return DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), remote, 0, FALSE,
                           DUPLICATE_SAME_ACCESS) != FALSE;
  }
  HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
  if (process == nullptr) return false;
  const BOOL duplicated = DuplicateHandle(GetCurrentProcess(), handle, process, remote, 0, FALSE,
                                          DUPLICATE_SAME_ACCESS);
  CloseHandle(process);
  return duplicated != FALSE;
}

}  // namespace

int SharedFutexMapping::Pin(HANDLE section) {
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  auto* record = new (std::nothrow) SharedFutexResources;
  if (record == nullptr) return ENOMEM;
  if (!DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &record->file,
                       0, FALSE, DUPLICATE_SAME_ACCESS)) {
    const int error = LastError();
    delete record;
    return error;
  }
  LinkLocked(record);
  resources_ = record;
  return 0;
}

SharedFutexMapping::~SharedFutexMapping() {
  if (resources_ != nullptr) Retire(resources_);
}

int SharedFutexQueue::Open(bool create) {
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  wchar_t section_name[120], mutex_name[120];
  QueueName(key_, L's', section_name);
  if (create) {
    resources_.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                             kSectionBytes, section_name);
  } else {
    resources_.section = OpenFileMappingW(FILE_MAP_WRITE, FALSE, section_name);
    if (resources_.section == nullptr && GetLastError() == ERROR_FILE_NOT_FOUND) return 0;
  }
  if (resources_.section == nullptr) return -LastError();
  QueueName(key_, L'm', mutex_name);
  resources_.mutex = CreateMutexW(nullptr, FALSE, mutex_name);
  if (resources_.mutex == nullptr) return -LastError();
  return resources_.Map() ? 1 : -LastError();
}

HANDLE SharedFutexQueue::Mutex() const { return resources_.mutex; }

int SharedFutexQueue::PrepareEvent(SharedFutexWaiter* waiter) {
  if (waiter->event != nullptr) return 0;
  EventToken token;
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  if (int error = NewEvent(&token, &resources_.event)) return error;
  waiter->event = resources_.event;
  waiter->token[0] = token.low;
  waiter->token[1] = token.high;
  return 0;
}

int SharedFutexQueue::AllocateSlotLocked(unsigned* out) {
  unsigned index = 0;
  for (; index < kSlotCount; ++index) {
    if (resources_.slots[index].state == kFree) break;
  }
  if (index == kSlotCount) {
    // A terminated process or thread can leave slots behind as long as
    // other live waiters retain the shared section. Serialize the temporary
    // process/thread probes with fork's handle snapshot too.
    std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
    for (index = 0; index < kSlotCount; ++index) {
      if (record_locks::ProbeThread(resources_.slots[index].owner) == record_locks::Liveness::kDead)
        break;
    }
    if (index == kSlotCount) return ENOMEM;
    InterlockedExchange(&resources_.slots[index].state, kFree);
  }
  *out = index;
  return 0;
}

int SharedFutexQueue::Enqueue(const volatile int* address, int expected, uint32_t mask,
                             SharedFutexWaiter* waiter) {
  record_locks::ThreadIdentity owner{};
  if (int error = record_locks::CurrentThreadIdentity(&owner)) return error;
  if (int error = PrepareEvent(waiter)) return error;

  QueueLock lock(resources_.mutex);
  if (lock.Error()) return lock.Error();
  int actual = 0;
  if (int error = ReadSharedFutexWord(address, key_, &actual)) return error;
  if (actual != expected) return EAGAIN;

  unsigned index = 0;
  if (int error = AllocateSlotLocked(&index)) return error;
  SharedFutexSlot& slot = resources_.slots[index];
  slot.owner = owner;
  slot.event = {waiter->token[0], waiter->token[1]};
  slot.mask = mask;
  slot.tid = 0;
  slot.flags = 0;
  slot.ticket = static_cast<uint64_t>(InterlockedIncrement64(&resources_.header->next_ticket));
  InterlockedExchange(&slot.state, kWaiting);
  waiter->index = index;
  return 0;
}

int SharedFutexQueue::Complete(SharedFutexWaiter& waiter, bool retire) {
  for (;;) {
    SharedFutexResources& current = waiter.hop != nullptr ? *waiter.hop : resources_;
    SharedFutexKey forward_key;
    HANDLE forward_section = nullptr;
    unsigned forward_index = 0;
    bool moved = false;
    int finished = 0;  // 1 woken, 0 retired, negative errno
    {
      QueueLock lock(current.mutex);
      SharedFutexSlot& slot = current.slots[waiter.index];
      if (lock.Error()) {
        finished = -lock.Error();
      } else if (slot.state != kMoved) {
        const bool woken = slot.state == kWoken;
        if (retire || woken) InterlockedExchange(&slot.state, kFree);
        if (!retire && !woken) return 0;
        finished = woken;
      } else {
        forward_key = slot.forward_key;
        forward_section = reinterpret_cast<HANDLE>(slot.forward_section);
        forward_index = slot.forward_index;
        InterlockedExchange(&slot.state, kFree);
        moved = true;
      }
    }
    // A requeued queue's mutex is released above before its record closes;
    // a failure to lock it ends the wait without leaking the record.
    if (!moved) {
      if (waiter.hop != nullptr) Retire(waiter.hop);
      waiter.hop = nullptr;
      return finished;
    }
    // The requeue put the new queue's section into this process; its slot
    // keeps the waiter's event, so a wake there signals this wait.
    SharedFutexResources* next = nullptr;
    const int error = OpenHop(forward_key, forward_section, &next);
    if (waiter.hop != nullptr) Retire(waiter.hop);
    waiter.hop = next;
    waiter.index = forward_index;
    if (error != 0) {
      if (next != nullptr) Retire(next);
      waiter.hop = nullptr;
      return -error;
    }
  }
}

long SharedFutexQueue::Wake(int count, uint32_t mask) {
  QueueLock lock(resources_.mutex);
  if (lock.Error()) return -lock.Error();
  return WakeLocked(count, mask);
}

long SharedFutexQueue::WakeLocked(int count, uint32_t mask, bool at_least_one) {
  int woken = 0;
  // Match the existing non-PI wake behavior for nonpositive counts.
  const int limit = count > 0 || !at_least_one ? count : 1;
  for (unsigned index = 0; index < kSlotCount && woken < limit; ++index) {
    SharedFutexSlot& slot = resources_.slots[index];
    if (slot.state != kWaiting || (slot.mask & mask) == 0) continue;
    if ((slot.flags & kSlotPi) != 0) return woken ? woken : -EINVAL;
    if (SlotOwnerDead(slot)) {
      InterlockedExchange(&slot.state, kFree);
      continue;
    }
    std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
    const int error = SignalSlot(slot);
    if (error == ESRCH) {
      InterlockedExchange(&slot.state, kFree);
      continue;
    }
    if (error != 0) return woken ? woken : -error;
    // The waiter cannot inspect the slot until we release the mutex.
    // If we die before committing the wake, the event is merely spurious.
    InterlockedExchange(&slot.state, kWoken);
    ++woken;
  }
  return woken;
}

long SharedFutexQueue::CountLocked(int count) {
  long counted = 0;
  for (unsigned index = 0; index < kSlotCount && counted < count; ++index) {
    const SharedFutexSlot& slot = resources_.slots[index];
    if (slot.state != kWaiting) continue;
    if ((slot.flags & kSlotPi) != 0) return -EINVAL;
    ++counted;
  }
  return counted;
}

long SharedFutexQueue::MoveLocked(SharedFutexQueue& target, int count) {
  long moved = 0;
  for (unsigned index = 0; index < kSlotCount && moved < count; ++index) {
    SharedFutexSlot& slot = resources_.slots[index];
    if (slot.state != kWaiting) continue;
    if ((slot.flags & kSlotPi) != 0) return moved ? moved : -EINVAL;
    if (SlotOwnerDead(slot)) {
      InterlockedExchange(&slot.state, kFree);
      continue;
    }
    unsigned to = 0;
    HANDLE remote = nullptr;
    const int allocated = target.AllocateSlotLocked(&to);
    if (allocated != 0 || !DuplicateInto(slot.owner.process.pid, target.resources_.section, &remote)) {
      // Linux has no queue limit, and a process may refuse the handle. A
      // spurious wake is within FUTEX_WAIT's contract: the waiter rechecks.
      std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
      const int error = SignalSlot(slot);
      InterlockedExchange(&slot.state, error == ESRCH ? kFree : kWoken);
      if (error == ESRCH) continue;
      if (error != 0) return moved ? moved : -error;
      ++moved;
      continue;
    }
    SharedFutexSlot& destination = target.resources_.slots[to];
    destination.owner = slot.owner;
    destination.event = slot.event;
    destination.mask = slot.mask;
    destination.tid = slot.tid;
    destination.flags = slot.flags;
    destination.ticket =
        static_cast<uint64_t>(InterlockedIncrement64(&target.resources_.header->next_ticket));
    InterlockedExchange(&destination.state, kWaiting);
    slot.forward_key = target.key_;
    slot.forward_section = reinterpret_cast<uint64_t>(remote);
    slot.forward_index = to;
    InterlockedExchange(&slot.state, kMoved);
    ++moved;
  }
  return moved;
}

int SharedFutexQueue::EnqueuePiLocked(int32_t tid, const SharedFutexWaiter& event,
                                      SharedFutexPiWaiter* waiter) {
  record_locks::ThreadIdentity owner{};
  if (int error = record_locks::CurrentThreadIdentity(&owner)) return error;
  unsigned index = 0;
  if (int error = AllocateSlotLocked(&index)) return error;
  SharedFutexSlot& slot = resources_.slots[index];
  slot.owner = owner;
  slot.event = {event.token[0], event.token[1]};
  slot.mask = UINT32_MAX;
  slot.tid = tid;
  slot.flags = kSlotPi;
  slot.ticket = static_cast<uint64_t>(InterlockedIncrement64(&resources_.header->next_ticket));
  InterlockedExchange(&slot.state, kWaiting);
  waiter->index = index;
  waiter->tid = tid;
  return 0;
}

bool SharedFutexQueue::FirstPiLocked(SharedFutexPiWaiter* waiter) {
  for (;;) {
    unsigned best = kSlotCount;
    for (unsigned index = 0; index < kSlotCount; ++index) {
      const SharedFutexSlot& slot = resources_.slots[index];
      if (slot.state != kWaiting || (slot.flags & kSlotPi) == 0) continue;
      if (best == kSlotCount || slot.ticket < resources_.slots[best].ticket) best = index;
    }
    if (best == kSlotCount) return false;
    SharedFutexSlot& slot = resources_.slots[best];
    if (SlotOwnerDead(slot)) {
      InterlockedExchange(&slot.state, kFree);
      continue;
    }
    waiter->index = best;
    waiter->tid = slot.tid;
    return true;
  }
}

int SharedFutexQueue::GrantPiLocked(const SharedFutexPiWaiter& waiter) {
  SharedFutexSlot& slot = resources_.slots[waiter.index];
  std::lock_guard<std::mutex> guard(g_shared_futex_resources_lock);
  const int error = SignalSlot(slot);
  // A waiter that is already gone leaves only its slot; the word names it as
  // a dead owner, which the next locker reports as Linux does (ESRCH).
  InterlockedExchange(&slot.state, error == ESRCH ? kFree : kWoken);
  return error == ESRCH ? 0 : error;
}

int SharedFutexQueue::CompletePiLocked(const SharedFutexPiWaiter& waiter, bool retire) {
  SharedFutexSlot& slot = resources_.slots[waiter.index];
  const bool granted = slot.state == kWoken;
  if (granted || retire) InterlockedExchange(&slot.state, kFree);
  return granted;
}

SharedFutexLock::SharedFutexLock(const SharedFutexQueue& queue) {
  error_ = LockQueue(queue.Mutex());
  if (error_ == 0) mutex_ = queue.Mutex();
}

SharedFutexLock::~SharedFutexLock() {
  if (mutex_ != nullptr) ReleaseMutex(mutex_);
}

SharedFutexPairLock::SharedFutexPairLock(const SharedFutexQueue* first,
                                         const SharedFutexQueue* second) {
  if (first == nullptr) std::swap(first, second);
  if (first == nullptr) return;
  if (second != nullptr && first->key_ == second->key_) second = nullptr;
  const auto ordered_key = [](const SharedFutexKey& key) {
    return std::make_tuple(key.file.Tuple(), key.offset);
  };
  if (second != nullptr && ordered_key(second->key_) < ordered_key(first->key_)) {
    std::swap(first, second);
  }
  error_ = LockQueue(first->resources_.mutex);
  if (error_ != 0) return;
  first_ = first->resources_.mutex;
  if (second != nullptr) {
    error_ = LockQueue(second->resources_.mutex);
    if (error_ == 0) second_ = second->resources_.mutex;
  }
}

SharedFutexPairLock::~SharedFutexPairLock() {
  if (second_ != nullptr) ReleaseMutex(second_);
  if (first_ != nullptr) ReleaseMutex(first_);
}

HANDLE OpenLinuxThread(int32_t tid, bool* exists) {
  *exists = false;
  if (tid <= 0) return nullptr;
  const DWORD win = WinTidFromLinuxTid(static_cast<pid_t>(tid));
  if (win == 0) return nullptr;
  HANDLE handle = OpenThread(SYNCHRONIZE, FALSE, win);
  DWORD error = handle == nullptr ? GetLastError() : 0;
  if (handle == nullptr && error == ERROR_INVALID_PARAMETER && win == static_cast<DWORD>(tid)) {
    // Not a thread ID: another process's thread group leader, whose Linux
    // TID is its process ID (gesher/tid.h).
    handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(tid));
    error = handle == nullptr ? GetLastError() : 0;
  }
  if (handle == nullptr) {
    *exists = error != ERROR_INVALID_PARAMETER;
    return nullptr;
  }
  if (WaitForSingleObject(handle, 0) == WAIT_OBJECT_0) {
    CloseHandle(handle);
    return nullptr;
  }
  *exists = true;
  return handle;
}

}  // namespace gesher
