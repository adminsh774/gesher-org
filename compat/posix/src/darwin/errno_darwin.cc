// gesher-base: errno numbering on Darwin (see <errno.h>). Translates
// Darwin's errno values to Linux's, and formats Linux's. Linux numbering
// stays process-wide (ADR 0008): Android's Java libraries hard-code it.
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../errno_messages.h"
#include "../internal.h"

using gesher::errno_detail::Format;
using gesher::errno_detail::kMessages;

extern "C" int gesher_errno_from_crt(int host_errno) {
  // Values 1-34 match Linux's except EDEADLK (Darwin 11, Linux 35) and
  // EAGAIN (Darwin 35, Linux 11), handled below. The switch keys on
  // Darwin's numbers (sys/errno.h) and returns Linux's (the <errno.h>
  // shadow's values).
  switch (host_errno) {
    case 11: return EDEADLK;
    case 35: return EAGAIN;
    case 36: return EINPROGRESS;
    case 37: return EALREADY;
    case 38: return ENOTSOCK;
    case 39: return EDESTADDRREQ;
    case 40: return EMSGSIZE;
    case 41: return EPROTOTYPE;
    case 42: return ENOPROTOOPT;
    case 43: return EPROTONOSUPPORT;
    case 44: return ESOCKTNOSUPPORT;
    case 45: return EOPNOTSUPP;  // Darwin ENOTSUP
    case 46: return EPFNOSUPPORT;
    case 47: return EAFNOSUPPORT;
    case 48: return EADDRINUSE;
    case 49: return EADDRNOTAVAIL;
    case 50: return ENETDOWN;
    case 51: return ENETUNREACH;
    case 52: return ENETRESET;
    case 53: return ECONNABORTED;
    case 54: return ECONNRESET;
    case 55: return ENOBUFS;
    case 56: return EISCONN;
    case 57: return ENOTCONN;
    case 58: return ESHUTDOWN;
    case 59: return ETOOMANYREFS;
    case 60: return ETIMEDOUT;
    case 61: return ECONNREFUSED;
    case 62: return ELOOP;
    case 63: return ENAMETOOLONG;
    case 64: return EHOSTDOWN;
    case 65: return EHOSTUNREACH;
    case 66: return ENOTEMPTY;
    case 67: return EAGAIN;  // Darwin EPROCLIM: Linux reports EAGAIN
    case 68: return EUSERS;
    case 69: return EDQUOT;
    case 70: return ESTALE;
    case 71: return EREMOTE;
    case 72: return EPROTO;  // Darwin EBADRPC
    case 73: return EPROTO;  // Darwin ERPCMISMATCH
    case 74: return EPROTO;  // Darwin EPROGUNAVAIL
    case 75: return EPROTO;  // Darwin EPROGMISMATCH
    case 76: return EPROTO;  // Darwin EPROCUNAVAIL
    case 77: return ENOLCK;
    case 78: return ENOSYS;
    case 79: return EINVAL;  // Darwin EFTYPE
    case 80: return EACCES;  // Darwin EAUTH
    case 81: return EACCES;  // Darwin ENEEDAUTH
    case 82: return EIO;     // Darwin EPWROFF
    case 83: return EIO;     // Darwin EDEVERR
    case 84: return EOVERFLOW;
    case 85: return ENOEXEC;  // Darwin EBADEXEC
    case 86: return ENOEXEC;  // Darwin EBADARCH
    case 87: return ELIBEXEC;  // Darwin ESHLIBVERS
    case 88: return ENOEXEC;  // Darwin EBADMACHO
    case 89: return ECANCELED;
    case 90: return EIDRM;
    case 91: return ENOMSG;
    case 92: return EILSEQ;
    case 93: return ENODATA;  // Darwin ENOATTR
    case 94: return EBADMSG;
    case 95: return EMULTIHOP;
    case 96: return ENODATA;
    case 97: return ENOLINK;
    case 98: return ENOSR;
    case 99: return ENOSTR;
    case 100: return EPROTO;
    case 101: return ETIME;
    case 102: return EOPNOTSUPP;
    case 103: return EACCES;  // Darwin ENOPOLICY
    case 104: return ENOTRECOVERABLE;
    case 105: return EOWNERDEAD;
    case 106: return EAGAIN;  // Darwin EQFULL
    case 107: return EAGAIN;  // Darwin EBACKGROUND
    default:
      if (host_errno >= 0 && host_errno <= 34) return host_errno;
      return EIO;
  }
}

namespace gesher {

int ErrnoFromHost(unsigned long host_error) {
  return gesher_errno_from_crt(static_cast<int>(host_error));
}

}  // namespace gesher

extern "C" char* gesher_strerror(int errnum) {
  static thread_local char buffer[64];
  if (errnum >= 0 && errnum <= EHWPOISON) return const_cast<char*>(kMessages[errnum]);
  Format(errnum, buffer, sizeof(buffer));
  return buffer;
}

extern "C" int gesher_strerror_s(char* buf, size_t buflen, int errnum) {
  if (buf == nullptr || buflen == 0) return EINVAL;
  Format(errnum, buf, buflen);
  return 0;
}

// The definitions below use the plain names; undo string.h's Apple
// XSI redirect macro if this unit was compiled without _GNU_SOURCE.
#undef strerror_r

// GNU strerror_r, which libcore uses; the CRT has none.
extern "C" char* strerror_r(int errnum, char* buf, size_t buflen) {
  if (errnum >= 0 && errnum <= EHWPOISON) return const_cast<char*>(kMessages[errnum]);
  if (buflen > 0) Format(errnum, buf, buflen);
  return buf;
}

// XSI strerror_r, under the name glibc gives it.
extern "C" int __xpg_strerror_r(int errnum, char* buf, size_t buflen) {
  if (buflen == 0) return ERANGE;
  int result = Format(errnum, buf, buflen);
  if (result == 0 && strlen(kMessages[errnum]) >= buflen) return ERANGE;
  return result;
}
