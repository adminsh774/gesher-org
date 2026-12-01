// gesher-base: Open File Description registry on Darwin. Darwin fds share
// OFDs natively across dup/fork/SCM_RIGHTS and status flags are kernel
// OFD state, so unlike the Win32 backend (src/ofd.cc, with its shared
// sections and handle inheritance) this registry is process-local: it
// tracks what the kernel does not — the Linux-valued status flags
// (ADR 0008), the descriptor kind, and per-description caches.
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <mutex>
#include <unordered_map>

#include "../internal.h"
#include "../ofd_internal.h"
#include "flags_darwin.h"
#include "host_libc.h"

namespace gesher {
namespace {

std::mutex g_registry_mutex;
std::unordered_map<int, std::shared_ptr<OpenFileDescription>> g_registry;

// The host F_GETFL of `fd` in Linux values, or -1 with errno set (Linux
// numbering) when fd is not open.
int HostStatusFlags(int fd) {
  int host = host::fcntl()(fd, F_GETFL);
  if (host < 0) {
    errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return -1;
  }
  return darwin_flags::StatusFlags(host);
}

// The registry entry for fd, creating it from the kernel's status flags
// when this process has not seen the descriptor yet (inherited stdio, fds
// received from the host). Nullptr with errno set when fd is not open.
std::shared_ptr<OpenFileDescription> EnsureOfd(int fd) {
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto it = g_registry.find(fd);
    if (it != g_registry.end()) return it->second;
  }
  int flags = HostStatusFlags(fd);
  if (flags < 0) return nullptr;
  auto ofd = std::make_shared<OpenFileDescription>();
  ofd->local_flags.store(flags & kOpenDescriptionFlagsMask);
  ofd->initialized.store(true);
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  auto [it, inserted] = g_registry.emplace(fd, ofd);
  return it->second;
}

}  // namespace

OpenFileDescription::~OpenFileDescription() = default;

int OpenFileDescription::Flags() const { return local_flags.load(); }

void OpenFileDescription::SetFlags(int flags) {
  local_flags.store(flags & kOpenDescriptionFlagsMask);
}

// Pipe status tracking: Darwin pipes are native and F_GETFL tells the
// truth, so there is no admission gate to keep. The pipe slice refines
// OwnedPipe for pipes gesher-base creates.
bool OpenFileDescription::OwnedPipe() const { return false; }
bool OpenFileDescription::KnownPipeStatus() const { return true; }
void OpenFileDescription::ExposePipe(bool) {}
void OpenFileDescription::PipeTransition(bool) {}

int RegisterOfd(int fd, int flags) {
  auto ofd = std::make_shared<OpenFileDescription>();
  ofd->local_flags.store(flags & kOpenDescriptionFlagsMask);
  ofd->initialized.store(true);
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  g_registry[fd] = ofd;
  return 0;
}

int DupOfd(int old_fd, int new_fd) {
  auto ofd = EnsureOfd(old_fd);
  if (!ofd) return -1;
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  g_registry[new_fd] = ofd;
  return 0;
}

void ForgetOfd(int fd) {
  std::shared_ptr<OpenFileDescription> closing;
  bool last_fd = true;
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    auto it = g_registry.find(fd);
    if (it != g_registry.end()) {
      closing = it->second;
      g_registry.erase(it);
      for (const auto& [other_fd, ofd] : g_registry) {
        if (ofd == closing) last_fd = false;
      }
    }
  }
  if (closing) RecordLockOnClose(fd, closing, last_fd);
}

bool LookupOfd(int fd, std::shared_ptr<OpenFileDescription>* ofd) {
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  auto it = g_registry.find(fd);
  if (it == g_registry.end()) return false;
  *ofd = it->second;
  return true;
}

int GetFileStatusFlags(int fd) {
  auto ofd = EnsureOfd(fd);
  if (!ofd) return -1;
  return ofd->Flags();
}

int SetFileStatusFlags(int fd, int arg) {
  auto ofd = EnsureOfd(fd);
  if (!ofd) return -1;
  int host = host::fcntl()(fd, F_GETFL);
  if (host < 0) return FailWithLastError();
  int modifiable = darwin_flags::kHostAppend | darwin_flags::kHostNonblock |
                   darwin_flags::kHostAsync;
  host = (host & ~modifiable) | darwin_flags::SetflFlags(arg);
  if (host::fcntl()(fd, F_SETFL, host) < 0) return FailWithLastError();
  // O_DIRECT is F_NOCACHE on Darwin.
  host::fcntl()(fd, 48 /* F_NOCACHE */, (arg & O_DIRECT) ? 1 : 0);
  int flags = ofd->Flags();
  flags = (flags & ~kModifiableStatusFlags) | (arg & kModifiableStatusFlags);
  ofd->SetFlags(flags);
  return 0;
}

bool IsAppendMode(int fd) {
  auto ofd = EnsureOfd(fd);
  return ofd && (ofd->Flags() & O_APPEND);
}

bool IsNonBlockingMode(int fd) {
  auto ofd = EnsureOfd(fd);
  return ofd && (ofd->Flags() & O_NONBLOCK);
}

DescriptorSnapshot::~DescriptorSnapshot() {
  if (handle >= 0) host::close()(handle);
}

DescriptorSnapshotPtr CaptureDescriptor(int fd) {
  auto ofd = EnsureOfd(fd);
  if (!ofd) return nullptr;
  int pinned = host::dup()(fd);
  if (pinned < 0) {
    errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return nullptr;
  }
  auto snapshot = std::make_shared<DescriptorSnapshot>();
  snapshot->handle = pinned;
  int fd_flags = host::fcntl()(fd, F_GETFD);
  snapshot->descriptor_flags = fd_flags > 0 ? fd_flags & FD_CLOEXEC : 0;
  snapshot->kind = ofd->kind.load();
  snapshot->description = ofd;
  return snapshot;
}

