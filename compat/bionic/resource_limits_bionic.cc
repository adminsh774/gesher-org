// gesher bionic shim: RLIMIT_NOFILE and RLIMIT_FSIZE on loaded code's file
// calls (roadmap N38, docs/resource-limits.md).
//
// WrapResourceLimits runs last (from RegisterProcess) and wraps the table's
// own entries, so every route into them (the libc imports, syscall(2), the
// x86-64 `syscall` instruction and the arm64 translator's system calls, which
// all resolve names in this table) meets the limits:
//
//   RLIMIT_NOFILE  a call that makes a descriptor fails with EMFILE when no
//                  descriptor below the soft limit is free (descriptors are
//                  the CRT's, lowest first, as Linux's); dup2/dup3 to one at
//                  or above it fail with EBADF, F_DUPFD from one with EINVAL.
//                  A descriptor that a concurrent call took first is closed
//                  again and the call fails with EMFILE.
//   RLIMIT_FSIZE   on regular files, as Linux's generic_write_check_limits and
//                  inode_newsize_ok: a write at or past the limit raises
//                  SIGXFSZ and fails with EFBIG, one that crosses it is short;
//                  growing a file past it (ftruncate, truncate, fallocate,
//                  posix_fallocate) raises SIGXFSZ and fails with EFBIG.
//
// With the default limits (8192 descriptors, an unlimited file size) each
// wrapper only reads the limit and calls the original.

#include "shim_internal.h"

#include <gesher/resource_limits.h>

#if !defined(__APPLE__)
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include <errno.h>
#if !defined(__APPLE__)
#include <io.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

