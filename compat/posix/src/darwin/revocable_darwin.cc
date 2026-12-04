// Revocation is a shared capability, not a flag attached to a recycled
// fd. Each group lives in a named shm segment (revoked flag plus a
// process-shared mutex) with a random name, so aliases in other
// processes open the same lifetime. A shared registry maps a file's
// (st_dev, st_ino) to its group: an fd received over SCM_RIGHTS or
// inherited across fork resolves to the same group as the sender's.
// Consumers can read the segment; only its controller writes it.
#include <gesher/revocable_file.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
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

struct SharedRevocation {
  uint64_t magic;
  uint32_t version;
  std::atomic<uint32_t> revoked;
  pthread_mutex_t io_mutex;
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
constexpr uint64_t kRegistryMagic = 0x3256455246485347ull;  // GSHFREV2
struct SharedRegistry {
  uint64_t magic;
  pthread_mutex_t mutex;
  // Pid of the process holding `mutex`, 0 when free. Lets a waiter
  // tell a dead owner (recoverable) from a slow one (wait). Also
  // the recovery claim: a waiter CASes it from the dead pid to its
  // own before reinitialising, so exactly one waiter recovers.
  int32_t owner_pid;
  // Bumped by each recovery. A waiter that acquires after the
  // generation moved knows the mutex was reinitialised under it.
  int32_t generation;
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

int LockMutex(pthread_mutex_t* mutex, int timeout_ms) {
  if (timeout_ms < 0) {
    return pthread_mutex_lock(mutex) == 0 ? 0 : EIO;
  }
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += timeout_ms / 1000;
  deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }
  int result = pthread_mutex_timedlock(mutex, &deadline);
  if (result == 0) return 0;
  return result == ETIMEDOUT ? ETIMEDOUT : EIO;
}

// Registry diagnostics go to fd 2 through host::write: this lock
// path runs on the guest mmap path, where stdio is guest-owned.
void RegistryDiag(const char* text) {
  host::write()(2, text, strlen(text));
}

// The registry mutex is process-shared and macOS has no robust
// mutexes: a process that dies holding it leaves it locked forever,
// and every later process blocks on its first file-backed mmap.
// Recovery protocol:
// - Waits are sliced (500 ms). Between slices the waiter re-reads
//   owner_pid, so no waiter stays parked in timedlock across a
//   reinitialisation for more than one slice.
// - A waiter that finds the recorded owner dead claims recovery
//   with a CAS on owner_pid (dead pid -> its own pid). Only the
//   CAS winner reinitialises: it waits one slice so waiters
//   parked in timedlock drain, then reinitialises the mutex in
//   place (the entries are never touched) and bumps `generation`.
// - A live owner is never stolen from: the waiter keeps retrying
//   while the owner is alive (EPERM counts as alive). Failing
//   open here would make RegistryLookup report "not revocable"
//   and silently drop revocation for that operation, so a
//   wedged-but-alive owner blocks instead. A dead owner's pid
//   recycled by an unrelated live process reads as a live owner
//   and blocks the same way; that is the accepted cost of never
//   stealing.
// - owner_pid <= 0 means the owner is mid-unlock (UnlockRegistry
//   clears it just before unlocking); the waiter just retries.
// The liveness probe goes through host::Resolve("kill"): the
// unqualified kill symbol is gesher's own guest definition
// (signal_darwin.cc), whose ProcessKill shim forwards sig 0
// correctly today but drags signal-subsystem init onto this
// lock path.
int LockRegistry(SharedRegistry* reg) {
  constexpr int kRegistryLockSliceMs = 500;
  // First-lock bracket, once per process: names the registry mutex
  // as the hang site when "locking" prints without "locked".
  static std::atomic<bool> bracketed{false};
  const bool bracket = !bracketed.exchange(true, std::memory_order_relaxed);
  if (bracket) RegistryDiag("gesher: revocable registry locking\n");
  using KillFn = int (*)(pid_t, int);
  static KillFn kill_fn = host::Resolve<KillFn>("kill");
  using UsleepFn = int (*)(useconds_t);
  static UsleepFn usleep_fn = host::Resolve<UsleepFn>("usleep");
  static std::atomic<bool> live_owner_printed{false};
  const int32_t generation_at_entry =
      __atomic_load_n(&reg->generation, __ATOMIC_ACQUIRE);
  bool claimed_recovery = false;
  for (;;) {
    int result = LockMutex(&reg->mutex, kRegistryLockSliceMs);
    if (result == 0) {
      __atomic_store_n(&reg->owner_pid, static_cast<int32_t>(getpid()),
                       __ATOMIC_RELEASE);
      if (bracket) RegistryDiag("gesher: revocable registry locked\n");
      const int32_t generation =
          __atomic_load_n(&reg->generation, __ATOMIC_ACQUIRE);
      if (generation != generation_at_entry) {
        char buf[160];
        int n = snprintf(
            buf, sizeof(buf),
            "gesher: revocable registry mutex was reinitialised while "
            "waiting (generation %d)\n",
            generation);
        if (n > 0) host::write()(2, buf, static_cast<size_t>(n));
      }
      return 0;
    }
    if (result != ETIMEDOUT) {
      // Do not leave our pid recorded as owner of a mutex we do
      // not hold.
      if (claimed_recovery) {
        __atomic_store_n(&reg->owner_pid, 0, __ATOMIC_RELEASE);
      }
      return result;
    }
    const int32_t owner = __atomic_load_n(&reg->owner_pid, __ATOMIC_ACQUIRE);
    if (owner <= 0) continue;  // owner mid-unlock; retry
    const int kill_result = kill_fn(owner, 0);
    const int kill_errno = errno;
    if (kill_result == 0 || kill_errno != ESRCH) {
      if (!live_owner_printed.exchange(true, std::memory_order_relaxed)) {
        char buf[160];
        int n = snprintf(buf, sizeof(buf),
                         "gesher: revocable registry lock held by live "
                         "owner pid %d; waiting\n",
                         owner);
        if (n > 0) host::write()(2, buf, static_cast<size_t>(n));
      }
      continue;
    }
    // The owner is dead. Claim recovery atomically: two waiters
    // timing out together must not both reinitialise.
    int32_t expected = owner;
    if (!__atomic_compare_exchange_n(&reg->owner_pid, &expected,
                                     static_cast<int32_t>(getpid()), false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      continue;  // another waiter claimed recovery; re-slice
    }
    claimed_recovery = true;
    {
      char buf[192];
      int n = snprintf(buf, sizeof(buf),
                       "gesher: revocable registry owner %d is dead "
                       "(kill: ESRCH); reinitialising its mutex\n",
                       owner);
      if (n > 0) host::write()(2, buf, static_cast<size_t>(n));
    }
    // Drain waiters parked in timedlock (at most one slice each)
    // before reinitialising the mutex under them.
    if (usleep_fn != nullptr) {
      usleep_fn(static_cast<useconds_t>((kRegistryLockSliceMs + 100) * 1000));
    }
    InitPsharedMutex(&reg->mutex);
    __atomic_add_fetch(&reg->generation, 1, __ATOMIC_RELEASE);
    // Loop: the next slice locks the reinitialised mutex.
    // owner_pid already holds our pid from the CAS, so no other
    // waiter can claim recovery in between.
  }
}

void UnlockRegistry(SharedRegistry* reg) {
  __atomic_store_n(&reg->owner_pid, 0, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&reg->mutex);
}

SharedRegistry* Registry() {
  static SharedRegistry* registry = [] {
    RegistryDiag("gesher: revocable registry init: enter\n");
    using ShmOpenFn = int (*)(const char*, int, mode_t);
    static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
    int fd = shm_open_fn("/gesher-revocable-registry-v2", O_RDWR | O_CREAT, 0600);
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
    // segment from an older layout (or a poisoned one) fails the
    // magic check and is reinitialised here.
    if (reg->magic != kRegistryMagic) {
      memset(reg, 0, sizeof(*reg));
      InitPsharedMutex(&reg->mutex);
      __atomic_store_n(&reg->magic, kRegistryMagic, __ATOMIC_RELEASE);
      RegistryDiag("gesher: revocable registry init: created\n");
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

  ~RevocableFileGroup() {
    if (view != nullptr) munmap(view, sizeof(SharedRevocation));
    if (segment_fd >= 0) host::close()(segment_fd);
    if (controller) {
      using ShmUnlinkFn = int (*)(const char*);
      static ShmUnlinkFn shm_unlink_fn = host::Resolve<ShmUnlinkFn>("shm_unlink");
      shm_unlink_fn(SegmentName(id).c_str());
    }
  }
  int Lock(int timeout_ms = -1) { return LockMutex(&view->io_mutex, timeout_ms); }
  void Unlock() { pthread_mutex_unlock(&view->io_mutex); }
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
  group->segment_fd = shm_open_fn(SegmentName(id).c_str(), O_RDONLY, 0600);
  if (group->segment_fd < 0) {
    errno = EPERM;  // retired before adoption
    return {};
  }
  void* view = host::mmap()(nullptr, sizeof(SharedRevocation), PROT_READ, MAP_SHARED,
                            group->segment_fd, 0);
  if (view == MAP_FAILED) {
    FailWithLastError();
    return {};
  }
  group->view = static_cast<SharedRevocation*>(view);
  if (group->view->magic != kMagic || group->view->version != 1) {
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
  group->view->version = 1;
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
  const int error = group->Lock();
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
  error_ = group_->Lock();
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
