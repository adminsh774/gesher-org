// gesher-base: descriptor I/O on Darwin. Guest fds are host fds; the OFD
// registry (ofd_darwin.cc) tracks Linux-valued status flags and kinds.
// Native calls carry the semantics; errno is translated at the boundary
// (ADR 0008). O_PATH descriptions (path_darwin.cc) refuse I/O here, as
// Linux does.
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../internal.h"
#include "../binder_internal.h"
#include "../revocable_internal.h"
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
  CopyMemfdRegistration(old_fd, new_fd);
  CopySocketRegistration(old_fd, new_fd);
  CopyEventRegistration(old_fd, new_fd);
  CopyInotifyRegistration(old_fd, new_fd);
  CopySyncFenceRegistration(old_fd, new_fd);
  CopyNetlinkRegistration(old_fd, new_fd);
  DupBinder(old_fd, new_fd);
  return result;
}

}  // namespace

bool FdIsHostBacked(int fd) {
  // A binder fd travels only when a real host descriptor backs it (binder.cc
  // sends handle 0 otherwise, which the broker refuses).
  if (IsEventfd(fd) || IsTimerfd(fd) || IsInotify(fd) || IsEpollFd(fd) || IsBinderFd(fd)) {
    return false;
  }
  if (IsSocketFd(fd) || IsSyncFence(fd)) return true;
  std::shared_ptr<OpenFileDescription> ofd;
  if (!LookupOfd(fd, &ofd)) return false;
  return (ofd->local_flags.load() & O_PATH) == 0;
}

int AdoptBinderFd(int host_fd, uint32_t kind, uint32_t metadata) {
  (void)metadata;
  if (kind == 4 /* kSocketFileDescription */) return RegisterSocketFd(host_fd);
  if (kind == 5 /* kNativeFenceFileDescription */) return RegisterFenceFd(host_fd);
  int host_flags = host::fcntl()(host_fd, F_GETFL);
  if (host_flags < 0) return -1;
  int linux_flags = host_flags & 3;  // access mode coincides
  if (host_flags & 0x0008) linux_flags |= O_APPEND;
  if (host_flags & 0x0004) linux_flags |= O_NONBLOCK;
  if (host_flags & 0x0010) linux_flags |= O_ASYNC;
  RegisterOfd(host_fd, linux_flags);
  RegisterMemfdIfSealed(host_fd, host_fd);
  return host_fd;
}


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
  ForgetMemfd(fd);
  ForgetSocket(fd);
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

int gesher_is_device_fd(int) { return 0; }  // Darwin devices are real fds

