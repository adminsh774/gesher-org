// gesher-base: <sys/mount.h>. Mount namespaces do not exist on Windows; the
// calls fail with ENOSYS. On Darwin this header also carries Linux's
// struct statfs (Darwin declares its own in <sys/mount.h>, and sqlite
// includes this header for it), implemented in src/darwin/system_darwin.cc.
#pragma once

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MS_RDONLY  1
#define MS_NOSUID  2
#define MS_NODEV   4
#define MS_NOEXEC  8
#define MS_REMOUNT 32
#define MS_BIND    4096
#define MS_REC     16384
#define MS_PRIVATE (1 << 18)
#define MS_SLAVE   (1 << 19)
#define MNT_DETACH 2

int mount(const char* source, const char* target, const char* type, unsigned long flags,
          const void* data);
int umount2(const char* target, int flags);

#ifndef _FSID_T
#define _FSID_T
struct fsid {
  int __val[2];
};
typedef struct fsid fsid_t;
#endif

// Linux's struct statfs (LP64 field order).
struct statfs {
  long f_type;
  long f_bsize;
  fsblkcnt_t f_blocks;
  fsblkcnt_t f_bfree;
  fsblkcnt_t f_bavail;
  fsfilcnt_t f_files;
  fsfilcnt_t f_ffree;
  fsid_t f_fsid;
#if defined(__APPLE__)
  // sqlite's Darwin branch reads the filesystem type name from here.
  char f_fstypename[16];
#endif
  long f_namelen;
  long f_frsize;
  long f_flags;
  long f_spare[4];
};

#define ST_RDONLY      1
#define ST_NOSUID      2
#define ST_NODEV       4
#define ST_NOEXEC      8
#define ST_SYNCHRONOUS 16
#define ST_MANDLOCK    64
#define ST_NOATIME     1024
#define ST_NODIRATIME  2048
#define ST_RELATIME    4096

// The MNT_* spellings sqlite and other BSD-flavoured code test in f_flags;
// the values coincide with ST_* for the shared bits.
#define MNT_RDONLY      ST_RDONLY
#define MNT_NOSUID      ST_NOSUID
#define MNT_NODEV       ST_NODEV
#define MNT_NOEXEC      ST_NOEXEC
#define MNT_SYNCHRONOUS ST_SYNCHRONOUS
#define MNT_LOCAL       0x1000

int statfs(const char* path, struct statfs* buf);
int fstatfs(int fd, struct statfs* buf);

#ifdef __cplusplus
}
#endif
