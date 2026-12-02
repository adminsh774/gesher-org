// gesher-base: utimes and friends, added to mingw's <sys/time.h>
// (src/path.cc).
#pragma once

#if defined(__APPLE__)
// Keep the host select declaration out: host <sys/time.h> pulls in
// <sys/_select.h>, whose select carries a versioned asm label that
// collides with Gesher's <sys/select.h> declaration. Claiming the
// header's guard makes the pull-in a no-op; Gesher's select.h provides
// fd_set and the declarations.
#ifndef _SYS__SELECT_H_
#define _SYS__SELECT_H_
#endif
#endif

#include_next <sys/time.h>

#ifdef __cplusplus
extern "C" {
#endif

int utimes(const char* path, const struct timeval times[2]);
int lutimes(const char* path, const struct timeval times[2]);
int futimes(int fd, const struct timeval times[2]);

#ifdef __cplusplus
}
#endif