int close(int fd) {
  gesher::ForgetBinder(fd);
  gesher::ForgetOfd(fd);
  gesher::ForgetMemfd(fd);
  gesher::ForgetSocket(fd);
  gesher::ForgetEventObjects(fd);
  gesher::ForgetInotify(fd);
  gesher::ForgetSyncFence(fd);
  gesher::ForgetNetlink(fd);
  gesher::EpollOnClose(fd);
  if (gesher::host::close()(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

ssize_t read(int fd, void* buf, size_t count) {
  if (gesher::IsBinderFd(fd)) {
    errno = EINVAL;
    return -1;
  }
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (gesher::IsInotify(fd)) return gesher::InotifyRead(fd, buf, count);
  if (gesher::IsEventfd(fd)) return gesher::EventfdRead(fd, buf, count);
  if (gesher::IsTimerfd(fd)) return gesher::TimerfdRead(fd, buf, count);
  ssize_t n = gesher::host::read()(fd, buf, count);
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t write(int fd, const void* buf, size_t count) {
  if (gesher::IsBinderFd(fd)) {
    errno = EINVAL;
    return -1;
  }
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (gesher::IsEventfd(fd)) return gesher::EventfdWrite(fd, buf, count);
  if (gesher::IsNetlink(fd)) {
    struct iovec iov{const_cast<void*>(buf), count};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    return gesher::NetlinkSend(fd, &msg, 0);
  }
  int seal_error = gesher::MemfdWriteError(fd, true, 0, count);
  if (seal_error != 0) {
    errno = seal_error;
    return -1;
  }
  ssize_t n = gesher::host::write()(fd, buf, count);
  if (n < 0) return gesher::FailWithLastError();
  if (n > 0) gesher::InotifyNoteWrite(fd);
  return n;
}

ssize_t pread(int fd, void* buf, size_t count, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  ssize_t n = gesher::host::pread()(fd, buf, count, offset);
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t pread64(int fd, void* buf, size_t count, off_t offset) {
  return pread(fd, buf, count, offset);
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  int seal_error = gesher::MemfdWriteError(fd, false, static_cast<uint64_t>(offset), count);
  if (seal_error != 0) {
    errno = seal_error;
    return -1;
  }
  // Linux pwrite on an O_APPEND description writes at the end.
  if (gesher::IsAppendMode(fd)) return write(fd, buf, count);
  ssize_t n = gesher::host::pwrite()(fd, buf, count, offset);
  if (n < 0) return gesher::FailWithLastError();
  if (n > 0) gesher::InotifyNoteWrite(fd);
  return n;
}

ssize_t pwrite64(int fd, const void* buf, size_t count, off_t offset) {
  return pwrite(fd, buf, count, offset);
}

ssize_t readv(int fd, const struct iovec* iov, int iovcnt) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  if (gesher::IsInotify(fd) || gesher::IsEventfd(fd) || gesher::IsTimerfd(fd)) {
    size_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
      ssize_t n = read(fd, iov[i].iov_base, iov[i].iov_len);
      if (n < 0) return total > 0 ? static_cast<ssize_t>(total) : -1;
      total += static_cast<size_t>(n);
      if (static_cast<size_t>(n) < iov[i].iov_len) break;
    }
    return static_cast<ssize_t>(total);
  }
  using Fn = ssize_t (*)(int, const struct iovec*, int);
  static Fn fn = gesher::host::Resolve<Fn>("readv");
  ssize_t n = fn(fd, iov, iovcnt);
  if (n < 0) return gesher::FailWithLastError();
  return n;
}

ssize_t writev(int fd, const struct iovec* iov, int iovcnt) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  size_t total_requested = 0;
  for (int i = 0; i < iovcnt; ++i) total_requested += iov[i].iov_len;
  int seal_error = gesher::MemfdWriteError(fd, true, 0, total_requested);
  if (seal_error != 0) {
    errno = seal_error;
    return -1;
  }
  if (gesher::IsEventfd(fd) || gesher::IsNetlink(fd)) {
    size_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
      ssize_t n = write(fd, iov[i].iov_base, iov[i].iov_len);
      if (n < 0) return total > 0 ? static_cast<ssize_t>(total) : -1;
      total += static_cast<size_t>(n);
      if (static_cast<size_t>(n) < iov[i].iov_len) break;
    }
    return static_cast<ssize_t>(total);
  }
  using Fn = ssize_t (*)(int, const struct iovec*, int);
  static Fn fn = gesher::host::Resolve<Fn>("writev");
  ssize_t n = fn(fd, iov, iovcnt);
  if (n < 0) return gesher::FailWithLastError();
  if (n > 0) gesher::InotifyNoteWrite(fd);
  return n;
}

ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  size_t total = 0;
  for (int i = 0; i < iovcnt; ++i) {
    ssize_t n = pread(fd, iov[i].iov_base, iov[i].iov_len, offset + static_cast<off_t>(total));
    if (n < 0) return total > 0 ? static_cast<ssize_t>(total) : -1;
    total += static_cast<size_t>(n);
    if (static_cast<size_t>(n) < iov[i].iov_len) break;
  }
  return static_cast<ssize_t>(total);
}

ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
  if (gesher::RefuseIo(fd)) return -1;
  gesher::FileOperationLease lease(fd);
  if (lease.Error()) return errno = lease.Error(), -1;
  size_t total = 0;
  for (int i = 0; i < iovcnt; ++i) {
    ssize_t n = pwrite(fd, iov[i].iov_base, iov[i].iov_len, offset + static_cast<off_t>(total));
    if (n < 0) return total > 0 ? static_cast<ssize_t>(total) : -1;
    total += static_cast<size_t>(n);
    if (static_cast<size_t>(n) < iov[i].iov_len) break;
  }
  return static_cast<ssize_t>(total);
}

