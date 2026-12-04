// Revocation is a shared capability, not a flag attached to a recycled
// fd. Each group lives in a named shm segment (revoked flag plus a
// process-shared mutex) with a random name, so aliases in other
// processes open the same lifetime. A shared registry maps a file's
// (st_dev, st_ino) to its group: an fd received over SCM_RIGHTS or
// inherited across fork resolves to the same group as the sender's.
// Consumers map the segment read-write to take its io_mutex; only the
// controller writes the revoked flag.
#include <gesher/revocable_file.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "../internal.h"
#include "../ofd_internal.h"
#include "../revocable_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

constexpr uint64_t kMagic = 0x3156455246485347ull;  // GSHFREV1
constexpr int kRevokeDrainMillis = 10000;
// Fail-closed callers (the file-operation lease, Attach) bound
// their wait at two cycles, the drain's bound: kill(pid, 0)
// cannot tell a progressing owner from a stopped or wedged one,
// and a legitimate hold is microseconds (the lease spans one host
// mmap), so 10 s costs nothing legitimate and converts a hang
// into a diagnosable, retryable error. Only the registry lookup
// waits without a deadline, because its fail-open forces it.
constexpr int kLeaseDeadlineMillis = 10000;

struct SharedRevocation {
  uint64_t magic;
  uint32_t version;
  // Protocol: only the controller writes `revoked`. Consumers map
  // the segment read-write to take io_mutex, so nothing but this
  // rule keeps a consumer path from storing to it.
  std::atomic<uint32_t> revoked;
  pthread_mutex_t io_mutex;
  // Same dead-owner recovery as the registry mutex: pid of the
  // process holding io_mutex (0 when free or unknown), a generation
  // bumped per recovery, and a flag set while a recoverer drains
  // parked waiters before reinitialising.
  int32_t owner_pid;
  int32_t generation;
  int32_t recovering;
  int32_t reserved;
};

struct RegistryEntry {
  int64_t dev;
  uint64_t ino;
  char group[33];
  uint32_t refs;
};

constexpr size_t kRegistryEntries = 256;
// The registry segment outlives every process (it is never unlinked),
// so its layout version is its own magic, and the segment name is
// versioned with it: a new layout opens a new segment instead of
// reinitialising the old build's segment in place, so a mixed-version
// window cannot thrash one segment between two layouts (each build
// would see the other's magic and wipe its entries). The magic check
// still guards the segment this build opens: a segment whose mutex a
// dead process still holds fails it only if its layout differs;
// same-layout poisoning is LockRegistry's recovery path below.
constexpr uint64_t kRegistryMagic = 0x3356455246485347ull;  // GSHFREV3
struct SharedRegistry {
  uint64_t magic;
  pthread_mutex_t mutex;
  // Pid of the process holding `mutex`, 0 when free. Lets a waiter
  // tell a dead owner (recoverable) from a slow one (wait). Also
  // the recovery claim: a waiter CASes it from the dead pid to its
  // own before reinitialising, so exactly one waiter recovers.
  int32_t owner_pid;
  // Bumped at recovery claim time. A waiter that acquires after
  // the generation moved knows the mutex was reinitialised under
  // it; a waiter still waiting when it moves stays out of
  // trylock until the recovery finishes.
  int32_t generation;
  // Set while a recoverer drains parked waiters before
  // reinitialising: the drain signal waiters check between
  // slices, including waiters that arrive mid-recovery (a
  // generation comparison alone cannot see a recovery that was
  // claimed before the waiter entered).
  int32_t recovering;
  RegistryEntry entries[kRegistryEntries];
};

bool ValidName(const char* id) {
  for (unsigned i = 0; i != 32; ++i) {
    if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
  }
  return id[32] == '\0';
}

std::string SegmentName(const char* id) {
  return std::string("/gesher-revocable-") + id;
}

void InitPsharedMutex(pthread_mutex_t* mutex) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
  pthread_mutex_init(mutex, &attr);
  pthread_mutexattr_destroy(&attr);
}

