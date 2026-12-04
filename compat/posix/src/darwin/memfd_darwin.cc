// gesher-base: memfd and its seals on Darwin. A memfd is an shm_open
// object unlinked at creation. Seals live in a small shared table (a
// named shm segment) keyed by (st_dev, st_ino), so every process holding
// the file sees the same seals, as Linux requires. (The Win32 backend
// stores seals in a file EA for the same reason.)
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <mutex>
#include <unordered_map>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

struct SealEntry {
  uint64_t dev;
  uint64_t ino;
  uint32_t seals;
  uint32_t writable_maps;  // MAP_SHARED writable mappings, all processes
};

constexpr int kMaxSealEntries = 256;
struct SealTable {
  SealEntry entries[kMaxSealEntries];
};

std::mutex g_local_mutex;
std::unordered_map<int, bool> g_memfd_fds;  // fd -> allow_sealing

SealTable* Table() {
  static SealTable* table = [] {
    // Host entry points only: gesher's mmap consults the revocable
    // registry and gesher's shm_open registers an OFD, so building this
    // table through the guest surface re-enters static initialisation
    // (Registry() -> mmap -> FdIsRevocable -> Registry()) and aborts in
    // __cxa_guard_acquire. Internal shm views bypass guest policy.
    using ShmOpenFn = int (*)(const char*, int, mode_t);
    static ShmOpenFn shm_open_fn = gesher::host::Resolve<ShmOpenFn>("shm_open");
    int fd = shm_open_fn("/gesher-memfd-seals", O_RDWR | O_CREAT, 0600);
    if (fd < 0) return static_cast<SealTable*>(nullptr);
    gesher::host::ftruncate()(fd, sizeof(SealTable));
    void* p = gesher::host::mmap()(nullptr, sizeof(SealTable), PROT_READ | PROT_WRITE,
                                   MAP_SHARED, fd, 0);
    gesher::host::close()(fd);
    return p == MAP_FAILED ? nullptr : static_cast<SealTable*>(p);
  }();
  return table;
}

bool KeyFor(gesher_handle file, uint64_t* dev, uint64_t* ino) {
  struct stat st;
  if (host::fstat()(file, &st) < 0) return false;
  *dev = static_cast<uint64_t>(st.st_dev);
  *ino = static_cast<uint64_t>(st.st_ino);
  return true;
}

SealEntry* FindEntry(SealTable* table, uint64_t dev, uint64_t ino, bool create) {
  SealEntry* empty = nullptr;
  for (SealEntry& entry : table->entries) {
    if (entry.dev == dev && entry.ino == ino && (entry.seals != 0 || entry.writable_maps != 0)) {
      return &entry;
    }
    if (entry.dev == 0 && entry.ino == 0 && empty == nullptr) empty = &entry;
  }
  if (!create || empty == nullptr) return nullptr;
  empty->dev = dev;
  empty->ino = ino;
  empty->seals = 0;
  empty->writable_maps = 0;
  return empty;
}

uint32_t SealsOf(gesher_handle file) {
  SealTable* table = Table();
  if (table == nullptr) return 0;
  uint64_t dev = 0, ino = 0;
  if (!KeyFor(file, &dev, &ino)) return 0;
  SealEntry* entry = FindEntry(table, dev, ino, false);
  return entry == nullptr ? 0 : entry->seals;
}

}  // namespace

bool InitMemfdSeals(gesher_handle file, bool allow_sealing) {
  SealTable* table = Table();
  if (table == nullptr) return false;
  uint64_t dev = 0, ino = 0;
  if (!KeyFor(file, &dev, &ino)) return false;
  SealEntry* entry = FindEntry(table, dev, ino, true);
  if (entry == nullptr) return false;
  if (!allow_sealing) entry->seals |= F_SEAL_SEAL;
  return true;
}

void RegisterMemfd(int fd) {
  std::lock_guard<std::mutex> lock(g_local_mutex);
  g_memfd_fds[fd] = true;
}

void ForgetMemfd(int fd) {
  std::lock_guard<std::mutex> lock(g_local_mutex);
  g_memfd_fds.erase(fd);
}

bool IsRegisteredMemfd(int fd) {
  std::lock_guard<std::mutex> lock(g_local_mutex);
  return g_memfd_fds.count(fd) != 0;
}