off_t lseek(int fd, off_t offset, int whence) {
  if (gesher::RefuseIo(fd)) return -1;
  // Rewinding a directory resets its getdents64 position, as on Linux.
  if (whence == SEEK_SET && offset == 0 && gesher::DirentRewind(fd)) return 0;
  off_t result = gesher::host::lseek()(fd, offset, whence);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

off_t lseek64(int fd, off_t offset, int whence) { return lseek(fd, offset, whence); }

int dup(int old_fd) {
  int fd = gesher::host::dup()(old_fd);
  if (fd < 0) return gesher::FailWithLastError();
  gesher::DupOfd(old_fd, fd);
  gesher::CopyMemfdRegistration(old_fd, fd);
  gesher::CopySocketRegistration(old_fd, fd);
  gesher::CopyEventRegistration(old_fd, fd);
  gesher::CopyNetlinkRegistration(old_fd, fd);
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

int fallocate(int fd, int mode, off_t offset, off_t len) {
  // Linux modes: 0 (extend), FALLOC_FL_KEEP_SIZE 1, PUNCH_HOLE 2,
  // COLLAPSE_RANGE 8, ZERO_RANGE 16, INSERT_RANGE 32, UNSHARE_RANGE 64.
  if (offset < 0 || len <= 0) {
    errno = EINVAL;
    return -1;
  }
  uint64_t end = static_cast<uint64_t>(offset) + static_cast<uint64_t>(len);
  int seal_error = gesher::MemfdGrowError(fd, end);
  if (seal_error != 0) {
    errno = seal_error;
    return -1;
  }
  struct stat st;
  if (gesher::host::fstat()(fd, &st) < 0) return gesher::FailWithLastError();
  if (mode == 0 || mode == 1) {
    // Preallocate with F_PREALLOCATE, then size the file (mode 0).
    struct {
      uint32_t fst_flags;
      int fst_posmode;
      off_t fst_offset;
      off_t fst_length;
      off_t fst_bytesalloc;
    } prealloc{0x00000002 /* F_ALLOCATEALL */, 3 /* F_PEOFPOSMODE */, 0, static_cast<off_t>(end), 0};
    gesher::host::fcntl()(fd, 42 /* F_PREALLOCATE */, &prealloc);
    if (mode == 0 && end > static_cast<uint64_t>(st.st_size)) {
      if (gesher::host::ftruncate()(fd, static_cast<off_t>(end)) < 0) {
        return gesher::FailWithLastError();
      }
    }
    return 0;
  }
  if (mode & 2) {  // PUNCH_HOLE (with KEEP_SIZE)
    // Darwin has no hole punching; zero the range (same observable bytes,
    // different block allocation).
    char zeros[8192] = {};
    uint64_t pos = static_cast<uint64_t>(offset);
    while (pos < end && pos < static_cast<uint64_t>(st.st_size)) {
      size_t chunk = end - pos < sizeof(zeros) ? static_cast<size_t>(end - pos) : sizeof(zeros);
      ssize_t n = gesher::host::pwrite()(fd, zeros, chunk, static_cast<off_t>(pos));
      if (n < 0) return gesher::FailWithLastError();
      pos += static_cast<uint64_t>(n);
    }
    return 0;
  }
  errno = EOPNOTSUPP;
  return -1;
}

int posix_fallocate(int fd, off_t offset, off_t len) {
  int result = fallocate(fd, 0, offset, len);
  return result < 0 ? errno : 0;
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
      va_end(ap);
      return gesher::GetMemfdSeals(fd);
    case F_ADD_SEALS: {
      unsigned seals = va_arg(ap, unsigned);
      va_end(ap);
      return gesher::AddMemfdSeals(fd, seals);
    }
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

namespace gesher {
namespace {

bool IsPipeFd(int fd) {
  struct stat st;
  return host::fstat()(fd, &st) == 0 && S_ISFIFO(st.st_mode);
}

}  // namespace

int PipeCapacity() { return 65536; }  // Darwin's fixed pipe capacity

}  // namespace gesher

extern "C" {

int pipe2(int fds[2], int flags) {
  if (flags & ~(O_CLOEXEC | O_NONBLOCK | O_DIRECT)) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(int*);
  static Fn fn = gesher::host::Resolve<Fn>("pipe");
  int pair[2];
  if (fn(pair) < 0) return gesher::FailWithLastError();
  for (int i = 0; i < 2; ++i) {
    if (flags & O_CLOEXEC) gesher::host::fcntl()(pair[i], F_SETFD, FD_CLOEXEC);
    if (flags & O_NONBLOCK) gesher::host::fcntl()(pair[i], F_SETFL, gesher::darwin_flags::kHostNonblock);
    gesher::RegisterOfd(pair[i], (i == 0 ? O_RDONLY : O_WRONLY) |
                                     (flags & O_NONBLOCK ? O_NONBLOCK : 0));
    fds[i] = pair[i];
  }
  return 0;
}

int pipe(int fds[2]) { return pipe2(fds, 0); }

// splice/tee/sendfile: correct copy loops over the native I/O (Darwin has
// no splice; its sendfile has a different signature and only sends files).
ssize_t sendfile(int out_fd, int in_fd, off_t* offset, size_t count) {
  char buffer[65536];
  size_t total = 0;
  while (total < count) {
    size_t chunk = count - total < sizeof(buffer) ? count - total : sizeof(buffer);
    ssize_t n;
    if (offset != nullptr) {
      n = pread(in_fd, buffer, chunk, *offset);
    } else {
      n = read(in_fd, buffer, chunk);
    }
    if (n < 0) {
      if (total > 0) return static_cast<ssize_t>(total);
      return -1;
    }
    if (n == 0) break;
    ssize_t written = 0;
    while (written < n) {
      ssize_t w = write(out_fd, buffer + written, static_cast<size_t>(n - written));
      if (w < 0) {
        if (total > 0 || written > 0) {
          if (offset != nullptr) *offset += written;
          return static_cast<ssize_t>(total + written);
        }
        return -1;
      }
      written += w;
    }
    if (offset != nullptr) *offset += n;
    total += static_cast<size_t>(n);
  }
  return static_cast<ssize_t>(total);
}

ssize_t splice(int fd_in, off_t* off_in, int fd_out, off_t* off_out, size_t len,
               unsigned int flags) {
  bool in_is_pipe = gesher::IsPipeFd(fd_in);
  bool out_is_pipe = gesher::IsPipeFd(fd_out);
  if (!in_is_pipe && !out_is_pipe) {
    errno = EINVAL;  // Linux: at least one end must be a pipe
    return -1;
  }
  if (in_is_pipe && off_in != nullptr) {
    errno = ESPIPE;
    return -1;
  }
  if (out_is_pipe && off_out != nullptr) {
    errno = ESPIPE;
    return -1;
  }
  (void)flags;
  char buffer[65536];
  size_t total = 0;
  while (total < len) {
    size_t chunk = len - total < sizeof(buffer) ? len - total : sizeof(buffer);
    ssize_t n = off_in != nullptr ? pread(fd_in, buffer, chunk, *off_in) : read(fd_in, buffer, chunk);
    if (n < 0) {
      if (total > 0) return static_cast<ssize_t>(total);
      return -1;
    }
    if (n == 0) break;
    ssize_t written = 0;
    while (written < n) {
      ssize_t w = off_out != nullptr ? pwrite(fd_out, buffer + written,
                                              static_cast<size_t>(n - written), *off_out)
                                     : write(fd_out, buffer + written,
                                             static_cast<size_t>(n - written));
      if (w < 0) {
        if (total > 0 || written > 0) return static_cast<ssize_t>(total + written);
        return -1;
      }
      written += w;
      if (off_out != nullptr) *off_out += w;
    }
    if (off_in != nullptr) *off_in += n;
    total += static_cast<size_t>(n);
    // A pipe read returns what is there; do not block for more.
    if (in_is_pipe) break;
  }
  return static_cast<ssize_t>(total);
}

ssize_t tee(int fd_in, int fd_out, size_t len, unsigned int flags) {
  if (!gesher::IsPipeFd(fd_in) || !gesher::IsPipeFd(fd_out)) {
    errno = EINVAL;
    return -1;
  }
  // Read the chunk, write it to the output, then write it back to the
  // input pipe so the input keeps its data (single-reader assumption; a
  // concurrent writer can interleave, which Linux's tee forbids).
  char buffer[65536];
  size_t chunk = len < sizeof(buffer) ? len : sizeof(buffer);
  ssize_t n = read(fd_in, buffer, chunk);
  if (n <= 0) return n;
  ssize_t written = 0;
  while (written < n) {
    ssize_t w = write(fd_out, buffer + written, static_cast<size_t>(n - written));
    if (w < 0) break;
    written += w;
  }
  ssize_t back = 0;
  while (back < n) {
    ssize_t w = write(fd_in, buffer + back, static_cast<size_t>(n - back));
    if (w < 0) break;
    back += w;
  }
  (void)flags;
  return written;
}

ssize_t vmsplice(int fd, const struct iovec* iov, size_t nr_segs, unsigned int flags) {
  if (!gesher::IsPipeFd(fd)) {
    errno = EBADF;
    return -1;
  }
  (void)flags;
  return writev(fd, iov, static_cast<int>(nr_segs));
}

}  // extern "C"