// One recovery slice: trylock retried against a monotonic-clock
// bound. pthread_mutex_timedlock takes a CLOCK_REALTIME deadline,
// so a wall-clock step would stretch or collapse the slice; the
// recovery protocol's slice bound must not depend on it. Defined
// after HostSleepMs below via a forward declaration.
void HostSleepMs(int ms);
int LockMutexSlice(pthread_mutex_t* mutex, int slice_ms) {
  struct timespec started;
  clock_gettime(CLOCK_MONOTONIC, &started);
  for (;;) {
    const int result = pthread_mutex_trylock(mutex);
    if (result == 0) return 0;
    if (result != EBUSY) return EIO;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int64_t elapsed_ms = (now.tv_sec - started.tv_sec) * 1000 +
                               (now.tv_nsec - started.tv_nsec) / 1000000;
    if (elapsed_ms >= slice_ms) return ETIMEDOUT;
    HostSleepMs(10);
  }
}

// Registry diagnostics go to fd 2 through host::write: this lock
// path runs on the guest mmap path, where stdio is guest-owned.
void RegistryDiag(const char* text) {
  host::write()(2, text, strlen(text));
}

// Both process-shared mutexes in this file (the registry's and each
// group's io_mutex) can be left locked forever by a process that
// dies holding them: macOS has no robust mutexes. They share one
// recovery protocol:
// - Waits are sliced (500 ms) inside 5 s cycles on the monotonic
//   clock (trylock + sleep, never a CLOCK_REALTIME timedlock
//   deadline), so no waiter stays parked across a reinitialisation
//   for more than one slice and a recovery is noticed between
//   slices. A bounded caller's overall deadline is monotonic too:
//   it is checked before every slice and each slice is clamped to
//   the time remaining, so the bound cannot overrun by a cycle.
// - A waiter that finds the recorded owner dead claims recovery
//   with a CAS on owner_pid (dead pid -> its own pid) and re-checks
//   the claim and the death before touching the mutex. Only the
//   CAS winner reinitialises: it sets the layout's `recovering`
//   flag and bumps `generation` at claim time — both tell
//   waiters a recovery is in progress, so they stay out of
//   trylock instead of re-parking (a waiter that sees the flag
//   waits at most one slice, a waiter that sees the generation
//   move waits out the two-slice drain; either way it then
//   re-evaluates, so a recoverer that dies mid-drain is itself
//   taken over). The flag also covers a waiter that arrives
//   mid-recovery, which a generation comparison cannot see. It
//   drains parked waiters for two slices, then reinitialises
//   the mutex in place — the mutex and the recovery fields
//   only, never `revoked`, `magic` or `version`. Once the CAS
//   is won the recovery runs to completion
//   even if the caller's deadline passes mid-recovery: failing
//   there would leave a half-reinitialised mutex.
// - A live owner is never stolen from and never failed open:
//   with deadline_ms < 0 the wait loops while the owner lives
//   (EPERM counts as alive), because RegistryLookup reporting
//   "not revocable" would silently drop revocation. A dead
//   owner's pid recycled by an unrelated live process reads as a
//   live owner and blocks the same way; that is the accepted cost
//   of never stealing. A bounded caller fails ETIMEDOUT once its
//   deadline passes. Recovery itself failing returns EIO.
// - owner_pid <= 0 is unknown (the unlock path clears it just
//   before unlocking): a full cycle with no owner recorded, then
//   a one-slice re-check still showing no owner, treats it as a
//   dead owner that never recorded its pid. The acquire-to-store
//   and clear-before-unlock windows are microseconds, so >=5.5 s
//   of unknown owner cannot be a live holder in either window;
//   the one-slice re-check (not a second full cycle) keeps the
//   revoke drain enough of its 10 s budget to recover and
//   proceed. A crash inside either window therefore recovers
//   instead of blocking forever.
// The liveness probe goes through host::Resolve("kill"): the
// unqualified kill symbol is gesher's own guest definition
// (signal_darwin.cc), whose ProcessKill shim forwards sig 0
// correctly today but drags signal-subsystem init onto this
// lock path. Diagnostics go through RegistryDiag (host::write):
// this path runs inside guest mmap, where stdio is guest-owned.

int HostKill(pid_t pid, int signal) {
  using KillFn = int (*)(pid_t, int);
  static KillFn kill_fn = host::Resolve<KillFn>("kill");
  return kill_fn(pid, signal);
}

// The recorded owner pid must be the host pid the liveness probe
// tests: resolve getpid the same way as kill, so the pair can
// never disagree about which process namespace the pid names.
int32_t HostGetpid() {
  using GetpidFn = pid_t (*)();
  static GetpidFn getpid_fn = host::Resolve<GetpidFn>("getpid");
  return static_cast<int32_t>(getpid_fn());
}

