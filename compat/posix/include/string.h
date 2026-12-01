// gesher-base: POSIX additions to <string.h>.
#pragma once

#include_next <string.h>

#ifdef __cplusplus
extern "C" {
#endif

char* strsignal(int sig);

#if defined(_WIN32)
// <strings.h>'s bzero, which glibc's and bionic's <string.h> declare too.
// Darwin declares it natively, so the inline is Windows-only.
static inline void bzero(void* s, size_t n) {
  memset(s, 0, n);
}
#endif

// Messages for Linux errno values (see <errno.h>), in place of the CRT's.
char* gesher_strerror(int errnum);
int gesher_strerror_s(char* buf, size_t buflen, int errnum);
#if defined(_WIN32)
#define strerror gesher_strerror
#define strerror_s gesher_strerror_s

// GNU strerror_r; __xpg_strerror_r is the XSI one. Darwin declares the XSI
// strerror_r natively, so the GNU declaration is Windows-only.
char* strerror_r(int errnum, char* buf, size_t buflen);
int __xpg_strerror_r(int errnum, char* buf, size_t buflen);
#endif

#ifdef __cplusplus
}
#endif
