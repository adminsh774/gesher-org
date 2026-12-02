// gesher-base: memory mapping on Darwin. Native mmap carries the
// semantics; this layer translates Linux flags, keeps the mapping
// registry /proc and the memfd seals need, and gives ART's JIT code cache
// a MAP_JIT arena: a PROT_WRITE|PROT_EXEC anonymous request becomes a
// MAP_JIT region whose write/execute toggle follows mprotect, as
// Apple Silicon requires (Hark's ART JIT design, 2026-12-01).
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <map>
#include <mutex>

#include "../internal.h"
#include "../binder_internal.h"
#include "../revocable_internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

extern "C" void pthread_jit_write_protect_np(int enabled);

namespace gesher {
namespace {

// Darwin host values (sys/mman.h); the shadow header speaks Linux's.
constexpr int kHostMapAnon = 0x1000;
constexpr int kHostMapJit = 0x0800;
constexpr int kHostMsSync = 0x0010;

struct Mapping {
  size_t length = 0;
  int prot = 0;
  int flags = 0;
  int fd = -1;  // pinned dup of the mapped fd, -1 for anonymous
  bool jit = false;
  bool deny_write = false;
  std::shared_ptr<void> write_lease;
};

std::mutex g_mutex;
std::map<uintptr_t, Mapping> g_mappings;  // base -> mapping (page-aligned)

size_t PageSize() {
  static size_t size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  return size;
}

uintptr_t AlignDown(uintptr_t addr) { return addr & ~(PageSize() - 1); }

// The mapping covering addr, or nullptr. Caller holds g_mutex.
Mapping* FindMapping(uintptr_t addr, uintptr_t* base = nullptr) {
  auto it = g_mappings.upper_bound(addr);
  if (it == g_mappings.begin()) return nullptr;
  --it;
  if (addr < it->first + it->second.length) {
    if (base != nullptr) *base = it->first;
    return &it->second;
  }
  return nullptr;
}

void RegisterMapping(void* addr, size_t length, int prot, int flags, int fd, bool jit,
                     bool deny_write, std::shared_ptr<void> lease) {
  Mapping mapping;
  mapping.length = length;
  mapping.prot = prot;
  mapping.flags = flags;
  mapping.fd = fd;
  mapping.jit = jit;
  mapping.deny_write = deny_write;
  mapping.write_lease = lease;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_mappings[reinterpret_cast<uintptr_t>(addr)] = mapping;
}

// Removes [addr, addr+length) from the registry, splitting entries.
// Caller holds g_mutex.
void UnregisterRange(uintptr_t addr, size_t length) {
  uintptr_t end = addr + length;
  std::map<uintptr_t, Mapping> kept;
  for (auto& [base, mapping] : g_mappings) {
    uintptr_t map_end = base + mapping.length;
    if (map_end <= addr || base >= end) {
      kept[base] = mapping;
      continue;
    }
    if (base < addr) {
      Mapping head = mapping;
      head.length = addr - base;
      kept[base] = head;
    }
    if (map_end > end) {
      Mapping tail = mapping;
      tail.length = map_end - end;
      kept[end] = tail;
    }
    if (mapping.fd >= 0 && base >= addr && map_end <= end) {
      host::close()(mapping.fd);
    }
  }
  g_mappings = kept;
}

int HostProt(int prot) { return prot & (PROT_READ | PROT_WRITE | PROT_EXEC); }

}  // namespace

bool MappedFileWritable(const void* address) {
  std::lock_guard<std::mutex> lock(g_mutex);
  Mapping* mapping = FindMapping(reinterpret_cast<uintptr_t>(address));
  if (mapping == nullptr || mapping->fd < 0) return false;
  return (GetFileStatusFlags(mapping->fd) & O_ACCMODE) == O_RDWR;
}

int MappedViewPrivate(const void* address) {
  std::lock_guard<std::mutex> lock(g_mutex);
  Mapping* mapping = FindMapping(reinterpret_cast<uintptr_t>(address));
  if (mapping == nullptr) return -1;
  return (mapping->flags & MAP_PRIVATE) ? 1 : 0;
}

bool RetryAfterMadvise(uintptr_t, uintptr_t) {
  // Darwin's madvise is atomic with respect to faults; no race to retry.
  return false;
}

}  // namespace gesher