void HostSleepMs(int ms) {
  using NanosleepFn = int (*)(const struct timespec*, struct timespec*);
  static NanosleepFn nanosleep_fn = host::Resolve<NanosleepFn>("nanosleep");
  if (nanosleep_fn == nullptr) {
    // A silent return would turn every wait in this file into a
    // busy spin. The host libc always exports nanosleep; failing
    // to resolve it means the host binding is broken, so stop
    // loudly instead of spinning.
    RegistryDiag("gesher: revocable host nanosleep unresolved; aborting\n");
    __builtin_trap();
  }
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep_fn(&ts, nullptr);
}

bool OwnerDead(int32_t owner) {
  // EPERM means the process exists: alive. Only ESRCH is dead.
  return HostKill(owner, 0) != 0 && errno == ESRCH;
}

int LockWithRecovery(pthread_mutex_t* mutex, int32_t* owner_pid, int32_t* generation,
                     int32_t* recovering, const char* what, int deadline_ms,
                     std::atomic<bool>* live_owner_diag_once) {
  constexpr int kSliceMs = 500;
  constexpr int kSlicesPerCycle = 10;  // 5 s per cycle
  const int32_t self = HostGetpid();
  const int32_t generation_at_entry =
      __atomic_load_n(generation, __ATOMIC_ACQUIRE);
  struct timespec started;
  clock_gettime(CLOCK_MONOTONIC, &started);
  auto elapsed_ms = [&] {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - started.tv_sec) * 1000 +
           (now.tv_nsec - started.tv_nsec) / 1000000;
  };
  auto deadline_passed = [&] {
    return deadline_ms >= 0 && elapsed_ms() >= deadline_ms;
  };
  for (;;) {
    // One cycle: sliced wait, watching for a recovery in progress.
    // A recovery in progress is waited on for at most one slice,
    // then the cycle re-evaluates: if the recoverer died mid-drain
    // (its pid is the recorded owner), the evaluation below takes
    // the recovery over instead of spinning on the flag forever.
    int recovering_wait_ms = 0;
    int generation_wait_ms = 0;
    const int32_t generation_at_cycle_start =
        __atomic_load_n(generation, __ATOMIC_ACQUIRE);
    for (int slice = 0; slice < kSlicesPerCycle; ++slice) {
      if (deadline_passed()) return ETIMEDOUT;
      if (recovering != nullptr &&
          __atomic_load_n(recovering, __ATOMIC_ACQUIRE) != 0) {
        if (recovering_wait_ms >= kSliceMs) break;
        HostSleepMs(100);
        recovering_wait_ms += 100;
        continue;
      }
      if (__atomic_load_n(generation, __ATOMIC_ACQUIRE) !=
          generation_at_cycle_start) {
        // A recovery was claimed (generation is bumped at claim
        // time, before the drain): stay out of trylock until the
        // two-slice drain has had time to finish, then
        // re-evaluate. This backs the recovering flag up for a
        // waiter whose flag check raced the flag being set. If
        // the recoverer died mid-drain, the evaluation below
        // takes the recovery over.
        if (generation_wait_ms >= 2 * kSliceMs) break;
        HostSleepMs(100);
        generation_wait_ms += 100;
        continue;
      }
      recovering_wait_ms = 0;
      generation_wait_ms = 0;
      // Clamp the slice to the caller's remaining budget: an
      // unclamped slice could overrun the overall deadline, and
      // the deadline is the contract bounded callers rely on.
      int slice_ms = kSliceMs;
      if (deadline_ms >= 0) {
        const int64_t remaining_ms = deadline_ms - elapsed_ms();
        if (remaining_ms <= 0) return ETIMEDOUT;
        if (remaining_ms < slice_ms) slice_ms = static_cast<int>(remaining_ms);
      }
      int result = LockMutexSlice(mutex, slice_ms);
      if (result == 0) {
        __atomic_store_n(owner_pid, self, __ATOMIC_RELEASE);
        // Generation's observation point: read after acquiring.
        // A change means the mutex was reinitialised while this
        // caller waited, so any state read before the wait must
        // be re-validated now that the mutex is held: the lease
        // ctor re-checks Revoked() after locking, Attach checks
        // Revoked() under the lock before RegistryAdd, and the
        // registry reads its entries under the lock. The
        // recovering flag + drain are the safety mechanism; the
        // generation is the evidence that re-validation is due,
        // and this diagnostic names the reinitialisation.
        const int32_t generation_now =
            __atomic_load_n(generation, __ATOMIC_ACQUIRE);
        if (generation_now != generation_at_entry) {
          char buffer[192];
          snprintf(buffer, sizeof(buffer),
                   "gesher: revocable %s mutex was reinitialised while "
                   "waiting (generation %d)\n",
                   what, generation_now);
          RegistryDiag(buffer);
        }
        return 0;
      }
      if (result != ETIMEDOUT) return result;
    }
    if (deadline_passed()) return ETIMEDOUT;
    int32_t owner = __atomic_load_n(owner_pid, __ATOMIC_ACQUIRE);
    if (owner <= 0) {
      // Unknown owner after a full cycle: re-check after one
      // slice, not a second full cycle, so a bounded caller (the
      // revoke drain) keeps enough budget to recover and proceed.
      // Still unknown after the re-check means >=5.5 s with no
      // owner recorded — no live holder stays in the
      // acquire-to-store or clear-before-unlock window that long.
      int recheck_ms = kSliceMs;
      if (deadline_ms >= 0) {
        const int64_t remaining_ms = deadline_ms - elapsed_ms();
        if (remaining_ms <= 0) return ETIMEDOUT;
        if (remaining_ms < recheck_ms) recheck_ms = static_cast<int>(remaining_ms);
      }
      HostSleepMs(recheck_ms);
      owner = __atomic_load_n(owner_pid, __ATOMIC_ACQUIRE);
      if (deadline_passed()) return ETIMEDOUT;
    }
    if (owner > 0 && !OwnerDead(owner)) {
      // Live owner: keep waiting, never fail open. A holder
      // descheduled mid-section resumes in milliseconds; a stopped
      // or wedged owner is waited out until it dies or finishes.
      if (!live_owner_diag_once->exchange(true, std::memory_order_relaxed)) {
        char buffer[192];
        snprintf(buffer, sizeof(buffer),
                 "gesher: revocable %s lock held by live owner pid %d; waiting\n",
                 what, owner);
        RegistryDiag(buffer);
      }
      continue;
    }
    // Dead owner (or unknown across a cycle + slice re-check):
    // claim recovery
    // atomically. Two waiters timing out together must not both
    // reinitialise — the second reinit could land after the first
    // waiter already holds the reinitialised mutex, breaking
    // mutual exclusion.
    int32_t expected = owner;
    if (!__atomic_compare_exchange_n(owner_pid, &expected, self, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      continue;  // Another recoverer won; go back to the sliced wait.
    }
    // Re-check after winning: the old owner must still be dead and
    // the claim still ours before touching the mutex.
    if (__atomic_load_n(owner_pid, __ATOMIC_ACQUIRE) != self ||
        (owner > 0 && !OwnerDead(owner))) {
      // Release the claim before waiting again: leaving our own
      // pid recorded would make the sliced wait treat us as the
      // live owner and wait on ourselves indefinitely. Clear it
      // only if it is still ours — another waiter may already
      // have taken over the claim.
      int32_t ours = self;
      __atomic_compare_exchange_n(owner_pid, &ours, 0, false,
                                  __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
      continue;
    }
    char buffer[224];
    snprintf(buffer, sizeof(buffer),
             "gesher: revocable %s owner %d is dead; reinitialising its mutex\n",
             what, owner);
    RegistryDiag(buffer);
    if (recovering != nullptr) {
      __atomic_store_n(recovering, 1, __ATOMIC_RELEASE);
    }
    // Bump generation at claim time, before the drain, so
    // waiters can see the recovery in progress and stay out of
    // trylock until the reinit is done (backs the recovering
    // flag up for a waiter whose flag check raced the set).
    __atomic_add_fetch(generation, 1, __ATOMIC_RELEASE);
    // Recovery is in flight from here: no deadline check until
    // the reinitialised mutex has been taken or recovery has
    // failed, so a bounded caller never abandons a half-done
    // reinitialisation.
    // Drain waiters parked in a slice before reinitialising the
    // mutex under them: two slices, so a waiter whose slice
    // started just before the recovering flag was set has also
    // exited its slice (a one-slice drain leaves that boundary
    // waiter parked across the reinit).
    HostSleepMs(2 * kSliceMs);
    InitPsharedMutex(mutex);  // Mutex only; the rest is preserved.
    if (recovering != nullptr) {
      __atomic_store_n(recovering, 0, __ATOMIC_RELEASE);
    }
    int result = LockMutexSlice(mutex, kSliceMs * kSlicesPerCycle);
    if (result == 0) {
      __atomic_store_n(owner_pid, self, __ATOMIC_RELEASE);
      return 0;
    }
    // Do not leave our pid recorded as owner of a mutex we do
    // not hold — but clear it only if it is still ours: another
    // waiter may have taken the reinitialised mutex and recorded
    // itself while our lock attempt was timing out.
    int32_t ours = self;
    __atomic_compare_exchange_n(owner_pid, &ours, 0, false,
                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    return result == ETIMEDOUT ? EIO : result;  // Recovery itself failed.
  }
}

void UnlockWithRecovery(pthread_mutex_t* mutex, int32_t* owner_pid) {
  __atomic_store_n(owner_pid, 0, __ATOMIC_RELEASE);
  pthread_mutex_unlock(mutex);
}

int LockRegistry(SharedRegistry* reg) {
  // First-lock bracket, once per process: names the registry mutex
  // as the hang site when "locking" prints without "locked".
  static std::atomic<bool> bracketed{false};
  const bool bracket = !bracketed.exchange(true, std::memory_order_relaxed);
  if (bracket) RegistryDiag("gesher: revocable registry locking\n");
  static std::atomic<bool> live_owner_printed{false};
  const int result = LockWithRecovery(&reg->mutex, &reg->owner_pid,
                                      &reg->generation, &reg->recovering,
                                      "registry", -1, &live_owner_printed);
  if (result == 0 && bracket) RegistryDiag("gesher: revocable registry locked\n");
  return result;
}

void UnlockRegistry(SharedRegistry* reg) {
  UnlockWithRecovery(&reg->mutex, &reg->owner_pid);
}

SharedRegistry* Registry() {
  static SharedRegistry* registry = [] {
    RegistryDiag("gesher: revocable registry init: enter\n");
    using ShmOpenFn = int (*)(const char*, int, mode_t);
    static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
    // O_EXCL makes exactly one process the first creator; racing
    // creators would both memset + InitPsharedMutex with no
    // inter-process lock. The loser opens the existing segment and
    // waits for the creator to publish the magic below.
    int fd = shm_open_fn("/gesher-revocable-registry-v3",
                         O_RDWR | O_CREAT | O_EXCL, 0600);
    const bool creator = fd >= 0;
    if (!creator) {
      fd = shm_open_fn("/gesher-revocable-registry-v3", O_RDWR, 0600);
    }
    if (fd < 0) return static_cast<SharedRegistry*>(nullptr);
    using FtruncateFn = int (*)(int, off_t);
    static FtruncateFn ftruncate_fn = host::Resolve<FtruncateFn>("ftruncate");
    ftruncate_fn(fd, sizeof(SharedRegistry));
    // Host mmap, never gesher's: guest mmap consults FdIsRevocable ->
    // RegistryLookup -> Registry(), so mapping the registry through it
    // re-enters this in-progress static initialisation and aborts in
    // __cxa_guard_acquire. Internal shm views bypass guest policy.
    void* view = host::mmap()(nullptr, sizeof(SharedRegistry), PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);
    host::close()(fd);
    if (view == MAP_FAILED) return static_cast<SharedRegistry*>(nullptr);
    auto* reg = static_cast<SharedRegistry*>(view);
    // First creator initializes; the magic store publishes last. A
    // non-creator never reinitialises: it waits (bounded, below) for
    // the creator to publish the magic and fails closed if it never
    // appears.
    if (creator) {
      memset(reg, 0, sizeof(*reg));
      InitPsharedMutex(&reg->mutex);
      __atomic_store_n(&reg->magic, kRegistryMagic, __ATOMIC_RELEASE);
      RegistryDiag("gesher: revocable registry init: created\n");
    } else if (reg->magic != kRegistryMagic) {
      // Another process won creation and may still be initialising:
      // wait for it to publish the magic. A segment whose creator
      // died before publishing never gains it; bound the wait and
      // fail closed (nullptr) rather than reinitialise under a live
      // creator. 5 s is far beyond a memset + mutex init.
      for (int waited_ms = 0;
           __atomic_load_n(&reg->magic, __ATOMIC_ACQUIRE) != kRegistryMagic;
           waited_ms += 10) {
        if (waited_ms >= 5000) return static_cast<SharedRegistry*>(nullptr);
        HostSleepMs(10);
      }
    } else {
      RegistryDiag("gesher: revocable registry init: existing\n");
    }
    return reg;
  }();
  return registry;
}

bool RegistryLookup(int64_t dev, uint64_t ino, char group_out[33]) {
  SharedRegistry* reg = Registry();
  if (reg == nullptr) return false;
  if (LockRegistry(reg) != 0) return false;
  bool found = false;
  for (auto& entry : reg->entries) {
    if (entry.refs > 0 && entry.dev == dev && entry.ino == ino) {
      memcpy(group_out, entry.group, 33);
      found = true;
      break;
    }
  }
  UnlockRegistry(reg);
  return found;
}

bool RegistryAdd(int64_t dev, uint64_t ino, const char* group) {
  SharedRegistry* reg = Registry();
  if (reg == nullptr) return false;
  if (LockRegistry(reg) != 0) return false;
  bool ok = false;
  for (auto& entry : reg->entries) {
    if (entry.refs > 0 && entry.dev == dev && entry.ino == ino) {
      if (strcmp(entry.group, group) == 0) {
        entry.refs++;
        ok = true;
      }
      break;
    }
  }
  if (!ok) {
    for (auto& entry : reg->entries) {
      if (entry.refs == 0) {
        entry.dev = dev;
        entry.ino = ino;
        memcpy(entry.group, group, 33);
        entry.refs = 1;
        ok = true;
        break;
      }
    }
  }
  UnlockRegistry(reg);
  return ok;
}

}  // namespace

struct RevocableFileGroup {
  char id[33]{};
  int segment_fd = -1;
  SharedRevocation* view = nullptr;
  bool controller = false;
  // Live-owner diagnostic gate: once per process per group (the
  // registry's gate is a static, which is per-mutex there because
  // the registry mutex is a singleton).
  std::atomic<bool> live_owner_printed{false};

  ~RevocableFileGroup() {
    if (view != nullptr) host::munmap()(view, sizeof(SharedRevocation));
    if (segment_fd >= 0) host::close()(segment_fd);
    if (controller) {
      using ShmUnlinkFn = int (*)(const char*);
      static ShmUnlinkFn shm_unlink_fn = host::Resolve<ShmUnlinkFn>("shm_unlink");
      shm_unlink_fn(SegmentName(id).c_str());
    }
  }
  // The io_mutex critical section spans a host mmap (FileOperationLease
  // is held across it), so a legitimate hold can outlast the registry's
  // microseconds — still far under one 5 s cycle. Dead-owner recovery
  // is the registry's protocol; a bounded caller (the revoke drain)
  // keeps its deadline.
  int Lock(int timeout_ms = kLeaseDeadlineMillis) {
    // Name the group in diagnostics so group prints are
    // distinguishable from registry prints in a probe log.
    char what[64];
    snprintf(what, sizeof(what), "group %s", id);
    return LockWithRecovery(&view->io_mutex, &view->owner_pid, &view->generation,
                            &view->recovering, what, timeout_ms,
                            &live_owner_printed);
  }
  void Unlock() { UnlockWithRecovery(&view->io_mutex, &view->owner_pid); }
  bool Revoked() const { return view->revoked.load(std::memory_order_acquire) != 0; }
};

namespace {

std::mutex controllers_mutex;
std::unordered_map<uint64_t, std::shared_ptr<RevocableFileGroup>> controllers;
uint64_t next_controller = 0;

std::shared_ptr<RevocableFileGroup> Controller(uint64_t id) {
  std::lock_guard<std::mutex> lock(controllers_mutex);
  const auto found = controllers.find(id);
  return found == controllers.end() ? nullptr : found->second;
}

std::shared_ptr<RevocableFileGroup> OpenGroup(const char* id) {
  if (!ValidName(id)) {
    errno = EINVAL;
    return {};
  }
  auto group = std::make_shared<RevocableFileGroup>();
  std::memcpy(group->id, id, sizeof(group->id));
  using ShmOpenFn = int (*)(const char*, int, mode_t);
  static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
  // Read-write: consumers take io_mutex and record its owner, so the
  // segment must be writable by every process that locks it. The
  // revoked flag remains controller-written by protocol.
  group->segment_fd = shm_open_fn(SegmentName(id).c_str(), O_RDWR, 0600);
  if (group->segment_fd < 0) {
    errno = EPERM;  // retired before adoption
    return {};
  }
  void* view = host::mmap()(nullptr, sizeof(SharedRevocation), PROT_READ | PROT_WRITE,
                            MAP_SHARED, group->segment_fd, 0);
  if (view == MAP_FAILED) {
    FailWithLastError();
    return {};
  }
  group->view = static_cast<SharedRevocation*>(view);
  if (group->view->magic != kMagic || group->view->version != 2) {
    errno = EINVAL;
    return {};
  }
  return group;
}

// The group governing fd, or nullptr for an ordinary descriptor. The
// OFD's recorded id wins; otherwise the shared registry resolves an
// alias received from another process.
std::shared_ptr<RevocableFileGroup> GroupForFd(int fd) {
  std::shared_ptr<OpenFileDescription> ofd;
  if (LookupOfd(fd, &ofd)) {
    std::lock_guard<std::mutex> lock(ofd->mutex);
    if (ofd->revocation) return ofd->revocation;
    if (ofd->revocation_id[0] != '\0') {
      auto group = OpenGroup(ofd->revocation_id);
      if (group) ofd->revocation = group;
      return group;
    }
  }
  struct stat st;
  if (host::fstat()(fd, &st) < 0 || !S_ISREG(st.st_mode)) return nullptr;
  char group_id[33];
  if (!RegistryLookup(static_cast<int64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino),
                      group_id)) {
    return nullptr;
  }
  auto group = OpenGroup(group_id);
  if (group && LookupOfd(fd, &ofd)) {
    std::lock_guard<std::mutex> lock(ofd->mutex);
    if (!ofd->revocation) {
      ofd->revocation = group;
      if (ofd->revocation_id[0] == '\0') {
        memcpy(ofd->revocation_id, group_id, sizeof(ofd->revocation_id));
      }
    }
  }
  return group;
}

}  // namespace

