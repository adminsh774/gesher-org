// gesher-base: file-system operations on Darwin. Paths go through
// MapPath/ResolveAt (virtual names keep their Linux answers); the host
// calls carry the semantics, with AT_* and rename flag translation.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include "../internal.h"
#include "../system_linker.h"
#include "../revocable_internal.h"
#include "../ofd_internal.h"
#include "../storage_policy.h"
#include "host_libc.h"

namespace gesher {
namespace {

// Resolves path for a disk operation: kFile gives the host path; virtual
// and device names fail with `special`, missing names with ENOENT.
bool Disk(const char* path, HostPath* host, int special = EINVAL) {
  return DiskPath(path, host, special);
}

int HostAtFlags(int linux_flags) {
  int host = 0;
  if (linux_flags & AT_SYMLINK_NOFOLLOW) host |= 0x0020;
  if (linux_flags & AT_SYMLINK_FOLLOW) host |= 0x0040;
  if (linux_flags & AT_REMOVEDIR) host |= 0x0080;
  return host;
}

bool AccessByEffectiveIds(const HostPath& host, int mode) {
  struct stat st;
  if (host::stat()(host.c_str(), &st) < 0) return false;
  uid_t euid = geteuid();
  if (euid == 0) return true;  // root: X_OK still needs an execute bit
  gid_t egid = getegid();
  mode_t bits;
  if (euid == st.st_uid) {
    bits = (st.st_mode >> 6) & 7;
  } else if (egid == st.st_gid) {
    bits = (st.st_mode >> 3) & 7;
  } else {
    bits = st.st_mode & 7;
    // Supplementary groups.
    int n = getgroups(0, nullptr);
    if (n > 0) {
      std::vector<gid_t> groups(static_cast<size_t>(n));
      if (getgroups(n, groups.data()) == n) {
        for (gid_t g : groups) {
          if (g == st.st_gid) bits = (st.st_mode >> 3) & 7;
        }
      }
    }
  }
  if (mode == F_OK) return true;
  if ((mode & R_OK) && !(bits & 4)) return false;
  if ((mode & W_OK) && !(bits & 2)) return false;
  if ((mode & X_OK) && !(bits & 1)) return false;
  return true;
}

int AccessPath(const char* path, int mode, bool follow, bool effective) {
  HostPath host;
  if (!Disk(path, &host, EACCES)) return -1;
  AccessKind kind = (mode & W_OK) ? AccessKind::kWrite
                    : (mode & (R_OK | X_OK)) ? AccessKind::kRead
                                             : AccessKind::kStat;
  if (!CheckExternalStorageAccess(host, kind)) return -1;
  if (effective) {
    if (!AccessByEffectiveIds(host, mode)) {
      if (errno == 0) errno = EACCES;
      return -1;
    }
    return 0;
  }
  int result = follow ? host::access()(host.c_str(), mode)
                      : host::faccessat()(AT_FDCWD, host.c_str(), mode, 0x0020);
  if (result < 0) return FailWithLastError();
  return 0;
}

int RenamePaths(const char* oldpath, const char* newpath, unsigned flags) {
  HostPath old_host, new_host;
  if (!Disk(oldpath, &old_host)) return -1;
  if (!Disk(newpath, &new_host)) return -1;
  if (!CheckExternalStorageAccess(old_host, AccessKind::kWrite) ||
      !CheckExternalStorageAccess(new_host, AccessKind::kWrite)) return -1;
  if (flags == 0) {
    if (host::rename()(old_host.c_str(), new_host.c_str()) < 0) return FailWithLastError();
    return 0;
  }
  // renameat2 flags: RENAME_NOREPLACE 1, RENAME_EXCHANGE 2, RENAME_WHITEOUT 4.
  unsigned host_flags = 0;
  if (flags & 1) host_flags |= 0x0004;  // RENAME_EXCL
  if (flags & 2) host_flags |= 0x0002;  // RENAME_SWAP
  if (flags & ~3u) {
    errno = EINVAL;  // RENAME_WHITEOUT has no Darwin equivalent
    return -1;
  }
  if (host::renameatx_np()(AT_FDCWD, old_host.c_str(), AT_FDCWD, new_host.c_str(),
                            host_flags) < 0) {
    return FailWithLastError();
  }
  return 0;
}

}  // namespace
}  // namespace gesher

