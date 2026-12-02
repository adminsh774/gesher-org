// gesher-base: fcntl record locks on Darwin. Linux has two kinds — POSIX
// locks (owned by the process, released by any close of the file) and OFD
// locks (owned by the open file description) — and they conflict with each
// other. Darwin's native fcntl locks are POSIX locks, so this registry
// arbitrates both kinds in-process (OFD-vs-OFD conflicts exist only here)
// and mirrors the union of this process's locks into native locks for
// cross-process arbitration. (The Win32 backend's record_lock_* files do
// the same job over named mutexes and shared sections; Darwin needs far
// less machinery.)
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <condition_variable>
#include <map>
#include <mutex>
#include <vector>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

struct FileKey {
  uint64_t dev;
  uint64_t ino;
  bool operator<(const FileKey& other) const {
    return dev < other.dev || (dev == other.dev && ino < other.ino);
  }
};

struct LockEntry {
  int64_t start;             // first byte
  int64_t end;               // one past the last byte; INT64_MAX = to EOF
  short type;                // F_RDLCK / F_WRLCK
  bool ofd;                  // OFD lock (owner set) vs POSIX lock
  std::shared_ptr<OpenFileDescription> owner;  // OFD locks only
};

struct FileLocks {
  std::vector<LockEntry> locks;
  int anchor_fd = -1;  // fd holding this process's native mirror locks
};

std::mutex g_mutex;
std::condition_variable g_changed;
std::map<FileKey, FileLocks> g_files;

bool RangesOverlap(int64_t a_start, int64_t a_end, int64_t b_start, int64_t b_end) {
  return a_start < b_end && b_start < a_end;
}

bool Conflicts(short a, short b) { return a == F_WRLCK || b == F_WRLCK; }

// The conflicting entry for a prospective lock, or nullptr. `self` is the
// OFD owner for OFD locks (its own locks never conflict), nullptr for
// POSIX locks (the process's own POSIX locks never conflict either).
const LockEntry* FindConflict(const FileLocks& file, int64_t start, int64_t end, short type,
                              bool ofd, const OpenFileDescription* self) {
  for (const LockEntry& entry : file.locks) {
    if (!RangesOverlap(start, end, entry.start, entry.end)) continue;
    if (!Conflicts(type, entry.type)) continue;
    if (ofd && entry.ofd && entry.owner.get() == self) continue;
    if (!ofd && !entry.ofd) continue;
    return &entry;
  }
  return nullptr;
}

// Darwin's struct flock (sys/fcntl.h), for native lock calls.
struct HostFlock {
  off_t l_start;
  off_t l_len;
  pid_t l_pid;
  short l_type;
  short l_whence;
};

int HostLock(int fd, short type, int64_t start, int64_t end) {
  HostFlock flock{};
  flock.l_type = type;
  flock.l_whence = SEEK_SET;
  flock.l_start = static_cast<off_t>(start);
  flock.l_len = end == INT64_MAX ? 0 : static_cast<off_t>(end - start);
  return host::fcntl()(fd, F_SETLK, &flock);
}

// Re-mirrors the union of this process's locks on the file into native
// locks. Caller holds g_mutex.
void MirrorNative(FileLocks& file) {
  if (file.anchor_fd < 0) return;
  HostLock(file.anchor_fd, F_UNLCK, 0, INT64_MAX);
  for (const LockEntry& entry : file.locks) {
    HostLock(file.anchor_fd, entry.type, entry.start, entry.end);
  }
}

// Detects a cross-process conflict via a native F_GETLK probe on the
// anchor fd. Returns the conflicting pid, 0 for none, -1 on error.
pid_t NativeConflict(FileLocks& file, int64_t start, int64_t end, short type) {
  if (file.anchor_fd < 0) return 0;
  HostFlock flock{};
  flock.l_type = type;
  flock.l_whence = SEEK_SET;
  flock.l_start = static_cast<off_t>(start);
  flock.l_len = end == INT64_MAX ? 0 : static_cast<off_t>(end - start);
  if (host::fcntl()(file.anchor_fd, F_GETLK, &flock) < 0) return -1;
  if (flock.l_type == F_UNLCK) return 0;
  return flock.l_pid;
}

// Adds, converts or removes locks for one owner over [start, end).
void ApplyLock(FileLocks& file, int64_t start, int64_t end, short type, bool ofd,
               const std::shared_ptr<OpenFileDescription>& owner) {
  std::vector<LockEntry> kept;
  for (const LockEntry& entry : file.locks) {
    bool mine = ofd ? (entry.ofd && entry.owner == owner) : !entry.ofd;
    if (!mine || !RangesOverlap(start, end, entry.start, entry.end)) {
      kept.push_back(entry);
      continue;
    }
    // Split the overlapped entry: keep the parts outside [start, end).
    if (entry.start < start) {
      LockEntry head = entry;
      head.end = start;
      kept.push_back(head);
    }
    if (entry.end > end) {
      LockEntry tail = entry;
      tail.start = end;
      kept.push_back(tail);
    }
  }
  if (type != F_UNLCK) {
    kept.push_back(LockEntry{start, end, type, ofd, owner});
  }
  file.locks = kept;
}