uint64_t CreateRevocableFileGroup() {
  auto group = std::make_shared<RevocableFileGroup>();
  unsigned char random[16];
  arc4random_buf(random, sizeof(random));
  constexpr char digits[] = "0123456789abcdef";
  for (unsigned i = 0; i != sizeof(random); ++i) {
    group->id[i * 2] = digits[random[i] >> 4];
    group->id[i * 2 + 1] = digits[random[i] & 15];
  }
  using ShmOpenFn = int (*)(const char*, int, mode_t);
  static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
  group->segment_fd = shm_open_fn(SegmentName(group->id).c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
  if (group->segment_fd < 0) {
    FailWithLastError();
    return 0;
  }
  using FtruncateFn = int (*)(int, off_t);
  static FtruncateFn ftruncate_fn = host::Resolve<FtruncateFn>("ftruncate");
  if (ftruncate_fn(group->segment_fd, sizeof(SharedRevocation)) < 0) {
    FailWithLastError();
    return 0;
  }
  void* view = host::mmap()(nullptr, sizeof(SharedRevocation), PROT_READ | PROT_WRITE,
                            MAP_SHARED, group->segment_fd, 0);
  if (view == MAP_FAILED) {
    FailWithLastError();
    return 0;
  }
  group->view = static_cast<SharedRevocation*>(view);
  memset(static_cast<void*>(group->view), 0, sizeof(*group->view));
  InitPsharedMutex(&group->view->io_mutex);
  group->view->version = 2;
  group->view->revoked.store(0, std::memory_order_relaxed);
  __atomic_store_n(&group->view->magic, kMagic, __ATOMIC_RELEASE);
  group->controller = true;
  std::lock_guard<std::mutex> lock(controllers_mutex);
  if (next_controller == UINT64_MAX) {
    errno = EOVERFLOW;
    return 0;
  }
  const uint64_t id = ++next_controller;
  controllers.emplace(id, std::move(group));
  return id;
}

int AttachRevocableFileGroup(uint64_t controller, int fd) {
  auto group = Controller(controller);
  if (!group) return errno = EINVAL, -1;
  struct stat st;
  if (host::fstat()(fd, &st) < 0) return FailWithLastError();
  if (!S_ISREG(st.st_mode)) return errno = EINVAL, -1;
  std::shared_ptr<OpenFileDescription> ofd;
  if (!LookupOfd(fd, &ofd)) return errno = EBADF, -1;
  const int error = group->Lock(kLeaseDeadlineMillis);
  if (error) return errno = error, -1;
  struct Unlock {
    RevocableFileGroup* group;
    ~Unlock() { group->Unlock(); }
  } unlock{group.get()};
  if (group->Revoked()) return errno = EPERM, -1;
  std::lock_guard<std::mutex> lock(ofd->mutex);
  if (ofd->revocation_id[0] != '\0') return errno = EBUSY, -1;
  if (!RegistryAdd(static_cast<int64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino), group->id)) {
    return errno = EIO, -1;
  }
  memcpy(ofd->revocation_id, group->id, sizeof(ofd->revocation_id));
  ofd->revocation = group;
  return 0;
}

