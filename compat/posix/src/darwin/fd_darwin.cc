// gesher-base: descriptor I/O on Darwin. Guest fds are host fds; the OFD
// registry (ofd_darwin.cc) tracks Linux-valued status flags and kinds.
// Native calls carry the semantics; errno is translated at the boundary
// (ADR 0008). O_PATH descriptions (path_darwin.cc) refuse I/O here, as
// Linux does.
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../internal.h"
#include "../ofd_internal.h"
#include "flags_darwin.h"
#include "host_libc.h"

namespace gesher {
namespace {

// True when fd's description refuses I/O (O_PATH). Sets errno EBADF.
bool RefuseIo(int fd) {
  std::shared_ptr<OpenFileDescription> ofd;
  if (!LookupOfd(fd, &ofd)) return false;  // let the native call report EBADF
  if (ofd->Flags() & O_PATH) {
    errno = EBADF;
    return true;
  }
  return false;
}

int DupTo(int old_fd, int new_fd, bool cloexec) {
  if (old_fd == new_fd) {
    // dup2 to itself: Linux returns new_fd when old_fd is open.
    if (host::fcntl()(old_fd, F_GETFD) < 0) return FailWithLastError();
    return new_fd;
  }
  int result = host::dup2()(old_fd, new_fd);
  if (result < 0) return FailWithLastError();
  if (cloexec) host::fcntl()(new_fd, F_SETFD, FD_CLOEXEC);
  DupOfd(old_fd, new_fd);
  return result;
}

}  // namespace

gesher_handle HandleFromFd(int fd) {
  int pinned = host::dup()(fd);
  return pinned < 0 ? kInvalidHandle : pinned;
}

int ReserveFd() {
  int fd = host::open()("/dev/null", O_RDWR);
  if (fd < 0) return FailWithLastError();
  RegisterOfd(fd, O_RDWR);
  return fd;
}

int CloseUnpublishedDuplicate(int fd) {
  ForgetOfd(fd);
  if (host::close()(fd) < 0) return FailWithLastError();
  return 0;
}

// No inotify instance can exist on Darwin until the inotify slice lands
// (inotify_init is unimplemented), so there are no watches to note.
void InotifyNoteWrite(int) {}

// No CRT descriptor hazards on Darwin.
void InitializeCrtDescriptorErrors() {}

}  // namespace gesher

extern "C" int gesher_fcntl_lock(int fd, int cmd, struct flock* flock);

extern "C" {

int gesher_is_socket(int) { return 0; }  // the socket slice registers kinds
int gesher_is_device_fd(int) { return 0; }  // Darwin devices are real fds

int close(int fd) {
  gesher::ForgetOfd(fd);
  if (gesher::host::close()(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

ssize_t read(int fd, void* buf, size_t count) {
  if (gesher::RefuseIo(fd)) return -1;
  ssize_t n = gesher::host::read()(fd, buf, count);
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t write(int fd, const void* buf, size_t count) {
  if (gesher::RefuseIo(fd)) return -1;
  ssize_t n = gesher::host::write()(fd, buf, count);
  if (n < 0) return gesher::FailWithLastError();
  if (n > 0) gesher::InotifyNoteWrite(fd);
  return n;
}

ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  ssize_t n = gesher::host::pread()(fd, buf, count, offset);
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  // Linux pwrite on an O_APPEND description writes at the end.
  if (gesher::IsAppendMode(fd)) return write(fd, buf, count);
  ssize_t n = gesher::host::pwrite()(fd, buf, count, offset);
  if (n < 0) return gesher::FailWithLastError();
  if (n > 0) gesher::InotifyNoteWrite(fd);
  return n;
}

off_t lseek(int fd, off_t offset, int whence) {
  if (gesher::RefuseIo(fd)) return -1;
  // Rewinding a directory resets its getdents64 position, as on Linux.
  if (whence == SEEK_SET && offset == 0 && gesher::DirentRewind(fd)) return 0;
  off_t result = gesher::host::lseek()(fd, offset, whence);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int dup(int old_fd) {
  int fd = gesher::host::dup()(old_fd);
  if (fd < 0) return gesher::FailWithLastError();
  gesher::DupOfd(old_fd, fd);
  return fd;
}

int dup2(int old_fd, int new_fd) { return gesher::DupTo(old_fd, new_fd, false); }

int dup3(int old_fd, int new_fd, int flags) {
  if (flags & ~O_CLOEXEC) {
    errno = EINVAL;
    return -1;
  }
  if (old_fd == new_fd) {
    errno = EINVAL;
    return -1;
  }
  return gesher::DupTo(old_fd, new_fd, (flags & O_CLOEXEC) != 0);
}

int fsync(int fd) {
  if (gesher::host::fsync()(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

int fdatasync(int fd) {
  // Darwin has no fdatasync; fsync is the honest superset.
  if (gesher::host::fsync()(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

int isatty(int fd) {
  int result = gesher::host::isatty()(fd);
  if (result == 0) errno = gesher::ErrnoFromHost(static_cast<unsigned long>(errno));
  return result;
}

int fcntl(int fd, int cmd, ...) {
  va_list ap;
  va_start(ap, cmd);
  switch (cmd) {
    case F_GETFD: {
      va_end(ap);
      int result = gesher::host::fcntl()(fd, F_GETFD);
      if (result < 0) return gesher::FailWithLastError();
      return result & FD_CLOEXEC;
    }
    case F_SETFD: {
      int arg = va_arg(ap, int);
      va_end(ap);
      if (gesher::host::fcntl()(fd, F_SETFD, arg & FD_CLOEXEC) < 0) return gesher::FailWithLastError();
      return 0;
    }
    case F_GETFL: {
      va_end(ap);
      return gesher::GetFileStatusFlags(fd);
    }
    case F_SETFL: {
      int arg = va_arg(ap, int);
      va_end(ap);
      return gesher::SetFileStatusFlags(fd, arg);
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
      int arg = va_arg(ap, int);
      va_end(ap);
      int host_cmd = cmd == F_DUPFD_CLOEXEC ? 67 /* F_DUPFD_CLOEXEC */ : F_DUPFD;
      int result = gesher::host::fcntl()(fd, host_cmd, arg);
      if (result < 0) return gesher::FailWithLastError();
      gesher::DupOfd(fd, result);
      return result;
    }
    case F_GETOWN: {
      va_end(ap);
      int result = gesher::host::fcntl()(fd, 5 /* F_GETOWN */);
      if (result < 0) return gesher::FailWithLastError();
      return result;
    }
    case F_SETOWN: {
      int arg = va_arg(ap, int);
      va_end(ap);
      if (gesher::host::fcntl()(fd, 6 /* F_SETOWN */, arg) < 0) return gesher::FailWithLastError();
      return 0;
    }
    case F_GET_SEALS:
    case F_ADD_SEALS:
      va_end(ap);
      // Linux: EINVAL on anything that is not a memfd. Memfds arrive with
      // the mman slice; until then no fd is one.
      errno = EINVAL;
      return -1;
    case F_SETPIPE_SZ:
    case F_GETPIPE_SZ:
      va_end(ap);
      errno = EINVAL;  // not a pipe; pipe sizing lands with the pipe slice
      return -1;
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW:
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW: {
      struct flock* flock = va_arg(ap, struct flock*);
      va_end(ap);
      return gesher_fcntl_lock(fd, cmd, flock);
    }
    default:
      va_end(ap);
      errno = EINVAL;
      return -1;
  }
}

}  // extern "C"