bool FileKeyFor(int fd, FileKey* key) {
  struct stat st;
  if (host::fstat()(fd, &st) < 0) {
    FailWithLastError();
    return false;
  }
  if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
    // Linux allows locks on regular files (and directories via OFD locks
    // on some filesystems); anything else is EBADF/EINVAL territory.
    // Darwin native locks accept more; be permissive and let the native
    // mirror decide.
  }
  key->dev = static_cast<uint64_t>(st.st_dev);
  key->ino = static_cast<uint64_t>(st.st_ino);
  return true;
}

// Normalizes a struct flock (Linux layout) to [start, end). False with
// errno set on a bad request.
bool NormalizeRange(int fd, const struct flock& flock, int64_t* start, int64_t* end) {
  int64_t base = 0;
  switch (flock.l_whence) {
    case SEEK_SET:
      base = 0;
      break;
    case SEEK_CUR: {
      off_t pos = host::lseek()(fd, 0, SEEK_CUR);
      if (pos < 0) {
        FailWithLastError();
        return false;
      }
      base = pos;
      break;
    }
    case SEEK_END: {
      struct stat st;
      if (host::fstat()(fd, &st) < 0) {
        FailWithLastError();
        return false;
      }
      base = st.st_size;
      break;
    }
    default:
      errno = EINVAL;
      return false;
  }
  int64_t s = base + flock.l_start;
  int64_t e;
  if (flock.l_len == 0) {
    e = INT64_MAX;
  } else if (flock.l_len > 0) {
    e = s + flock.l_len;
  } else {
    e = s;
    s = s + flock.l_len;
  }
  if (s < 0 || e < s) {
    errno = EINVAL;
    return false;
  }
  *start = s;
  *end = e;
  return true;
}

int DoLock(int fd, int cmd, struct flock* flock, bool ofd,
           volatile int32_t* interrupt = nullptr, int (*restart)(void*) = nullptr,
           void* restart_context = nullptr) {
  if (flock->l_type != F_RDLCK && flock->l_type != F_WRLCK && flock->l_type != F_UNLCK) {
    errno = EINVAL;
    return -1;
  }
  std::shared_ptr<OpenFileDescription> owner;
  if (ofd) {
    if (!LookupOfd(fd, &owner)) {
      int flags = GetFileStatusFlags(fd);
      if (flags < 0) return -1;
      RegisterOfd(fd, flags);
      LookupOfd(fd, &owner);
    }
  }
  // Write locks need a writable fd; read locks a readable one (Linux).
  if (flock->l_type != F_UNLCK) {
    int flags = GetFileStatusFlags(fd);
    if (flags < 0) return -1;
    int acc = flags & O_ACCMODE;
    if (flock->l_type == F_WRLCK && acc == O_RDONLY) {
      errno = EBADF;
      return -1;
    }
    if (flock->l_type == F_RDLCK && acc == O_WRONLY) {
      errno = EBADF;
      return -1;
    }
  }
  int64_t start = 0, end = 0;
  if (!NormalizeRange(fd, *flock, &start, &end)) return -1;
  FileKey key;
  if (!FileKeyFor(fd, &key)) return -1;
  bool blocking = cmd == F_SETLKW || cmd == F_OFD_SETLKW;
  bool query = cmd == F_GETLK || cmd == F_OFD_GETLK;

  std::unique_lock<std::mutex> lock(g_mutex);
  FileLocks& file = g_files[key];
  if (file.anchor_fd < 0) {
    file.anchor_fd = host::dup()(fd);
  }
  while (true) {
    const LockEntry* conflict =
        FindConflict(file, start, end, flock->l_type, ofd, owner.get());
    pid_t native_pid = 0;
    if (!conflict && flock->l_type != F_UNLCK) {
      // Our own native mirror must not count as a conflict: probe only
      // when the registry shows no lock of ours covering the range.
      bool ours = false;
      for (const LockEntry& entry : file.locks) {
        if (RangesOverlap(start, end, entry.start, entry.end)) ours = true;
      }
      if (!ours) native_pid = NativeConflict(file, start, end, flock->l_type);
    }
    if (query) {
      if (conflict) {
        flock->l_type = conflict->type;
        flock->l_whence = SEEK_SET;
        flock->l_start = conflict->start;
        flock->l_len = conflict->end == INT64_MAX ? 0 : conflict->end - conflict->start;
        flock->l_pid = conflict->ofd ? -1 : getpid();
      } else if (native_pid > 0) {
        // Report the native conflict's range via a fresh probe.
        HostFlock probe{};
        probe.l_type = flock->l_type;
        probe.l_whence = SEEK_SET;
        probe.l_start = static_cast<off_t>(start);
        probe.l_len = end == INT64_MAX ? 0 : static_cast<off_t>(end - start);
        host::fcntl()(file.anchor_fd, F_GETLK, &probe);
        flock->l_type = probe.l_type;
        flock->l_whence = SEEK_SET;
        flock->l_start = probe.l_start;
        flock->l_len = probe.l_len;
        flock->l_pid = probe.l_pid;
      } else {
        flock->l_type = F_UNLCK;
      }
      return 0;
    }
    if (!conflict && native_pid == 0) {
      ApplyLock(file, start, end, flock->l_type, ofd, owner);
      MirrorNative(file);
      g_changed.notify_all();
      return 0;
    }
    if (!blocking) {
      errno = EAGAIN;
      return -1;
    }
    // The lock was tried first (above): a signal already pending does not
    // fail a request that can be had now. While waiting, an interrupt ends
    // the wait: the handlers run with no lock held (restart), and their
    // verdict decides between EINTR and waiting on (SA_RESTART). The
    // request re-competes after a restart, as a restarted Linux lock
    // request re-queues.
    if (interrupt != nullptr && __atomic_load_n(interrupt, __ATOMIC_ACQUIRE) != 0) {
      __atomic_store_n(interrupt, 0, __ATOMIC_RELEASE);
      int keep_waiting = 0;
      if (restart != nullptr) {
        lock.unlock();
        keep_waiting = restart(restart_context);
        lock.lock();
      }
      if (!keep_waiting) {
        errno = EINTR;
        return -1;
      }
      continue;
    }
    // Block: registry changes wake us; cross-process changes are polled.
    g_changed.wait_for(lock, std::chrono::milliseconds(20));
  }
}

}  // namespace