extern "C" {

int access(const char* path, int mode) { return gesher::AccessPath(path, mode, true, false); }

int faccessat(int dirfd, const char* path, int mode, int flags) {
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return gesher::AccessPath(resolved.c_str(), mode, (flags & AT_SYMLINK_NOFOLLOW) == 0,
                            (flags & AT_EACCESS) != 0);
}

int rename(const char* oldpath, const char* newpath) {
  return gesher::RenamePaths(oldpath, newpath, 0);
}

int renameat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath) {
  if (gesher::system_linker::RefuseChange(oldpath) != 0 ||
      gesher::system_linker::RefuseChange(newpath) != 0) {
    return -1;
  }
  std::string old_resolved, new_resolved;
  if (!gesher::ResolveAt(olddirfd, oldpath, &old_resolved)) return -1;
  if (!gesher::ResolveAt(newdirfd, newpath, &new_resolved)) return -1;
  return gesher::RenamePaths(old_resolved.c_str(), new_resolved.c_str(), 0);
}

int renameat2(int olddirfd, const char* oldpath, int newdirfd, const char* newpath,
              unsigned flags) {
  std::string old_resolved, new_resolved;
  if (!gesher::ResolveAt(olddirfd, oldpath, &old_resolved)) return -1;
  if (!gesher::ResolveAt(newdirfd, newpath, &new_resolved)) return -1;
  return gesher::RenamePaths(old_resolved.c_str(), new_resolved.c_str(), flags);
}

int unlink(const char* path) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::unlink()(host.c_str()) < 0) return gesher::FailWithLastError();
  return 0;
}

int rmdir(const char* path) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::rmdir()(host.c_str()) < 0) return gesher::FailWithLastError();
  return 0;
}

int unlinkat(int dirfd, const char* path, int flags) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return (flags & AT_REMOVEDIR) ? rmdir(resolved.c_str()) : unlink(resolved.c_str());
}

int remove(const char* path) {
  struct stat st;
  if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) return rmdir(path);
  return unlink(path);
}

int mkdir(const char* path, mode_t mode) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::mkdir()(host.c_str(), mode) < 0) return gesher::FailWithLastError();
  return 0;
}

int mkdirat(int dirfd, const char* path, mode_t mode) {
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return mkdir(resolved.c_str(), mode);
}

int chdir(const char* path) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kRead)) return -1;
  if (gesher::host::chdir()(host.c_str()) < 0) return gesher::FailWithLastError();
  return 0;
}