DescriptorSnapshotPtr CaptureFileHandle(int file) {
  int flags = HostStatusFlags(file);
  if (flags < 0) return nullptr;
  int pinned = host::dup()(file);
  if (pinned < 0) {
    errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return nullptr;
  }
  auto ofd = std::make_shared<OpenFileDescription>();
  ofd->local_flags.store(flags & kOpenDescriptionFlagsMask);
  ofd->initialized.store(true);
  auto snapshot = std::make_shared<DescriptorSnapshot>();
  snapshot->handle = pinned;
  snapshot->kind = DescriptorKind::kFile;
  snapshot->description = ofd;
  return snapshot;
}

int AttachFileDescription(const DescriptorSnapshotPtr& snapshot, bool close_on_exec) {
  int fd = host::fcntl()(snapshot->handle, close_on_exec ? 67 /* F_DUPFD_CLOEXEC */ : F_DUPFD, 0);
  if (fd < 0) return FailWithLastError();
  std::lock_guard<std::mutex> lock(g_registry_mutex);
  g_registry[fd] = snapshot->description;
  return fd;
}

int FileDescriptionFlags(const DescriptorSnapshotPtr& snapshot) {
  return snapshot->description->Flags();
}

int SetFileDescriptionFlags(const DescriptorSnapshotPtr& snapshot, int flags) {
  int host = host::fcntl()(snapshot->handle, F_GETFL);
  if (host < 0) return FailWithLastError();
  int modifiable = darwin_flags::kHostAppend | darwin_flags::kHostNonblock |
                   darwin_flags::kHostAsync;
  host = (host & ~modifiable) | darwin_flags::SetflFlags(flags);
  if (host::fcntl()(snapshot->handle, F_SETFL, host) < 0) return FailWithLastError();
  int current = snapshot->description->Flags();
  current = (current & ~kModifiableStatusFlags) | (flags & kModifiableStatusFlags);
  snapshot->description->SetFlags(current);
  return 0;
}

int FileDescriptionIoFlags(const DescriptorSnapshotPtr& snapshot) {
  return FileDescriptionFlags(snapshot);
}

int InitializePipeDescription(const DescriptorSnapshotPtr& snapshot, int flags) {
  snapshot->description->SetFlags(flags);
  return 0;
}

bool FileDescriptionIsRevocable(const DescriptorSnapshotPtr&) { return false; }

bool FileDescriptionIsMemfd(const DescriptorSnapshotPtr& snapshot) {
  return snapshot->description->memfd.load();
}

int SetDescriptorKind(int fd, DescriptorKind kind) {
  auto ofd = EnsureOfd(fd);
  if (!ofd) return -1;
  ofd->kind.store(kind);
  return 0;
}

DescriptorKind GetDescriptorKind(int fd) {
  auto ofd = EnsureOfd(fd);
  return ofd ? ofd->kind.load() : DescriptorKind::kFile;
}

int ReadFileDescription(const DescriptorSnapshotPtr& snapshot, void* bytes, unsigned count) {
  ssize_t n = host::read()(snapshot->handle, bytes, count);
  if (n < 0) return FailWithLastError();
  return static_cast<int>(n);
}

int WriteFileDescription(const DescriptorSnapshotPtr& snapshot, const void* bytes,
                         unsigned count) {
  ssize_t n = host::write()(snapshot->handle, bytes, count);
  if (n < 0) return FailWithLastError();
  return static_cast<int>(n);
}

int64_t WriteFileDescriptionAt(const DescriptorSnapshotPtr& snapshot, const void* bytes,
                               unsigned count, int64_t offset) {
  // Linux pwrite on an O_APPEND description writes at the end, ignoring
  // the offset.
  if (snapshot->description->Flags() & O_APPEND) {
    return WriteFileDescription(snapshot, bytes, count);
  }
  ssize_t n = host::pwrite()(snapshot->handle, bytes, count, static_cast<off_t>(offset));
  if (n < 0) return FailWithLastError();
  return n;
}

int CheckEmptyPositionedVector(int fd, int64_t offset, bool) {
  if (offset < 0) {
    errno = EINVAL;
    return -1;
  }
  auto ofd = EnsureOfd(fd);
  if (!ofd) return -1;
  return 0;
}

int ValidateNativeFileDescription(const DescriptorSnapshotPtr&) {
  // A Darwin fd carries its own behavior to a native program; only
  // gesher-base metadata (kinds, seals) stays behind, and the process
  // slice decides what that means for launches.
  return 0;
}

NativeFileDescriptionExport::~NativeFileDescriptionExport() = default;

int NativeFileDescriptionExport::Prepare(const DescriptorSnapshotPtr& snapshot) {
  description_ = snapshot->description;
  return 0;
}

int CaptureDescriptors(std::vector<std::pair<int, DescriptorSnapshotPtr>>* out,
                       bool include_close_on_exec) {
  std::vector<int> fds;
  {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    for (const auto& [fd, ofd] : g_registry) fds.push_back(fd);
  }
  out->clear();
  for (int fd : fds) {
    auto snapshot = CaptureDescriptor(fd);
    if (!snapshot) continue;
    if (!include_close_on_exec && (snapshot->descriptor_flags & FD_CLOEXEC)) continue;
    out->emplace_back(fd, snapshot);
  }
  return 0;
}

int InitializeInheritedFileDescriptions() {
  for (int fd = 0; fd < 3; ++fd) EnsureOfd(fd);
  return 0;
}

}  // namespace gesher

namespace gesher {
void OfdForkLock() { g_registry_mutex.lock(); }
void OfdForkUnlock() { g_registry_mutex.unlock(); }
}  // namespace gesher