// Called from ForgetOfd on every close: POSIX locks die with any close of
// the file; OFD locks die when their description's last fd closes.
void RecordLockOnClose(int fd, const std::shared_ptr<OpenFileDescription>& closing,
                       bool last_fd) {
  FileKey key;
  {
    struct stat st;
    if (host::fstat()(fd, &st) < 0) return;
    key.dev = static_cast<uint64_t>(st.st_dev);
    key.ino = static_cast<uint64_t>(st.st_ino);
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  auto it = g_files.find(key);
  if (it == g_files.end()) return;
  FileLocks& file = it->second;
  bool changed = false;
  std::vector<LockEntry> kept;
  for (const LockEntry& entry : file.locks) {
    if (!entry.ofd) {
      changed = true;  // any close releases the process's POSIX locks
      continue;
    }
    // The closing description's OFD locks die when this was its last fd.
    if (entry.owner == closing && last_fd) {
      changed = true;
      continue;
    }
    kept.push_back(entry);
  }
  if (changed) {
    file.locks = kept;
    MirrorNative(file);
    g_changed.notify_all();
  }
}

}  // namespace gesher

extern "C" int gesher_fcntl_lock(int fd, int cmd, struct flock* flock) {
  bool ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
  return gesher::DoLock(fd, cmd, flock, ofd);
}

// The interruptible blocking wait (gesher/record_locks.h): one snapshot of
// the caller's flock for the whole wait, as Linux copies it once; an
// unlock never waits.
extern "C" int gesher_fcntl_lock_wait(int fd, int command, void* lock,
                                      volatile int32_t* interrupt, int (*restart)(void*),
                                      void* context) {
  if (command != F_SETLKW && command != F_OFD_SETLKW) {
    errno = EINVAL;
    return -1;
  }
  if (lock == nullptr) {
    errno = EFAULT;
    return -1;
  }
  struct flock snapshot = *static_cast<struct flock*>(lock);
  const bool ofd = command == F_OFD_SETLKW;
  if (snapshot.l_type == F_UNLCK) {
    return gesher::DoLock(fd, ofd ? F_OFD_SETLK : F_SETLK, &snapshot, ofd);
  }
  return gesher::DoLock(fd, command, &snapshot, ofd, interrupt, restart, context);
}

namespace gesher {
void RecordLockForkLock() { g_mutex.lock(); }
void RecordLockForkUnlock() { g_mutex.unlock(); }
// POSIX locks are not inherited: the child starts with no locks, and the
// anchor fds holding the parent's native mirrors are closed (the parent
// keeps its own).
void RecordLockAfterFork() {
  for (auto& [key, entry] : g_files) {
    if (entry.anchor_fd >= 0) host::close()(entry.anchor_fd);
  }
  g_files.clear();
}
}  // namespace gesher
