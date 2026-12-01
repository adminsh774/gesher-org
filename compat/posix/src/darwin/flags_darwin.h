// Linux <-> Darwin open/status flag translation (ADR 0008: gesher-base
// speaks Linux's O_* values; Darwin's differ). The host values are
// Darwin's sys/fcntl.h numbers, spelled out because <fcntl.h> here is
// gesher-base's Linux-valued shadow.
#pragma once

#include <fcntl.h>

namespace gesher {
namespace darwin_flags {

inline constexpr int kHostNonblock = 0x0004;
inline constexpr int kHostAppend = 0x0008;
inline constexpr int kHostAsync = 0x0040;
inline constexpr int kHostSync = 0x0080;
inline constexpr int kHostNofollow = 0x0100;
inline constexpr int kHostCreat = 0x0200;
inline constexpr int kHostTrunc = 0x0400;
inline constexpr int kHostExcl = 0x0800;
inline constexpr int kHostNoctty = 0x20000;
inline constexpr int kHostDirectory = 0x100000;
inline constexpr int kHostDsync = 0x400000;
inline constexpr int kHostCloexec = 0x1000000;

// Linux open flags -> Darwin open flags. O_PATH, O_TMPFILE, O_DIRECT and
// O_NOATIME have no Darwin flag: callers handle them (O_PATH/O_TMPFILE by
// emulation, O_DIRECT by F_NOCACHE after open, O_NOATIME accepted and
// ignored — Darwin has no per-open noatime).
inline int OpenFlags(int linux_flags) {
  int host = linux_flags & O_ACCMODE;
  if (linux_flags & O_CREAT) host |= kHostCreat;
  if (linux_flags & O_EXCL) host |= kHostExcl;
  if (linux_flags & O_NOCTTY) host |= kHostNoctty;
  if (linux_flags & O_TRUNC) host |= kHostTrunc;
  if (linux_flags & O_APPEND) host |= kHostAppend;
  if (linux_flags & O_NONBLOCK) host |= kHostNonblock;
  if (linux_flags & O_DSYNC) host |= kHostDsync;
  if (linux_flags & O_ASYNC) host |= kHostAsync;
  if (linux_flags & O_DIRECTORY) host |= kHostDirectory;
  if (linux_flags & O_NOFOLLOW) host |= kHostNofollow;
  if (linux_flags & O_CLOEXEC) host |= kHostCloexec;
  if (linux_flags & O_SYNC) host |= kHostSync;
  return host;
}

// Darwin status flags (F_GETFL) -> Linux status flags.
inline int StatusFlags(int host_flags) {
  int linux_flags = host_flags & O_ACCMODE;
  if (host_flags & kHostAppend) linux_flags |= O_APPEND;
  if (host_flags & kHostNonblock) linux_flags |= O_NONBLOCK;
  if (host_flags & kHostAsync) linux_flags |= O_ASYNC;
  if (host_flags & kHostSync) linux_flags |= O_SYNC;
  if (host_flags & kHostDsync) linux_flags |= O_DSYNC;
  return linux_flags;
}

// Linux F_SETFL argument -> Darwin F_SETFL argument (modifiable bits only;
// the caller preserves the rest of the host flags).
inline int SetflFlags(int linux_flags) {
  int host = 0;
  if (linux_flags & O_APPEND) host |= kHostAppend;
  if (linux_flags & O_NONBLOCK) host |= kHostNonblock;
  if (linux_flags & O_ASYNC) host |= kHostAsync;
  return host;
}

}  // namespace darwin_flags
}  // namespace gesher
