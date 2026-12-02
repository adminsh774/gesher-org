// gesher-base: POSIX additions to <string.h>.
#pragma once

#if defined(__APPLE__)
// Darwin declares the XSI strerror_r; rename its declaration to the name
// glibc gives it so the GNU form below can take the plain name.
#define strerror_r __xpg_strerror_r
#include_next <string.h>
#undef strerror_r
#else
#include_next <string.h>
#endif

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
#if defined(_WIN32) || defined(__APPLE__)
#define strerror gesher_strerror
#endif
#if defined(_WIN32)
#define strerror_s gesher_strerror_s
#endif
#if defined(_WIN32)
// GNU strerror_r, which libcore uses; __xpg_strerror_r is the XSI one.
char* strerror_r(int errnum, char* buf, size_t buflen);
int __xpg_strerror_r(int errnum, char* buf, size_t buflen);
#elif defined(__APPLE__)
// glibc's contract: _GNU_SOURCE selects the GNU form libcore uses;
// without it the plain name is the XSI form libbase and JNIHelp expect.
// The XSI form is Gesher's __xpg_strerror_r (src/errno.cc); the macro
// routes plain-name calls to it so the GNU implementation behind the
// strerror_r symbol is never called with XSI expectations.
int __xpg_strerror_r(int errnum, char* buf, size_t buflen);
#if defined(_GNU_SOURCE)
char* strerror_r(int errnum, char* buf, size_t buflen);
#else
#define strerror_r __xpg_strerror_r
#endif
#endif

#ifdef __cplusplus
}
#endif
