// gesher-base: stat on Darwin. The shadow <sys/stat.h> here is Darwin's
// own struct stat, so host results fill it directly; virtual names are
// synthesized from procfs, as on Win32 (src/stat.cc).
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../internal.h"
#include "../revocable_internal.h"
#include "../ofd_internal.h"
#include "../storage_policy.h"
#include "host_libc.h"

namespace gesher {
namespace {

// Fills buf for a virtual (/proc, /sys, /etc/timezone) name.
int StatVirtual(const HostPath& name, struct stat* buf, bool follow) {
  procfs::NameStatus status = procfs::Describe(name);
  if (status.type == 0) {
    errno = ENOENT;
    return -1;
  }
  if (follow && status.follow_error != 0) {
    errno = status.follow_error;
    return -1;
  }
  memset(buf, 0, sizeof(*buf));
  std::string linux_path = procfs::LinuxName(name);
  buf->st_mode = status.type | status.mode;
  buf->st_nlink = status.type == S_IFDIR ? 2 : 1;
  buf->st_ino = static_cast<decltype(buf->st_ino)>(procfs::Inode(linux_path));
  buf->st_blksize = 4096;
  long long filetime = procfs::Time(linux_path);  // 100 ns since 1601
  long long unix_ns = (filetime - 116444736000000000LL) * 100;
  buf->st_atim.tv_sec = static_cast<time_t>(unix_ns / 1000000000LL);
  buf->st_atim.tv_nsec = static_cast<long>(unix_ns % 1000000000LL);
  buf->st_mtim = buf->st_atim;
  buf->st_ctim = buf->st_atim;
  buf->st_uid = getuid();
  buf->st_gid = getgid();
  return 0;
}

int StatPath(const char* path, struct stat* buf, bool follow) {
  HostPath host;
  switch (MapPath(path, &host)) {
    case PathKind::kFile: {
      if (!CheckExternalStorageAccess(host, AccessKind::kStat)) return -1;
      int result = follow ? host::stat()(host.c_str(), buf) : host::lstat()(host.c_str(), buf);
      if (result < 0) return FailWithLastError();
      return 0;
    }
    case PathKind::kNull:
    case PathKind::kZero:
    case PathKind::kRandom: {
      const char* device = MapPath(path, &host) == PathKind::kNull ? "/dev/null"
                           : MapPath(path, &host) == PathKind::kZero ? "/dev/zero"
                                                                      : "/dev/urandom";
      if (host::stat()(device, buf) < 0) return FailWithLastError();
      return 0;
    }
    case PathKind::kVirtual:
      return StatVirtual(host, buf, follow);
    case PathKind::kBinder:
    case PathKind::kMissing:
      errno = ENOENT;
      return -1;
  }
  errno = ENOENT;
  return -1;
}

}  // namespace
}  // namespace gesher

extern "C" {

int stat(const char* path, struct stat* buf) { return gesher::StatPath(path, buf, true); }

int lstat(const char* path, struct stat* buf) { return gesher::StatPath(path, buf, false); }

int fstat(int fd, struct stat* buf) {
  unsigned type = 0;
  std::string linux_path;
  unsigned mode = 0;
  if (gesher::procfs::DescribeHandle(fd, &type, &linux_path, &mode)) {
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = type | mode;
    buf->st_nlink = type == S_IFDIR ? 2 : 1;
    buf->st_ino = static_cast<decltype(buf->st_ino)>(gesher::procfs::Inode(linux_path));
    buf->st_blksize = 4096;
    buf->st_uid = getuid();
    buf->st_gid = getgid();
    return 0;
  }
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (gesher::host::fstat()(fd, buf) < 0) return gesher::FailWithLastError();
  if (!gesher::CheckExternalStorageHandle(fd, gesher::AccessKind::kStat)) return -1;
  return 0;
}

int fstatat(int dirfd, const char* path, struct stat* buf, int flags) {
  if ((flags & AT_EMPTY_PATH) && *path == '\0') {
    return fstat(dirfd, buf);
  }
  std::string resolved;
  if (!gesher::ResolveAt(dirfd, path, &resolved)) return -1;
  return gesher::StatPath(resolved.c_str(), buf, (flags & AT_SYMLINK_NOFOLLOW) == 0);
}

}  // extern "C"
