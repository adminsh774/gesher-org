// gesher-base: <sys/uio.h>.
#pragma once

#if __has_include_next(<sys/uio.h>)
// Chain to the host header where one exists (Darwin, Linux). mingw has
// no <sys/uio.h> to chain to — and the AOSP TUs compile with __linux__
// defined for the guest ABI, so a platform guard cannot tell — the
// declarations below cover it.
#include_next <sys/uio.h>
#endif

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
// mingw has no <sys/uio.h>; Darwin's provides struct iovec natively.
struct iovec {
  void* iov_base;
  size_t iov_len;
};
#endif

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif

ssize_t readv(int fd, const struct iovec* iov, int iovcnt);
ssize_t writev(int fd, const struct iovec* iov, int iovcnt);
ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset);
ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset);
ssize_t process_vm_readv(pid_t pid, const struct iovec* local_iov, unsigned long liovcnt,
                         const struct iovec* remote_iov, unsigned long riovcnt,
                         unsigned long flags);

#ifdef __cplusplus
}
#endif