int RevokeFileGroup(uint64_t controller) {
  auto group = Controller(controller);
  if (!group) return errno = EINVAL, -1;
  group->view->revoked.store(1, std::memory_order_release);
  const int error = group->Lock(kRevokeDrainMillis);
  if (error) return errno = error, -1;
  group->Unlock();
  return 0;
}

void ReleaseRevocableFileGroup(uint64_t controller) {
  std::shared_ptr<RevocableFileGroup> retired;
  {
    std::lock_guard<std::mutex> lock(controllers_mutex);
    auto found = controllers.find(controller);
    if (found == controllers.end()) return;
    retired = std::move(found->second);
    controllers.erase(found);
  }
  retired->view->revoked.store(1, std::memory_order_release);
}

bool FdIsRevocable(int fd) { return GroupForFd(fd) != nullptr; }

FileOperationLease::FileOperationLease(int fd) {
  group_ = GroupForFd(fd);
  if (!group_) return;
  if (group_->Revoked()) {
    error_ = EPERM;
    return;
  }
  error_ = group_->Lock(kLeaseDeadlineMillis);
  if (error_) return;
  locked_ = true;
  if (group_->Revoked()) error_ = EPERM;
}

FileOperationLease::~FileOperationLease() {
  if (locked_) group_->Unlock();
}