namespace gesher::bionic {

namespace {

constexpr int kSigxfsz = 25;
constexpr int kFDupfd = 0;
constexpr int kFGetfl = 3;
constexpr int kFDupfdCloexec = 1030;
constexpr int kOAppend = 02000;
constexpr int kFallocKeepSize = 1;
constexpr int kIovMax = 1024;

using Fn6 = int64_t(BIONIC_SYSV*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
using CloseFn = int(BIONIC_SYSV*)(int);
using RaiseFn = int(BIONIC_SYSV*)(int);
using LseekFn = int64_t(BIONIC_SYSV*)(int, int64_t, int);
using FcntlFn = int(BIONIC_SYSV*)(int, int, uint64_t);
using WriteFn = int64_t(BIONIC_SYSV*)(int, const void*, size_t);
using PwriteFn = int64_t(BIONIC_SYSV*)(int, const void*, size_t, int64_t);
using WriteChkFn = int64_t(BIONIC_SYSV*)(int, const void*, size_t, size_t);
using PwriteChkFn = int64_t(BIONIC_SYSV*)(int, const void*, size_t, int64_t, size_t);
using WritevFn = int64_t(BIONIC_SYSV*)(int, const iovec*, int);
using PwritevFn = int64_t(BIONIC_SYSV*)(int, const iovec*, int, int64_t);
using FtruncateFn = int(BIONIC_SYSV*)(int, int64_t);
using TruncateFn = int(BIONIC_SYSV*)(const char*, int64_t);
using FallocateFn = int(BIONIC_SYSV*)(int, int, int64_t, int64_t);
using PosixFallocateFn = int(BIONIC_SYSV*)(int, int64_t, int64_t);

// The originals the wrappers use themselves.
CloseFn g_close = nullptr;
RaiseFn g_raise = nullptr;
LseekFn g_lseek = nullptr;
FcntlFn g_fcntl = nullptr;

// --- RLIMIT_NOFILE ---

int FdLimit() {
  const rlim_t limit = CurrentLimit(RLIMIT_NOFILE);
  return limit >= static_cast<rlim_t>(kDescriptorTableSize) ? kDescriptorTableSize : static_cast<int>(limit);
}

bool Limited(int limit) { return limit < kDescriptorTableSize; }

// Whether `count` descriptors at or above `from` are free below the limit.
bool FreeBelowLimit(int limit, int count, int from = 0) {
  for (int fd = from; count > 0; --count, ++fd) {
    fd = LowestFreeDescriptor(fd, limit);
    if (fd < 0) return false;
  }
  return true;
}

void CloseQuietly(int fd) {
  const int saved = errno;
  if (g_close != nullptr) g_close(fd);
  errno = saved;
}

// A descriptor a call made: one at or past the limit (another thread took
// the last free one first) is given back, as EMFILE.
int64_t KeepWithinLimit(int fd) {
  if (fd < 0) return fd;
  if (fd >= FdLimit()) {
    CloseQuietly(fd);
    return errno = EMFILE, -1;
  }
  return fd;
}

constexpr int kNewFdSlots = 24;
Fn6 g_new_fd[kNewFdSlots];

template <int N>
int64_t BIONIC_SYSV NewFd(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const int limit = FdLimit();
  if (Limited(limit) && !FreeBelowLimit(limit, 1)) return errno = EMFILE, -1;
  const int fd = static_cast<int>(g_new_fd[N](a, b, c, d, e, f));
  return KeepWithinLimit(fd);
}

template <size_t... I>
constexpr std::array<Fn6, sizeof...(I)> NewFdEntries(std::index_sequence<I...>) {
  return {&NewFd<static_cast<int>(I)>...};
}
constexpr auto kNewFdEntries = NewFdEntries(std::make_index_sequence<kNewFdSlots>());

// pipe/pipe2 (the pair at argument 0) and socketpair (argument 3).
constexpr int kPairSlots = 4;
Fn6 g_pair[kPairSlots];
int g_pair_argument[kPairSlots];

template <int N>
int64_t BIONIC_SYSV NewFdPair(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const int limit = FdLimit();
  if (Limited(limit) && !FreeBelowLimit(limit, 2)) return errno = EMFILE, -1;
  const int result = static_cast<int>(g_pair[N](a, b, c, d, e, f));
  if (result != 0) return result;
  const uint64_t args[] = {a, b, c, d, e, f};
  int* fds = reinterpret_cast<int*>(args[g_pair_argument[N]]);
  const int now = FdLimit();
  if (fds[0] >= now || fds[1] >= now) {
    CloseQuietly(fds[0]);
    CloseQuietly(fds[1]);
    return errno = EMFILE, -1;
  }
  return 0;
}

template <size_t... I>
constexpr std::array<Fn6, sizeof...(I)> PairEntries(std::index_sequence<I...>) {
  return {&NewFdPair<static_cast<int>(I)>...};
}
constexpr auto kPairEntries = PairEntries(std::make_index_sequence<kPairSlots>());

Fn6 g_dup2 = nullptr;
Fn6 g_dup3 = nullptr;
Fn6 g_fcntl_entry = nullptr;

// dup2(fd, fd) only checks fd; any other target must be below the limit.
int64_t BIONIC_SYSV Dup2Limited(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const int oldfd = static_cast<int>(a), newfd = static_cast<int>(b);
  if (oldfd != newfd && newfd >= 0 && newfd >= FdLimit()) return errno = EBADF, -1;
  return static_cast<int>(g_dup2(a, b, c, d, e, f));
}

int64_t BIONIC_SYSV Dup3Limited(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const int oldfd = static_cast<int>(a), newfd = static_cast<int>(b);
  if (oldfd != newfd && newfd >= 0 && newfd >= FdLimit()) return errno = EBADF, -1;
  return static_cast<int>(g_dup3(a, b, c, d, e, f));
}

int64_t BIONIC_SYSV FcntlLimited(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  const int cmd = static_cast<int>(b);
  if (cmd != kFDupfd && cmd != kFDupfdCloexec) return static_cast<int>(g_fcntl_entry(a, b, c, d, e, f));
  const int from = static_cast<int>(c);
  const int limit = FdLimit();
  if (Limited(limit) && from >= 0) {
    if (from >= limit) return errno = EINVAL, -1;
    if (LowestFreeDescriptor(from, limit) < 0) return errno = EMFILE, -1;
  }
  const int fd = static_cast<int>(g_fcntl_entry(a, b, c, d, e, f));
  return KeepWithinLimit(fd);
}

// --- RLIMIT_FSIZE ---

rlim_t FileSizeLimit() { return CurrentLimit(RLIMIT_FSIZE); }

#if defined(__APPLE__)
// The fd itself is the handle; -1 when it is not a regular file.
int RegularFileHandle(int fd) {
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
  return fd;
}

int64_t FileSize(int fd) {
  struct stat st {};
  return fstat(fd, &st) == 0 ? static_cast<int64_t>(st.st_size) : -1;
}
#else
HANDLE RegularFileHandle(int fd) {
  const int saved = errno;  // a descriptor without a handle sets EBADF
  const intptr_t raw = _get_osfhandle(fd);
  errno = saved;
  if (raw == -1 || raw == -2 || raw == 0) return nullptr;
  HANDLE h = reinterpret_cast<HANDLE>(raw);
  if (GetFileType(h) != FILE_TYPE_DISK) return nullptr;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return nullptr;
  }
  return h;
}

int64_t FileSize(HANDLE h) {
  LARGE_INTEGER size{};
  return GetFileSizeEx(h, &size) ? size.QuadPart : -1;
}
#endif

void RaiseXfsz() {
  const int saved = errno;
  if (g_raise != nullptr) g_raise(kSigxfsz);
  errno = saved;
}

// Whether a write of `*count` bytes at `position` (-1: the file's offset)
// may go ahead, and how much of it: false with EFBIG (SIGXFSZ raised) when
// none of it may; `*count` cut to the room left below the limit. A count the
// limit does not apply to (no limit, not a regular file, an offset that
// cannot be read) is left exactly as given: the write reports the rest.
bool AllowedCount(int fd, int64_t position, uint64_t* count) {
  const rlim_t limit = FileSizeLimit();
  if (limit == RLIM_INFINITY || *count == 0) return true;
#if defined(__APPLE__)
  const int h = RegularFileHandle(fd);
  if (h < 0) return true;
#else
  HANDLE h = RegularFileHandle(fd);
  if (h == nullptr) return true;
#endif
  const int saved = errno;
  const int flags = g_fcntl != nullptr ? g_fcntl(fd, kFGetfl, 0) : -1;
  if (flags >= 0 && (flags & kOAppend) != 0) {
    position = FileSize(h);  // an append (also pwrite's, as Linux's) writes at the end
  } else if (position < 0) {
    position = g_lseek != nullptr ? g_lseek(fd, 0, SEEK_CUR) : -1;
  }
  errno = saved;
  if (position < 0) return true;
  if (static_cast<uint64_t>(position) >= limit) {
    RaiseXfsz();
    errno = EFBIG;
    return false;
  }
  *count = std::min<uint64_t>(*count, limit - static_cast<uint64_t>(position));
  return true;
}

// Whether making the file at least `size` bytes long passes the limit;
// raises SIGXFSZ when not.
#if defined(__APPLE__)
bool GrowthAllowed(int h, int64_t size) {
  const rlim_t limit = FileSizeLimit();
  if (limit == RLIM_INFINITY || h < 0 || size < 0) return true;
#else
bool GrowthAllowed(HANDLE h, int64_t size) {
  const rlim_t limit = FileSizeLimit();
  if (limit == RLIM_INFINITY || h == nullptr || size < 0) return true;
#endif
  const int64_t current = FileSize(h);
  if (current >= size || static_cast<uint64_t>(size) <= limit) return true;
  RaiseXfsz();
  return false;
}

WriteFn g_write = nullptr;
PwriteFn g_pwrite = nullptr;
WriteChkFn g_write_chk = nullptr;
PwriteChkFn g_pwrite_chk = nullptr;
WritevFn g_writev = nullptr;
PwritevFn g_pwritev = nullptr;
FtruncateFn g_ftruncate = nullptr;
TruncateFn g_truncate = nullptr;
FallocateFn g_fallocate = nullptr;
PosixFallocateFn g_posix_fallocate = nullptr;

int64_t BIONIC_SYSV WriteLimited(int fd, const void* buf, size_t n) {
  uint64_t count = n;
  if (!AllowedCount(fd, -1, &count)) return -1;
  return g_write(fd, buf, static_cast<size_t>(count));
}

int64_t BIONIC_SYSV PwriteLimited(int fd, const void* buf, size_t n, int64_t off) {
  uint64_t count = n;
  if (off >= 0 && !AllowedCount(fd, off, &count)) return -1;
  return g_pwrite(fd, buf, static_cast<size_t>(count), off);
}

int64_t BIONIC_SYSV WriteChkLimited(int fd, const void* buf, size_t n, size_t buf_size) {
  // The fortify check sees the caller's count; the write the allowed part.
  if (n > buf_size) return g_write_chk(fd, buf, n, buf_size);
  uint64_t count = n;
  if (!AllowedCount(fd, -1, &count)) return -1;
  return g_write_chk(fd, buf, static_cast<size_t>(count), buf_size);
}

int64_t BIONIC_SYSV PwriteChkLimited(int fd, const void* buf, size_t n, int64_t off, size_t buf_size) {
  if (n > buf_size || off < 0) return g_pwrite_chk(fd, buf, n, off, buf_size);
  uint64_t count = n;
  if (!AllowedCount(fd, off, &count)) return -1;
  return g_pwrite_chk(fd, buf, static_cast<size_t>(count), off, buf_size);
}

// The first `count` bytes of `iov`, in `out` (which has room for kIovMax).
int TrimVector(const iovec* iov, int n, uint64_t count, iovec* out) {
  int used = 0;
  for (int i = 0; i < n && count > 0; ++i) {
    out[used] = iov[i];
    if (out[used].iov_len > count) out[used].iov_len = static_cast<size_t>(count);
    count -= out[used].iov_len;
    ++used;
  }
  return used;
}

// Vector writes: the total the limit allows, or the call unchanged when
// the vector is not one the kernel would take (it reports that itself).
template <typename Call>
int64_t VectorWrite(int fd, const iovec* iov, int n, int64_t position, Call call) {
  if (FileSizeLimit() == RLIM_INFINITY || iov == nullptr || n <= 0 || n > kIovMax) return call(iov, n);
  uint64_t total = 0;
  for (int i = 0; i < n; ++i) {
    if (iov[i].iov_len > static_cast<size_t>(INT64_MAX) - total) return call(iov, n);
    total += iov[i].iov_len;
  }
  uint64_t allowed = total;
  if (!AllowedCount(fd, position, &allowed)) return -1;
  if (allowed == total) return call(iov, n);
  iovec trimmed[kIovMax];
  const int used = TrimVector(iov, n, allowed, trimmed);
  return call(trimmed, used);
}

int64_t BIONIC_SYSV WritevLimited(int fd, const iovec* iov, int n) {
  return VectorWrite(fd, iov, n, -1, [&](const iovec* v, int c) { return g_writev(fd, v, c); });
}

int64_t BIONIC_SYSV PwritevLimited(int fd, const iovec* iov, int n, int64_t off) {
  if (off < 0) return g_pwritev(fd, iov, n, off);
  return VectorWrite(fd, iov, n, off, [&](const iovec* v, int c) { return g_pwritev(fd, v, c, off); });
}

int BIONIC_SYSV FtruncateLimited(int fd, int64_t length) {
  if (FileSizeLimit() != RLIM_INFINITY && !GrowthAllowed(RegularFileHandle(fd), length)) {
    return errno = EFBIG, -1;
  }
  return g_ftruncate(fd, length);
}

int BIONIC_SYSV TruncateLimited(const char* path, int64_t length) {
  const rlim_t limit = FileSizeLimit();
  if (limit != RLIM_INFINITY && length >= 0 && static_cast<uint64_t>(length) > limit && path != nullptr) {
    // stat, not open: opening a FIFO would wait for a peer.
    const int saved = errno;
    struct stat st;
    const bool grows_regular = ::stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size < length;
    errno = saved;  // a path stat cannot read: truncate reports why
    if (grows_regular) {
      RaiseXfsz();
      return errno = EFBIG, -1;
    }
  }
  return g_truncate(path, length);
}

int BIONIC_SYSV FallocateLimited(int fd, int mode, int64_t off, int64_t len) {
  if (FileSizeLimit() != RLIM_INFINITY && (mode & kFallocKeepSize) == 0 && off >= 0 && len > 0 &&
      off <= INT64_MAX - len && !GrowthAllowed(RegularFileHandle(fd), off + len)) {
    return errno = EFBIG, -1;
  }
  return g_fallocate(fd, mode, off, len);
}

int BIONIC_SYSV PosixFallocateLimited(int fd, int64_t off, int64_t len) {
  if (FileSizeLimit() != RLIM_INFINITY && off >= 0 && len > 0 && off <= INT64_MAX - len &&
      !GrowthAllowed(RegularFileHandle(fd), off + len)) {
    return EFBIG;  // posix_fallocate returns the error
  }
  return g_posix_fallocate(fd, off, len);
}

template <typename Fn>
Fn Original(SymbolTable& t, const char* name) {
  auto it = t.find(name);
  return it != t.end() ? reinterpret_cast<Fn>(it->second) : nullptr;
}

template <typename Fn>
void Wrap(SymbolTable& t, const char* name, Fn* original, Fn wrapper) {
  auto it = t.find(name);
  if (it == t.end() || it->second == nullptr) return;
  *original = reinterpret_cast<Fn>(it->second);
  it->second = reinterpret_cast<void*>(wrapper);
}

}  // namespace

void WrapResourceLimits(SymbolTable& t) {
  g_close = Original<CloseFn>(t, "close");
  g_raise = Original<RaiseFn>(t, "raise");
  g_lseek = Original<LseekFn>(t, "lseek");
  g_fcntl = Original<FcntlFn>(t, "fcntl");

  // Each call that makes one new descriptor, with the lowest free number.
  static const char* const kNewFd[] = {
      "open", "open64", "__open_2", "openat", "openat64", "__openat_2", "creat", "creat64", "dup",
      "socket", "accept", "accept4", "eventfd", "epoll_create", "epoll_create1", "memfd_create",
      "inotify_init", "inotify_init1", "timerfd_create"};
  static_assert(sizeof(kNewFd) / sizeof(kNewFd[0]) <= kNewFdSlots, "a slot per call");
  int slot = 0;
  for (const char* name : kNewFd) {
    auto it = t.find(name);
    if (it == t.end() || it->second == nullptr) continue;
    g_new_fd[slot] = reinterpret_cast<Fn6>(it->second);
    it->second = reinterpret_cast<void*>(kNewFdEntries[slot]);
    ++slot;
  }
  static const struct { const char* name; int argument; } kPairs[] = {
      {"pipe", 0}, {"pipe2", 0}, {"socketpair", 3}};
  static_assert(sizeof(kPairs) / sizeof(kPairs[0]) <= kPairSlots, "a slot per call");
  slot = 0;
  for (const auto& pair : kPairs) {
    auto it = t.find(pair.name);
    if (it == t.end() || it->second == nullptr) continue;
    g_pair[slot] = reinterpret_cast<Fn6>(it->second);
    g_pair_argument[slot] = pair.argument;
    it->second = reinterpret_cast<void*>(kPairEntries[slot]);
    ++slot;
  }
  Wrap<Fn6>(t, "dup2", &g_dup2, &Dup2Limited);
  Wrap<Fn6>(t, "dup3", &g_dup3, &Dup3Limited);
  Wrap<Fn6>(t, "fcntl", &g_fcntl_entry, &FcntlLimited);

  Wrap<WriteFn>(t, "write", &g_write, &WriteLimited);
  Wrap<PwriteFn>(t, "pwrite", &g_pwrite, &PwriteLimited);
  Wrap<PwriteFn>(t, "pwrite64", &g_pwrite, &PwriteLimited);
  Wrap<WriteChkFn>(t, "__write_chk", &g_write_chk, &WriteChkLimited);
  Wrap<PwriteChkFn>(t, "__pwrite_chk", &g_pwrite_chk, &PwriteChkLimited);
  Wrap<PwriteChkFn>(t, "__pwrite64_chk", &g_pwrite_chk, &PwriteChkLimited);
  Wrap<WritevFn>(t, "writev", &g_writev, &WritevLimited);
  Wrap<PwritevFn>(t, "pwritev", &g_pwritev, &PwritevLimited);
  Wrap<PwritevFn>(t, "pwritev64", &g_pwritev, &PwritevLimited);
  Wrap<FtruncateFn>(t, "ftruncate", &g_ftruncate, &FtruncateLimited);
  Wrap<FtruncateFn>(t, "ftruncate64", &g_ftruncate, &FtruncateLimited);
  Wrap<TruncateFn>(t, "truncate", &g_truncate, &TruncateLimited);
  Wrap<TruncateFn>(t, "truncate64", &g_truncate, &TruncateLimited);
  Wrap<FallocateFn>(t, "fallocate", &g_fallocate, &FallocateLimited);
  Wrap<FallocateFn>(t, "fallocate64", &g_fallocate, &FallocateLimited);
  Wrap<PosixFallocateFn>(t, "posix_fallocate", &g_posix_fallocate, &PosixFallocateLimited);
  Wrap<PosixFallocateFn>(t, "posix_fallocate64", &g_posix_fallocate, &PosixFallocateLimited);
}

}  // namespace gesher::bionic