void RegisterMemfdIfSealed(int fd, gesher_handle file) {
  if (SealsOf(file) != 0) RegisterMemfd(fd);
}

void CopyMemfdRegistration(int from, int to) {
  std::lock_guard<std::mutex> lock(g_local_mutex);
  auto it = g_memfd_fds.find(from);
  if (it != g_memfd_fds.end()) {
    g_memfd_fds[to] = it->second;
  } else {
    g_memfd_fds.erase(to);
  }
}

bool FileHasMemfdSeals(gesher_handle file) { return SealsOf(file) != 0; }

int GetMemfdSeals(int fd) {
  if (!IsRegisteredMemfd(fd)) {
    errno = EINVAL;
    return -1;
  }
  return static_cast<int>(SealsOf(fd));
}

int AddMemfdSeals(int fd, unsigned seals) {
  if (!IsRegisteredMemfd(fd)) {
    errno = EINVAL;
    return -1;
  }
  SealTable* table = Table();
  uint64_t dev = 0, ino = 0;
  if (table == nullptr || !KeyFor(fd, &dev, &ino)) {
    errno = EINVAL;
    return -1;
  }
  SealEntry* entry = FindEntry(table, dev, ino, true);
  if (entry == nullptr) {
    errno = ENOMEM;
    return -1;
  }
  if (entry->seals & F_SEAL_SEAL) {
    errno = EPERM;
    return -1;
  }
  if ((seals & F_SEAL_WRITE) && entry->writable_maps > 0) {
    errno = EBUSY;
    return -1;
  }
  if (seals & F_SEAL_EXEC) {
    // Sealing exec bits on an executable memfd also seals writes (W^X).
    struct stat st;
    if (host::fstat()(fd, &st) == 0 && (st.st_mode & 0111)) {
      if (entry->writable_maps > 0) {
        errno = EBUSY;
        return -1;
      }
      seals |= F_SEAL_WRITE;
    }
  }
  entry->seals |= seals;
  return 0;
}

int MemfdWriteHandleError(gesher_handle file, bool at_position, uint64_t offset,
                          uint64_t length, bool append) {
  uint32_t seals = SealsOf(file);
  if (seals == 0) return 0;
  if (seals & F_SEAL_WRITE) return EPERM;
  if (seals & F_SEAL_FUTURE_WRITE) return 0;  // existing writers keep writing
  if (seals & F_SEAL_GROW) {
    struct stat st;
    if (host::fstat()(file, &st) < 0) return 0;
    uint64_t pos = at_position ? static_cast<uint64_t>(host::lseek()(file, 0, SEEK_CUR)) : offset;
    if (append) pos = static_cast<uint64_t>(st.st_size);
    if (pos + length > static_cast<uint64_t>(st.st_size)) return EPERM;
  }
  return 0;
}

int MemfdWriteError(int fd, bool at_position, uint64_t offset, uint64_t length) {
  if (!IsRegisteredMemfd(fd)) return 0;
  return MemfdWriteHandleError(fd, at_position, offset, length, IsAppendMode(fd));
}

int MemfdResizeHandleError(gesher_handle file, uint64_t new_size) {
  uint32_t seals = SealsOf(file);
  if (seals == 0) return 0;
  struct stat st;
  if (host::fstat()(file, &st) < 0) return 0;
  if (new_size < static_cast<uint64_t>(st.st_size) && (seals & F_SEAL_SHRINK)) return EPERM;
  if (new_size > static_cast<uint64_t>(st.st_size) && (seals & F_SEAL_GROW)) return EPERM;
  return 0;
}

int MemfdResizeError(int fd, uint64_t new_size) {
  if (!IsRegisteredMemfd(fd)) return 0;
  return MemfdResizeHandleError(fd, new_size);
}

int MemfdGrowHandleError(gesher_handle file, uint64_t end) {
  uint32_t seals = SealsOf(file);
  if ((seals & F_SEAL_GROW) == 0) return 0;
  struct stat st;
  if (host::fstat()(file, &st) < 0) return 0;
  return end > static_cast<uint64_t>(st.st_size) ? EPERM : 0;
}

int MemfdGrowError(int fd, uint64_t end) {
  if (!IsRegisteredMemfd(fd)) return 0;
  return MemfdGrowHandleError(fd, end);
}