int fchdir(int fd) {
  if (!gesher::CheckExternalStorageHandle(fd, gesher::AccessKind::kRead)) return -1;
  if (gesher::host::fchdir()(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

char* getcwd(char* buf, size_t size) {
  char* result = gesher::host::getcwd()(buf, size);
  if (result == nullptr) gesher::FailWithLastError();
  return result;
}

int chmod(const char* path, mode_t mode) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::chmod()(host.c_str(), mode) < 0) return gesher::FailWithLastError();
  return 0;
}

int fchmod(int fd, mode_t mode) {
  if (gesher::system_linker::RefuseChangeHandle(fd) != 0) return -1;
  // F_SEAL_EXEC: exec bits cannot be added back.
  if ((mode & 0111) && gesher::IsRegisteredMemfd(fd) &&
      (gesher::GetMemfdSeals(fd) & F_SEAL_EXEC)) {
    struct stat st;
    if (gesher::host::fstat()(fd, &st) == 0 && !(st.st_mode & 0111)) {
      errno = EPERM;
      return -1;
    }
  }
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (!gesher::CheckExternalStorageHandle(fd, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::fchmod()(fd, mode) < 0) return gesher::FailWithLastError();
  return 0;
}

int fchmodat(int dirfd, const char* path, mode_t mode, int flags) {
  if (path != nullptr && gesher::system_linker::RefuseChange(path) != 0) return -1;
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  gesher::HostPath host;
  if (!gesher::Disk(resolved.c_str(), &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::fchmodat()(AT_FDCWD, host.c_str(), mode, gesher::HostAtFlags(flags)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

// chown/lchown/fchown/fchownat live in misc_darwin.cc: Android apps run as one uid, so ownership
// changes succeed only when they change nothing (compat/posix/include/unistd.h). Defining them here
// as well gave duplicate symbols in every binary that links libgesher_posix.a (probe run 109).

int symlink(const char* target, const char* linkpath) {
  gesher::HostPath host;
  if (!gesher::Disk(linkpath, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::symlink()(target, host.c_str()) < 0) return gesher::FailWithLastError();
  return 0;
}

int symlinkat(const char* target, int newdirfd, const char* linkpath) {
  if (gesher::system_linker::RefuseChange(linkpath) != 0) return -1;
  std::string resolved;
  if (!gesher::ResolveAt(newdirfd, linkpath, &resolved)) return -1;
  return symlink(target, resolved.c_str());
}

ssize_t readlink(const char* path, char* buf, size_t size) {
  gesher::HostPath host;
  switch (gesher::MapPath(path, &host)) {
    case gesher::PathKind::kVirtual: {
      std::string target;
      if (!gesher::procfs::ReadLink(host, &target)) return -1;
      size_t n = target.size() < size ? target.size() : size;
      memcpy(buf, target.data(), n);
      return static_cast<ssize_t>(n);
    }
    case gesher::PathKind::kFile: {
      if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kRead)) return -1;
      ssize_t n = gesher::host::readlink()(host.c_str(), buf, size);
      if (n < 0) return gesher::FailWithLastError();
      return n;
    }
    default:
      errno = EINVAL;
      return -1;
  }
}

ssize_t readlinkat(int dirfd, const char* path, char* buf, size_t size) {
  if (*path == '\0') {
    // readlinkat(fd, "", ...): the link the fd itself is open on (O_PATH).
    char target[PATH_MAX];
    if (gesher::host::fcntl()(dirfd, 50 /* F_GETPATH */, target) < 0) {
      return gesher::FailWithLastError();
    }
    struct stat st;
    if (lstat(target, &st) < 0) return -1;
    if (!S_ISLNK(st.st_mode)) {
      errno = EINVAL;
      return -1;
    }
    return readlink(target, buf, size);
  }
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return readlink(resolved.c_str(), buf, size);
}

int link(const char* oldpath, const char* newpath) {
  gesher::HostPath old_host, new_host;
  if (!gesher::Disk(oldpath, &old_host)) return -1;
  if (!gesher::Disk(newpath, &new_host)) return -1;
  if (!gesher::CheckExternalStorageAccess(old_host, gesher::AccessKind::kWrite) ||
      !gesher::CheckExternalStorageAccess(new_host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::link()(old_host.c_str(), new_host.c_str()) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int linkat(int olddirfd, const char* oldpath, int newdirfd, const char* newpath, int flags) {
  if (gesher::system_linker::RefuseChange(oldpath) != 0 ||
      gesher::system_linker::RefuseChange(newpath) != 0) {
    return -1;
  }
  std::string old_resolved, new_resolved;
  if (!gesher::ResolveAt(olddirfd, oldpath, &old_resolved)) return -1;
  if (!gesher::ResolveAt(newdirfd, newpath, &new_resolved)) return -1;
  gesher::HostPath old_host, new_host;
  if (!gesher::Disk(old_resolved.c_str(), &old_host)) return -1;
  if (!gesher::Disk(new_resolved.c_str(), &new_host)) return -1;
  if (!gesher::CheckExternalStorageAccess(old_host, gesher::AccessKind::kWrite) ||
      !gesher::CheckExternalStorageAccess(new_host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::linkat()(AT_FDCWD, old_host.c_str(), AT_FDCWD, new_host.c_str(),
                              gesher::HostAtFlags(flags)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int truncate(const char* path, off_t length) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::truncate()(host.c_str(), length) < 0) return gesher::FailWithLastError();
  return 0;
}

int ftruncate(int fd, off_t length) {
  if (length < 0) {
    errno = EINVAL;
    return -1;
  }
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (!gesher::CheckExternalStorageHandle(fd, gesher::AccessKind::kWrite)) return -1;
  int seal_error = gesher::MemfdResizeError(fd, static_cast<uint64_t>(length));
  if (seal_error != 0) {
    errno = seal_error;
    return -1;
  }
  if (gesher::host::ftruncate()(fd, length) < 0) return gesher::FailWithLastError();
  return 0;
}

int ftruncate64(int fd, off_t length) { return ftruncate(fd, length); }

// The guest ftruncate of unistd.h (the bionic shim's ftruncate/truncate call
// it). The Windows backend adds Linux's invalidation of the cached partial
// page for a same-size truncate; the host's unified page cache already
// discards bytes past EOF, so this is ftruncate.
int gesher_ftruncate(int fd, off_t length) { return ftruncate(fd, length); }

// posix_fadvise returns the error number and leaves errno alone. Hints are
// nonbinding, so after Linux's checks (an open descriptor that is not O_PATH,
// not a pipe, a valid advice and length) there is nothing to do; the host has
// no posix_fadvise. The hints are deliberately not mapped to F_RDAHEAD /
// F_NOCACHE: those are fd-wide and sticky (they set a property of the open
// file description, seen by every later read on every dup), while
// posix_fadvise is range-scoped and non-binding, and Linux never errors for
// valid-but-unhonoured advice, so there is no error to return for advice
// that cannot be honoured either. The offset is likewise unchecked beyond
// Linux's own: a negative offset returns 0 on Linux (measured, glibc wrapper
// and raw fadvise64), while a negative length and a bad advice are EINVAL,
// as coded below.
int posix_fadvise(int fd, off_t, off_t len, int advice) {
  const int saved_errno = errno;
  const int result = [&]() -> int {
    if (fd < 0) return EBADF;
    std::shared_ptr<gesher::OpenFileDescription> ofd;
    if (gesher::LookupOfd(fd, &ofd) && (ofd->Flags() & O_PATH) != 0) return EBADF;
    struct stat st;
    if (fstat(fd, &st) != 0) return errno;
    if (S_ISFIFO(st.st_mode)) return ESPIPE;
    if (len < 0 || advice < POSIX_FADV_NORMAL || advice > POSIX_FADV_NOREUSE) return EINVAL;
    return 0;
  }();
  errno = saved_errno;
  return result;
}

char* realpath(const char* path, char* resolved_path) {
  gesher::HostPath host;
  switch (gesher::MapPath(path, &host)) {
    case gesher::PathKind::kFile: {
      if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kStat)) return nullptr;
      char* result = gesher::host::realpath()(host.c_str(), resolved_path);
      if (result == nullptr) gesher::FailWithLastError();
      return result;
    }
    case gesher::PathKind::kVirtual: {
      std::string linux_path = gesher::procfs::LinuxName(host);
      if (resolved_path == nullptr) {
        resolved_path = static_cast<char*>(malloc(linux_path.size() + 1));
        if (resolved_path == nullptr) {
          errno = ENOMEM;
          return nullptr;
        }
      }
      strcpy(resolved_path, linux_path.c_str());
      return resolved_path;
    }
    default:
      errno = ENOENT;
      return nullptr;
  }
}

int utimensat(int dirfd, const char* path, const struct timespec times[2], int flags) {
  if (path != nullptr && gesher::system_linker::RefuseChange(path) != 0) return -1;
  // Linux UTIME_NOW/OMIT are (1<<30)-1/-2; Darwin's are -2/-1.
  struct timespec host_times[2];
  const struct timespec* use = times;
  if (times != nullptr) {
    for (int i = 0; i < 2; ++i) {
      host_times[i] = times[i];
      if (times[i].tv_nsec == UTIME_NOW) host_times[i].tv_nsec = -2;
      if (times[i].tv_nsec == UTIME_OMIT) host_times[i].tv_nsec = -1;
    }
    use = host_times;
  }
  std::string resolved;
  // Linux takes a NULL path as EFAULT; treat it as the empty path here.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnonnull-compare"
#endif
  if (path != nullptr && *path != '\0') {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  } else if (flags & AT_EMPTY_PATH) {
    if (!gesher::CheckExternalStorageHandle(dirfd, gesher::AccessKind::kWrite)) return -1;
    if (gesher::host::futimens()(dirfd, use) < 0) return gesher::FailWithLastError();
    return 0;
  } else {
    errno = ENOENT;
    return -1;
  }
  gesher::HostPath host;
  if (!gesher::Disk(resolved.c_str(), &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::utimensat()(AT_FDCWD, host.c_str(), use, gesher::HostAtFlags(flags)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int futimens(int fd, const struct timespec times[2]) {
  if (gesher::system_linker::RefuseChangeHandle(fd) != 0) return -1;
  struct timespec host_times[2];
  const struct timespec* use = times;
  if (times != nullptr) {
    for (int i = 0; i < 2; ++i) {
      host_times[i] = times[i];
      if (times[i].tv_nsec == UTIME_NOW) host_times[i].tv_nsec = -2;
      if (times[i].tv_nsec == UTIME_OMIT) host_times[i].tv_nsec = -1;
    }
    use = host_times;
  }
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (!gesher::CheckExternalStorageHandle(fd, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::futimens()(fd, use) < 0) return gesher::FailWithLastError();
  return 0;
}

int mkfifo(const char* path, mode_t mode) {
  gesher::HostPath host;
  if (!gesher::Disk(path, &host)) return -1;
  if (!gesher::CheckExternalStorageAccess(host, gesher::AccessKind::kWrite)) return -1;
  if (gesher::host::mkfifo()(host.c_str(), mode) < 0) return gesher::FailWithLastError();
  return 0;
}

int gesher_is_fifo_path(const char* path) {
  struct stat st;
  if (stat(path, &st) < 0) return 0;
  return S_ISFIFO(st.st_mode) ? 1 : 0;
}

int mknod(const char* path, mode_t mode, dev_t dev) {
  switch (mode & S_IFMT) {
    case S_IFREG: {
      int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode & 0777);
      if (fd < 0) return -1;
      close(fd);
      return 0;
    }
    case S_IFIFO:
      return mkfifo(path, mode & 0777);
    default:
      (void)dev;
      errno = EPERM;  // device nodes cannot be created
      return -1;
  }
}

mode_t umask(mode_t mask) { return gesher::host::umask()(mask); }

int mkstemp(char* name) {
  using Fn = int (*)(char*);
  static Fn fn = gesher::host::Resolve<Fn>("mkstemp");
  int fd = fn(name);
  if (fd < 0) return gesher::FailWithLastError();
  gesher::RegisterOfd(fd, O_RDWR);
  return fd;
}

int mkostemp(char* name, int flags) {
  int fd = mkstemp(name);
  if (fd < 0) return -1;
  if (flags & O_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  if (flags & O_APPEND) gesher::SetFileStatusFlags(fd, O_APPEND);
  return fd;
}

int mkstemps(char* name, int suffix) {
  // Host mkstemps exists on Darwin; resolve it directly.
  using Fn = int (*)(char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("mkstemps");
  int fd = fn(name, suffix);
  if (fd < 0) return gesher::FailWithLastError();
  gesher::RegisterOfd(fd, O_RDWR);
  return fd;
}

int mkostemps(char* name, int suffix, int flags) {
  int fd = mkstemps(name, suffix);
  if (fd < 0) return -1;
  if (flags & O_CLOEXEC) gesher::host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  if (flags & O_APPEND) gesher::SetFileStatusFlags(fd, O_APPEND);
  return fd;
}

char* mkdtemp(char* name) {
  using Fn = char* (*)(char*);
  static Fn fn = gesher::host::Resolve<Fn>("mkdtemp");
  char* result = fn(name);
  if (result == nullptr) gesher::FailWithLastError();
  return result;
}

}  // extern "C"
