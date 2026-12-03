// gesher-base: extended attributes on Darwin over the host xattr calls.
// Names pass through (Darwin accepts dotted names); flags translate.
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <sys/xattr.h>

#include <gesher/xattr.h>

#include "../internal.h"
#include "../system_linker.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

constexpr int kHostXattrNoFollow = 0x0001;
constexpr int kHostXattrCreate = 0x0002;
constexpr int kHostXattrReplace = 0x0004;

int HostFlags(int flags, bool nofollow) {
  int host = 0;
  if (flags & XATTR_CREATE) host |= kHostXattrCreate;
  if (flags & XATTR_REPLACE) host |= kHostXattrReplace;
  if (nofollow) host |= kHostXattrNoFollow;
  return host;
}

bool ValidName(const char* name) {
  if (name == nullptr || *name == '\0') {
    errno = EINVAL;
    return false;
  }
  return true;
}

}  // namespace
}  // namespace gesher

extern "C" {

ssize_t getxattr(const char* path, const char* name, void* value, size_t size) {
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = ssize_t (*)(const char*, const char*, void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("getxattr");
  ssize_t result = fn(host.c_str(), name, value, size, 0, 0);
  if (result < 0) {
    if (errno == 93 /* ENOATTR on Darwin */) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return result;
}

ssize_t lgetxattr(const char* path, const char* name, void* value, size_t size) {
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = ssize_t (*)(const char*, const char*, void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("getxattr");
  ssize_t result = fn(host.c_str(), name, value, size, 0, gesher::kHostXattrNoFollow);
  if (result < 0) {
    if (errno == 93) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return result;
}

ssize_t fgetxattr(int fd, const char* name, void* value, size_t size) {
  if (!gesher::ValidName(name)) return -1;
  using Fn = ssize_t (*)(int, const char*, void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("fgetxattr");
  ssize_t result = fn(fd, name, value, size, 0, 0);
  if (result < 0) {
    if (errno == 93) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return result;
}

int setxattr(const char* path, const char* name, const void* value, size_t size, int flags) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = int (*)(const char*, const char*, const void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("setxattr");
  if (fn(host.c_str(), name, value, size, 0, gesher::HostFlags(flags, false)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int lsetxattr(const char* path, const char* name, const void* value, size_t size, int flags) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = int (*)(const char*, const char*, const void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("setxattr");
  if (fn(host.c_str(), name, value, size, 0, gesher::HostFlags(flags, true)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

int fsetxattr(int fd, const char* name, const void* value, size_t size, int flags) {
  if (gesher::system_linker::RefuseChangeHandle(fd) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  using Fn = int (*)(int, const char*, const void*, size_t, uint32_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("fsetxattr");
  if (fn(fd, name, value, size, 0, gesher::HostFlags(flags, false)) < 0) {
    return gesher::FailWithLastError();
  }
  return 0;
}

ssize_t listxattr(const char* path, char* list, size_t size) {
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = ssize_t (*)(const char*, char*, size_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("listxattr");
  ssize_t result = fn(host.c_str(), list, size, 0);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

ssize_t llistxattr(const char* path, char* list, size_t size) {
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = ssize_t (*)(const char*, char*, size_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("listxattr");
  ssize_t result = fn(host.c_str(), list, size, gesher::kHostXattrNoFollow);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

ssize_t flistxattr(int fd, char* list, size_t size) {
  using Fn = ssize_t (*)(int, char*, size_t, int);
  static Fn fn = gesher::host::Resolve<Fn>("flistxattr");
  ssize_t result = fn(fd, list, size, 0);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int removexattr(const char* path, const char* name) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = int (*)(const char*, const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("removexattr");
  if (fn(host.c_str(), name, 0) < 0) {
    if (errno == 93) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return 0;
}

int lremovexattr(const char* path, const char* name) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = int (*)(const char*, const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("removexattr");
  if (fn(host.c_str(), name, gesher::kHostXattrNoFollow) < 0) {
    if (errno == 93) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return 0;
}

int fremovexattr(int fd, const char* name) {
  if (gesher::system_linker::RefuseChangeHandle(fd) != 0) return -1;
  if (!gesher::ValidName(name)) return -1;
  using Fn = int (*)(int, const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("fremovexattr");
  if (fn(fd, name, 0) < 0) {
    if (errno == 93) {
      errno = ENODATA;
      return -1;
    }
    return gesher::FailWithLastError();
  }
  return 0;
}

}  // extern "C"

namespace gesher {

// Android Bionic's public f*xattr, which falls back to the file's path for an
// O_PATH descriptor. On Darwin an O_PATH description is a real O_RDONLY
// descriptor of the file (path_darwin.cc: only the O_PATH bit makes I/O
// refuse), so the host's fd calls already reach the file and the POSIX entry
// points above serve both contracts.
ssize_t BionicFgetxattr(int fd, const char* name, void* value, size_t size) {
  return ::fgetxattr(fd, name, value, size);
}
int BionicFsetxattr(int fd, const char* name, const void* value, size_t size, int flags) {
  return ::fsetxattr(fd, name, value, size, flags);
}
ssize_t BionicFlistxattr(int fd, char* list, size_t size) {
  return ::flistxattr(fd, list, size);
}

}  // namespace gesher
