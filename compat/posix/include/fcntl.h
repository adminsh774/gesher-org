// gesher-base: <fcntl.h> with Linux's open flags.
//
// Android's Java libraries pass Linux's O_* numbers to native code
// (OsConstants.O_CREAT == 64), so open() and fcntl() take Linux values and
// gesher-base opens files with them (src/path.cc). The CRT's own names
// (_O_CREAT, _O_BINARY, ...) keep their values. See
// docs/decisions/0008-linux-abi.md.
#pragma once

// The host's struct flock has its own field order (Darwin's differs from
// Linux's); rename it out of the way so the Linux-layout one below is what
// AOSP code sees. Gesher's fcntl implementation translates (ADR 0008).
#define flock gesher_host_flock
#include_next <fcntl.h>
#undef flock

#include <sys/types.h>

#undef O_RDONLY
#undef O_WRONLY
#undef O_RDWR
#undef O_ACCMODE
#undef O_APPEND
#undef O_CREAT
#undef O_TRUNC
#undef O_EXCL
#undef O_TEXT
#undef O_BINARY
#undef O_RAW
#undef O_NOINHERIT
#undef O_TEMPORARY
#undef O_SHORT_LIVED
#undef O_SEQUENTIAL
#undef O_RANDOM
#undef O_NOCTTY
#undef O_NONBLOCK
#undef O_NDELAY
#undef O_DSYNC
#undef O_ASYNC
#undef O_DIRECT
#undef O_LARGEFILE
#undef O_DIRECTORY
#undef O_NOFOLLOW
#undef O_NOATIME
#undef O_CLOEXEC
#undef O_SYNC
#undef O_RSYNC
#undef O_PATH
#undef O_TMPFILE

#define O_ACCMODE   00000003
#define O_RDONLY    00000000
#define O_WRONLY    00000001
#define O_RDWR      00000002
#define O_CREAT     00000100
#define O_EXCL      00000200
#define O_NOCTTY    00000400
#define O_TRUNC     00001000
#define O_APPEND    00002000
#define O_NONBLOCK  00004000
#define O_NDELAY    O_NONBLOCK
#define O_DSYNC     00010000
#define O_ASYNC     00020000
#define O_DIRECT    00040000
#define O_LARGEFILE 00100000
#define O_DIRECTORY 00200000
#define O_NOFOLLOW  00400000
#define O_NOATIME   01000000
#define O_CLOEXEC   02000000
#define O_SYNC      04010000
#define O_RSYNC     O_SYNC
#define O_PATH      010000000
#define __O_TMPFILE 020000000
#define O_TMPFILE   020200000
// Files are always opened in binary mode; Windows code that asks for it
// explicitly still compiles.
#define O_BINARY    0
#define O_NOINHERIT O_CLOEXEC

// Linux values again (ADR 0008); the host's differ (Darwin's AT_FDCWD is
// -2, its F_DUPFD_CLOEXEC is 67, its lock types are 1/2/3), so undef first.
#undef F_DUPFD
#undef F_GETFD
#undef F_SETFD
#undef F_GETFL
#undef F_SETFL
#undef F_GETLK
#undef F_SETLK
#undef F_SETLKW
#undef F_GETLK64
#undef F_SETLK64
#undef F_SETLKW64
#undef F_SETOWN
#undef F_GETOWN
#undef F_OFD_GETLK
#undef F_OFD_SETLK
#undef F_OFD_SETLKW
#undef F_DUPFD_CLOEXEC
#undef F_SETPIPE_SZ
#undef F_GETPIPE_SZ
#undef F_ADD_SEALS
#undef F_GET_SEALS
#undef FD_CLOEXEC
#undef F_RDLCK
#undef F_WRLCK
#undef F_UNLCK
#undef AT_FDCWD
#undef AT_SYMLINK_NOFOLLOW
#undef AT_REMOVEDIR
#undef AT_EACCESS
#undef AT_SYMLINK_FOLLOW
#undef AT_EMPTY_PATH
#undef F_SEAL_SEAL
#undef F_SEAL_SHRINK
#undef F_SEAL_GROW
#undef F_SEAL_WRITE
#undef F_SEAL_FUTURE_WRITE
#undef F_SEAL_EXEC
#undef POSIX_FADV_NORMAL
#undef POSIX_FADV_RANDOM
#undef POSIX_FADV_SEQUENTIAL
#undef POSIX_FADV_WILLNEED
#undef POSIX_FADV_DONTNEED
#undef POSIX_FADV_NOREUSE
#undef SPLICE_F_MOVE
#undef SPLICE_F_NONBLOCK

#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_GETLK64       F_GETLK
#define F_SETLK64       F_SETLK
#define F_SETLKW64      F_SETLKW
#define F_SETOWN        8
#define F_GETOWN        9
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
#define F_DUPFD_CLOEXEC 1030
#define F_SETPIPE_SZ    1031
#define F_GETPIPE_SZ    1032
#define F_ADD_SEALS     1033
#define F_GET_SEALS     1034

#define FD_CLOEXEC 1

#define F_SEAL_SEAL   0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW   0x0004
#define F_SEAL_WRITE  0x0008
#define F_SEAL_FUTURE_WRITE 0x0010
#define F_SEAL_EXEC   0x0020

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_EACCESS          0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_EMPTY_PATH       0x1000

#define POSIX_FADV_NORMAL     0
#define POSIX_FADV_RANDOM     1
#define POSIX_FADV_SEQUENTIAL 2
#define POSIX_FADV_WILLNEED   3
#define POSIX_FADV_DONTNEED   4
#define POSIX_FADV_NOREUSE    5

#ifdef __cplusplus
extern "C" {
#endif

struct flock {
  short l_type;
  short l_whence;
  off_t l_start;
  off_t l_len;
  pid_t l_pid;
};
#define flock64 flock

int fcntl(int fd, int cmd, ...);
int openat(int dirfd, const char* path, int flags, ...);
int posix_fadvise(int fd, off_t offset, off_t len, int advice);
int fallocate(int fd, int mode, off_t offset, off_t len);
int posix_fallocate(int fd, off_t offset, off_t len);
#define posix_fallocate64 posix_fallocate

// Linux moves data between pipes in the kernel; here it fails with EINVAL,
// as Linux does for fds it cannot splice, and callers copy instead.
#define SPLICE_F_MOVE     1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE     4
ssize_t splice(int fd_in, off_t* off_in, int fd_out, off_t* off_out, size_t len,
               unsigned int flags);
#define open64 open
#define openat64 openat
#define fcntl64 fcntl

#ifdef __cplusplus
}
#endif
