// gesher-base: <sys/statvfs.h>.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#ifndef _FSBLKCNT_T
#define _FSBLKCNT_T
typedef unsigned long long fsblkcnt_t;
#endif
#ifndef _FSFILCNT_T
#define _FSFILCNT_T
typedef unsigned long long fsfilcnt_t;
#endif

struct statvfs {
  unsigned long long f_bsize;
  unsigned long long f_frsize;
  fsblkcnt_t f_blocks;
  fsblkcnt_t f_bfree;
  fsblkcnt_t f_bavail;
  fsfilcnt_t f_files;
  fsfilcnt_t f_ffree;
  fsfilcnt_t f_favail;
  unsigned long long f_fsid;
  unsigned long long f_flag;
  unsigned long long f_namemax;
};

#define ST_RDONLY 1
#define ST_NOSUID 2

int statvfs(const char* path, struct statvfs* buf);
int fstatvfs(int fd, struct statvfs* buf);

// The fields are 64-bit already.
#define statvfs64 statvfs
#define fstatvfs64 fstatvfs

#ifdef __cplusplus
}
#endif