extern "C" {

void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset) {
  if (length == 0) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  bool anonymous = (flags & MAP_ANONYMOUS) != 0;
  bool shared = (flags & MAP_SHARED) != 0;
  bool fixed = (flags & MAP_FIXED) != 0;
  if ((flags & MAP_FIXED_NOREPLACE) && addr != nullptr) {
    // Linux: fail if the range is occupied.
    std::lock_guard<std::mutex> lock(gesher::g_mutex);
    if (gesher::FindMapping(reinterpret_cast<uintptr_t>(addr)) != nullptr) {
      errno = EEXIST;
      return MAP_FAILED;
    }
    fixed = true;
  }
  bool jit = anonymous && (prot & PROT_EXEC) && (prot & PROT_WRITE);
  int host_flags = shared ? MAP_SHARED : MAP_PRIVATE;
  if (fixed) host_flags |= MAP_FIXED;
  if (anonymous) host_flags |= gesher::kHostMapAnon;
  if (jit) host_flags |= gesher::kHostMapJit;

  // mmap of a binder fd is the receive buffer (binder_internal.h): an
  // anonymous mapping the broker's transactions are copied into.
  const bool binder_mapping = !anonymous && gesher::IsBinderFd(fd);
  if (binder_mapping && !gesher::BinderFdOwnedHere(fd)) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  if (binder_mapping) {
    anonymous = true;
    host_flags |= gesher::kHostMapAnon;
  }

  bool deny_write = false;
  std::shared_ptr<void> lease;
  int pinned_fd = -1;
  if (!anonymous) {
    struct stat st;
    if (gesher::host::fstat()(fd, &st) < 0) {
      gesher::FailWithLastError();
      return MAP_FAILED;
    }
    if (!S_ISREG(st.st_mode) && !S_ISCHR(st.st_mode)) {
      errno = ENODEV;
      return MAP_FAILED;
    }
    int status = gesher::GetFileStatusFlags(fd);
    if (status < 0) return MAP_FAILED;
    if (shared && (prot & PROT_WRITE) && (status & O_ACCMODE) == O_RDONLY) {
      errno = EACCES;
      return MAP_FAILED;
    }
    if (gesher::FdIsRevocable(fd) && shared && (prot & PROT_WRITE) != 0) {
      errno = ENODEV;
      return MAP_FAILED;
    }
    gesher::FileOperationLease revocable_lease(fd);
    if (revocable_lease.Error()) {
      errno = revocable_lease.Error();
      return MAP_FAILED;
    }
    if (shared) {
      int error = gesher::MemfdSharedMapError(fd, (prot & PROT_WRITE) != 0, &deny_write, &lease);
      if (error != 0) {
        errno = error;
        return MAP_FAILED;
      }
    }
    pinned_fd = gesher::host::dup()(fd);
    if (pinned_fd < 0) {
      gesher::FailWithLastError();
      return MAP_FAILED;
    }
  }

  int host_prot = gesher::HostProt(prot);
  if (jit) host_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
  void* result = gesher::host::mmap()(addr, length, host_prot, host_flags, anonymous ? -1 : fd, offset);
  if (result == MAP_FAILED) {
    if (pinned_fd >= 0) gesher::host::close()(pinned_fd);
    gesher::FailWithLastError();
    return MAP_FAILED;
  }
  if (jit) {
    // Start executable; mprotect(PRO...WRITE without EXEC) toggles writes on.
    pthread_jit_write_protect_np(1);
  }
  gesher::RegisterMapping(result, length, prot, flags, pinned_fd, jit, deny_write, lease);
  if (binder_mapping) gesher::SetBinderMapping(fd, result, length);
  return result;
}

void* mmap64(void* addr, size_t length, int prot, int flags, int fd, off_t offset) {
  return mmap(addr, length, prot, flags, fd, offset);
}

int munmap(void* addr, size_t length) {
  if (gesher::host::munmap()(addr, length) < 0) return gesher::FailWithLastError();
  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  gesher::UnregisterRange(gesher::AlignDown(reinterpret_cast<uintptr_t>(addr)), length);
  return 0;
}

int mprotect(void* addr, size_t length, int prot) {
  {
    std::lock_guard<std::mutex> lock(gesher::g_mutex);
    gesher::Mapping* mapping = gesher::FindMapping(reinterpret_cast<uintptr_t>(addr));
    if (mapping != nullptr && mapping->jit) {
      // The toggle is per-thread: write-without-exec enables writes for
      // this thread; exec-without-write restores execution.
      pthread_jit_write_protect_np((prot & PROT_WRITE) && !(prot & PROT_EXEC) ? 0 : 1);
      mapping->prot = prot;
      return 0;
    }
    if (mapping != nullptr && mapping->deny_write && (prot & PROT_WRITE)) {
      errno = EPERM;
      return -1;
    }
  }
  if (gesher::host::mprotect()(addr, length, gesher::HostProt(prot)) < 0) return gesher::FailWithLastError();
  {
    // Record the new protection only once the host call has succeeded;
    // recording it first would leave the registry describing a protection
    // the mapping does not have when the host call fails.
    std::lock_guard<std::mutex> lock(gesher::g_mutex);
    gesher::Mapping* mapping = gesher::FindMapping(reinterpret_cast<uintptr_t>(addr));
    if (mapping != nullptr) mapping->prot = prot;
  }
  return 0;
}

