// gesher-base: Linux paths on Darwin (ADR 0010). A Linux absolute path is
// the host absolute path — there is no chroot or mount table, and
// ANDROID_ROOT / ANDROID_DATA say where Android's directories are — so
// ordinary paths need no translation. /dev, /proc and /sys are virtual:
// their names never reach the disk except the real devices Darwin has.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

#include "../internal.h"
#include "../ofd_internal.h"
#include "flags_darwin.h"
#include "host_libc.h"

namespace gesher {
namespace {

// The virtual name of a /proc, /sys or /etc/timezone path: the path
// without its leading '/', normalized ("." and ".." resolved lexically,
// duplicate slashes folded). False when the path is not virtual.
bool VirtualName(const char* path, HostPath* name) {
  std::string p(path);
  bool virtual_root = p == "/etc/timezone" || p.rfind("/proc/", 0) == 0 || p == "/proc" ||
                      p.rfind("/sys/", 0) == 0 || p == "/sys";
  if (!virtual_root) return false;
  std::string out;
  size_t i = 0;
  while (i < p.size()) {
    size_t slash = p.find('/', i);
    std::string part = p.substr(i, slash == std::string::npos ? slash : slash - i);
    i = slash == std::string::npos ? p.size() : slash + 1;
    if (part.empty() || part == ".") continue;
    if (part == "..") {
      size_t cut = out.rfind('/');
      out = cut == std::string::npos ? std::string() : out.substr(0, cut);
      continue;
    }
    if (!out.empty()) out += '/';
    out += part;
  }
  *name = out;
  return true;
}

bool IsUnder(const char* path, const char* root) {
  size_t n = strlen(root);
  return strncmp(path, root, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

int OpenHost(const HostPath& host, int linux_flags, mode_t mode) {
  int host_flags = darwin_flags::OpenFlags(linux_flags);
  int fd = host::open()(host.c_str(), host_flags, mode);
  if (fd < 0) return FailWithLastError();
  if (linux_flags & O_DIRECT) host::fcntl()(fd, 48 /* F_NOCACHE */, 1);
  RegisterOfd(fd, linux_flags);
  return fd;
}

// O_TMPFILE: an unnamed file in the directory (mkstemp + unlink). The
// Linux flags carry O_DIRECTORY; the mode applies.
int OpenTmpfile(const HostPath& dir, int linux_flags, mode_t mode) {
  if ((linux_flags & O_ACCMODE) == O_RDONLY) {
    errno = EINVAL;
    return -1;
  }
  std::string pattern = dir;
  if (pattern.empty() || pattern.back() != '/') pattern += '/';
  pattern += ".gesher-tmpfile-XXXXXX";
  std::string mutable_pattern = pattern;
  int fd = ::mkstemp(mutable_pattern.data());
  if (fd < 0) return FailWithLastError();
  ::fchmod(fd, mode & 0777);
  ::unlink(mutable_pattern.c_str());
  if (linux_flags & O_CLOEXEC) host::fcntl()(fd, F_SETFD, FD_CLOEXEC);
  if (linux_flags & O_NONBLOCK) {
    int host = host::fcntl()(fd, F_GETFL);
    host::fcntl()(fd, F_SETFL, host | darwin_flags::kHostNonblock);
  }
  RegisterOfd(fd, linux_flags);
  return fd;
}

// O_PATH: Darwin has no such flag. The fd is a real O_RDONLY open (the
// link itself with O_NOFOLLOW, via O_SYMLINK), and the description's
// O_PATH bit makes fd_darwin refuse I/O on it, as Linux does.
int OpenPathOnly(const HostPath& host, int linux_flags) {
  int host_flags = O_RDONLY;
  if (linux_flags & O_NOFOLLOW) host_flags |= 0x200000;  // O_SYMLINK
  if (linux_flags & O_DIRECTORY) host_flags |= darwin_flags::kHostDirectory;
  if (linux_flags & O_CLOEXEC) host_flags |= darwin_flags::kHostCloexec;
  int fd = host::open()(host.c_str(), host_flags);
  if (fd < 0) return FailWithLastError();
  RegisterOfd(fd, linux_flags);
  return fd;
}

}  // namespace

int OpenMapped(const char* path, int linux_flags, mode_t mode) {
  HostPath host;
  switch (MapPath(path, &host)) {
    case PathKind::kFile:
      if (linux_flags & O_TMPFILE) return OpenTmpfile(host, linux_flags, mode);
      if (linux_flags & O_PATH) return OpenPathOnly(host, linux_flags);
      return OpenHost(host, linux_flags, mode);
    case PathKind::kNull:
      return OpenHost("/dev/null", linux_flags & ~O_CREAT, mode);
    case PathKind::kZero:
      return OpenHost("/dev/zero", linux_flags & ~O_CREAT, mode);
    case PathKind::kRandom:
      return OpenHost("/dev/urandom", linux_flags & ~O_CREAT, mode);
    case PathKind::kVirtual:
      return procfs::Open(host, linux_flags);
    case PathKind::kBinder:
    case PathKind::kMissing:
      errno = ENOENT;
      return -1;
  }
  errno = ENOENT;
  return -1;
}

PathKind MapPath(const char* path, HostPath* host) {
  if (path == nullptr || *path == '\0') {
    host->clear();
    return PathKind::kMissing;
  }
  if (strcmp(path, "/dev/null") == 0) return PathKind::kNull;
  if (strcmp(path, "/dev/zero") == 0) return PathKind::kZero;
  if (strcmp(path, "/dev/random") == 0 || strcmp(path, "/dev/urandom") == 0) {
    return PathKind::kRandom;
  }
  if (strcmp(path, "/dev/binder") == 0) {
    const char* binder = getenv("GESHER_BINDER");
    return binder != nullptr && *binder != '\0' ? PathKind::kBinder : PathKind::kMissing;
  }
  HostPath name;
  if (VirtualName(path, &name)) {
    *host = name;
    return PathKind::kVirtual;
  }
  if (IsUnder(path, "/dev") || IsUnder(path, "/sys")) return PathKind::kMissing;
  *host = path;
  return PathKind::kFile;
}

bool DiskPath(const char* path, HostPath* host, int special) {
  switch (MapPath(path, host)) {
    case PathKind::kFile:
      return true;
    case PathKind::kMissing:
      errno = ENOENT;
      return false;
    default:
      errno = special;
      return false;
  }
}

std::string LinuxPath(const HostPath& host) { return host; }

bool ResolveAt(int dirfd, const char* path, std::string* out) {
  if (path == nullptr || *path == '\0') {
    errno = ENOENT;
    return false;
  }
  if (path[0] == '/' || dirfd == AT_FDCWD) {
    *out = path;
    return true;
  }
  struct stat st;
  if (::fstat(dirfd, &st) < 0) {
    errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return false;
  }
  if (!S_ISDIR(st.st_mode)) {
    errno = ENOTDIR;
    return false;
  }
  char dir[PATH_MAX];
  if (host::fcntl()(dirfd, 50 /* F_GETPATH */, dir) < 0) {
    errno = ErrnoFromHost(static_cast<unsigned long>(errno));
    return false;
  }
  *out = dir;
  if (out->back() != '/') *out += '/';
  *out += path;
  return true;
}

int PosixDelete(const HostPath& host, bool directory) {
  int result = directory ? ::rmdir(host.c_str()) : ::unlink(host.c_str());
  if (result < 0) return FailWithLastError();
  return 0;
}

}  // namespace gesher

extern "C" {

int open(const char* path, int flags, ...) {
  mode_t mode = 0;
  if (flags & (O_CREAT | O_TMPFILE)) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, int));
    va_end(ap);
  }
  return gesher::OpenMapped(path, flags, mode);
}

int openat(int dirfd, const char* path, int flags, ...) {
  mode_t mode = 0;
  if (flags & (O_CREAT | O_TMPFILE)) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, int));
    va_end(ap);
  }
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return gesher::OpenMapped(resolved.c_str(), flags, mode);
}

int creat(const char* path, mode_t mode) {
  return gesher::OpenMapped(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

}  // extern "C"