int ReopenRevocableFileDescription(int fd, int flags) {
  FileOperationLease operation(fd);
  if (operation.Error()) return errno = operation.Error(), -1;
  if (!FdIsRevocable(fd)) return errno = EINVAL, -1;
  if ((flags & O_DIRECTORY) != 0) return errno = ENOTDIR, -1;
  if ((flags & O_DIRECT) != 0 && (flags & O_PATH) == 0) return errno = EINVAL, -1;
  if ((flags & O_NOATIME) != 0 && (flags & O_PATH) == 0) return errno = EOPNOTSUPP, -1;
  const int original = GetFileStatusFlags(fd);
  if (original < 0) return -1;
  const bool read = (flags & O_PATH) == 0 && (flags & O_ACCMODE) != O_WRONLY;
  const bool write = (flags & O_PATH) == 0 &&
                     ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC) != 0);
  if ((read && ((original & O_PATH) != 0 || (original & O_ACCMODE) == O_WRONLY)) ||
      (write && ((original & O_PATH) != 0 || (original & O_ACCMODE) == O_RDONLY)))
    return errno = EACCES, -1;
  char path[PATH_MAX];
  if (host::fcntl()(fd, 50 /* F_GETPATH */, path) < 0) return FailWithLastError();
  int open_flags = (flags & O_PATH) != 0 ? O_RDONLY
                   : read && write       ? O_RDWR
                   : write               ? O_WRONLY
                                         : O_RDONLY;
  if ((flags & O_CLOEXEC) != 0) open_flags |= O_CLOEXEC;
  if ((flags & O_NONBLOCK) != 0) open_flags |= O_NONBLOCK;
  if ((flags & O_DSYNC) != 0) open_flags |= O_DSYNC;
  int result = host::open()(path, open_flags);
  if (result < 0) return FailWithLastError();
  if ((flags & O_TRUNC) != 0 && (flags & O_PATH) == 0) {
    using FtruncateFn = int (*)(int, off_t);
    static FtruncateFn ftruncate_fn = host::Resolve<FtruncateFn>("ftruncate");
    if (ftruncate_fn(result, 0) < 0) {
      int saved = errno;
      host::close()(result);
      return errno = saved, -1;
    }
  }
  RegisterOfd(result, flags | ((flags & O_PATH) == 0 ? O_LARGEFILE : 0));
  std::shared_ptr<OpenFileDescription> source, target;
  if (LookupOfd(fd, &source) && LookupOfd(result, &target)) {
    std::lock_guard<std::mutex> lock(source->mutex);
    target->revocation = source->revocation;
    memcpy(target->revocation_id, source->revocation_id, sizeof(target->revocation_id));
  }
  return result;
}

void RevocableForkLock() { controllers_mutex.lock(); }
void RevocableForkUnlock() { controllers_mutex.unlock(); }

}  // namespace gesher