int madvise(void* addr, size_t length, int advice) {
  int host_advice;
  switch (advice) {
    case MADV_NORMAL: host_advice = 0; break;
    case MADV_RANDOM: host_advice = 1; break;
    case MADV_SEQUENTIAL: host_advice = 2; break;
    case MADV_WILLNEED: host_advice = 3; break;
    case MADV_DONTNEED: host_advice = 4; break;
    case MADV_FREE: host_advice = 5; break;  // Darwin MADV_FREE
    case MADV_REMOVE:
    case MADV_DONTFORK:
    case MADV_DOFORK:
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
      return 0;  // no Darwin equivalent; Linux treats these as hints
    default:
      errno = EINVAL;
      return -1;
  }
  if (gesher::host::madvise()(addr, length, host_advice) < 0) return gesher::FailWithLastError();
  return 0;
}

int msync(void* addr, size_t length, int flags) {
  int host_flags = 0;
  if (flags & MS_ASYNC) host_flags |= MS_ASYNC;
  if (flags & MS_INVALIDATE) host_flags |= MS_INVALIDATE;
  if (flags & MS_SYNC) host_flags |= gesher::kHostMsSync;
  if (gesher::host::msync()(addr, length, host_flags) < 0) return gesher::FailWithLastError();
  return 0;
}

int mincore(void* addr, size_t length, unsigned char* vec) {
  using Fn = int (*)(void*, size_t, char*);
  static Fn fn = gesher::host::Resolve<Fn>("mincore");
  if (fn(addr, length, reinterpret_cast<char*>(vec)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int mlock(const void* addr, size_t length) {
  if (gesher::host::mlock()(addr, length) < 0) return gesher::FailWithLastError();
  return 0;
}

int munlock(const void* addr, size_t length) {
  if (gesher::host::munlock()(addr, length) < 0) return gesher::FailWithLastError();
  return 0;
}

int munlockall(void) {
  if (gesher::host::munlockall()() < 0) return gesher::FailWithLastError();
  return 0;
}

void* mremap(void* old_address, size_t old_size, size_t new_size, int flags, ...) {
  void* new_address = nullptr;
  if (flags & MREMAP_FIXED) {
    va_list ap;
    va_start(ap, flags);
    new_address = va_arg(ap, void*);
    va_end(ap);
  }
  if (!(flags & MREMAP_MAYMOVE) && !(flags & MREMAP_FIXED)) {
    errno = EINVAL;
    return MAP_FAILED;
  }
  gesher::Mapping snapshot;
  {
    std::lock_guard<std::mutex> lock(gesher::g_mutex);
    gesher::Mapping* mapping = gesher::FindMapping(reinterpret_cast<uintptr_t>(old_address));
    if (mapping == nullptr) {
      errno = EINVAL;
      return MAP_FAILED;
    }
    snapshot = *mapping;
  }
  if (new_size <= old_size && !(flags & MREMAP_FIXED)) {
    // Shrink in place.
    if (gesher::host::munmap()(static_cast<char*>(old_address) + new_size, old_size - new_size) < 0) {
      gesher::FailWithLastError();
      return MAP_FAILED;
    }
    std::lock_guard<std::mutex> lock(gesher::g_mutex);
    gesher::UnregisterRange(reinterpret_cast<uintptr_t>(old_address) + new_size,
                            old_size - new_size);
    return old_address;
  }
  // Move: map the new range, copy, unmap the old (unless DONTUNMAP).
  int map_flags = (snapshot.flags & (MAP_SHARED | MAP_PRIVATE | MAP_ANONYMOUS)) |
                  (new_address != nullptr ? MAP_FIXED : 0);
  void* result = mmap(new_address, new_size, snapshot.prot, map_flags,
                      snapshot.fd >= 0 ? snapshot.fd : -1, 0);
  if (result == MAP_FAILED) return MAP_FAILED;
  size_t copy = old_size < new_size ? old_size : new_size;
  if (snapshot.jit) pthread_jit_write_protect_np(0);
  memcpy(result, old_address, copy);
  if (snapshot.jit) pthread_jit_write_protect_np(1);
  if (!(flags & MREMAP_DONTUNMAP)) munmap(old_address, old_size);
  return result;
}

}  // extern "C"

namespace gesher {
void MmanForkLock() { g_mutex.lock(); }
void MmanForkUnlock() { g_mutex.unlock(); }
}  // namespace gesher

// ELF-loader probes (elf_loader.cc). Darwin mmap is native: file views
// inside a reservation and MAP_FIXED replacement work without the Win32
// placeholder machinery, so placeholders report available. MAP_FIXED
// replaces whatever is there, not only this layer's mappings, so
// fixed_replaces stays 0 and the loader takes its careful path.
extern "C" int gesher_mmap_placeholders(void) { return 1; }
extern "C" int gesher_mmap_fixed_replaces(const void*, size_t) { return 0; }