int MemfdSharedMapHandleError(gesher_handle file, bool writable, bool* deny_write,
                              std::shared_ptr<void>* write_lease) {
  *deny_write = false;
  uint32_t seals = SealsOf(file);
  if (seals == 0) return 0;
  if (writable && (seals & F_SEAL_WRITE)) return EPERM;
  if (seals & F_SEAL_FUTURE_WRITE) {
    if (writable) return EPERM;
    *deny_write = true;
  }
  if (writable && write_lease != nullptr) {
    SealTable* table = Table();
    uint64_t dev = 0, ino = 0;
    if (table != nullptr && KeyFor(file, &dev, &ino)) {
      SealEntry* entry = FindEntry(table, dev, ino, true);
      if (entry != nullptr) {
        entry->writable_maps++;
        *write_lease = std::shared_ptr<void>(entry, [](void* p) {
          static_cast<SealEntry*>(p)->writable_maps--;
        });
      }
    }
  }
  return 0;
}

int MemfdSharedMapError(int fd, bool writable, bool* deny_write,
                        std::shared_ptr<void>* write_lease) {
  if (!IsRegisteredMemfd(fd)) {
    *deny_write = false;
    return 0;
  }
  return MemfdSharedMapHandleError(fd, writable, deny_write, write_lease);
}

void RenewMemfdWriteLeaseInChild(void*) {
  // Leases are table counters, not per-process locks; a forked child's
  // mappings keep the counter they inherited (the process slice revisits
  // fork bookkeeping).
}

}  // namespace gesher

extern "C" {

// shm_open is variadic, as on Linux and Darwin; the mode arrives only
// with O_CREAT (mode_t promotes to int in the variadic slot).
int shm_open(const char* name, int oflag, ...) {
  mode_t mode = 0;
  if (oflag & O_CREAT) {
    va_list ap;
    va_start(ap, oflag);
    mode = static_cast<mode_t>(va_arg(ap, int));
    va_end(ap);
  }
  using Fn = int (*)(const char*, int, mode_t);
  static Fn fn = gesher::host::Resolve<Fn>("shm_open");
  int fd = fn(name, oflag, mode);
  if (fd < 0) return gesher::FailWithLastError();
  gesher::RegisterOfd(fd, oflag & O_ACCMODE);
  return fd;
}

int shm_unlink(const char* name) {
  using Fn = int (*)(const char*);
  static Fn fn = gesher::host::Resolve<Fn>("shm_unlink");
  if (fn(name) < 0) return gesher::FailWithLastError();
  return 0;
}

int memfd_create(const char* name, unsigned int flags) {
  if (flags & MFD_HUGETLB) {
    errno = EINVAL;  // no huge pages on Darwin
    return -1;
  }
  if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL | MFD_EXEC)) {
    errno = EINVAL;
    return -1;
  }
  // A unique shm name; the file is unlinked before returning.
  char shm_name[64];
  for (int attempt = 0; attempt < 100; ++attempt) {
    snprintf(shm_name, sizeof(shm_name), "/gesher-memfd-%d-%d-%s", getpid(), attempt,
             name != nullptr ? name : "");
    int fd = ::shm_open(shm_name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
      if (errno == EEXIST) continue;
      return gesher::FailWithLastError();
    }
    ::shm_unlink(shm_name);
    if (flags & MFD_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
    gesher::RegisterOfd(fd, O_RDWR);
    gesher::RegisterMemfd(fd);
    // MFD_NOEXEC_SEAL implies sealing is allowed and seals the exec bits.
    gesher::InitMemfdSeals(fd, (flags & (MFD_ALLOW_SEALING | MFD_NOEXEC_SEAL)) != 0);
    if (flags & MFD_NOEXEC_SEAL) {
      gesher::host::fchmod()(fd, 0666);
      gesher::AddMemfdSeals(fd, F_SEAL_EXEC);
    } else if (flags & MFD_EXEC) {
      gesher::host::fchmod()(fd, 0777);
    }
    return fd;
  }
  errno = EEXIST;
  return -1;
}

}  // extern "C"

namespace gesher {
void MemfdForkLock() { g_local_mutex.lock(); }
void MemfdForkUnlock() { g_local_mutex.unlock(); }
}  // namespace gesher
