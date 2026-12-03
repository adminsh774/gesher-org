// gesher-base: ioctl on Darwin. Terminal and file ioctls map to their
// host equivalents; socket ioctls route to the socket layer; anything
// else fails ENOTTY/ENOSYS rather than guessing.
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>

#include <linux/sync_file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>

#include "../internal.h"
#include "../binder_internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

constexpr int kHostFionread = 0x4004667f;
constexpr int kHostFionbio = 0x8004667e;
constexpr int kHostFionclex = 0x20006602;
constexpr int kHostFioclex = 0x20006601;
constexpr int kHostTiocgwinsz = 0x40087468;
constexpr int kHostTiocswinsz = 0x80087467;
constexpr int kHostTiocgpgrp = 0x40047477;
constexpr int kHostTiocspgrp = 0x80047476;
constexpr int kHostTiocsti = 0x80017472;
constexpr int kHostTiocflush = 0x80047410;
// Line discipline is not implemented (TIOCGETD/TIOCSETD fall through to
// ENOTTY); the host numbers stay as the ABI reference.
[[maybe_unused]] constexpr int kHostTiocgetd = 0x4004741a;
[[maybe_unused]] constexpr int kHostTiocsetd = 0x8004741b;
constexpr int kHostTiocsctty = 0x20007461;
constexpr int kHostTiocnotty = 0x20007471;
constexpr int kHostFioasync = 0x8004667d;
// SIOCATMARK and the SIOCGIF* family route to the socket layer
// (socket_darwin.cc), which answers SIOCATMARK with a host ioctl literal
// and SIOCGIF* from getifaddrs; the host numbers stay as the ABI reference.
[[maybe_unused]] constexpr int kHostSiocatmark = 0x40047307;
[[maybe_unused]] constexpr int kHostSiocgifconf = 0xc0086914;
[[maybe_unused]] constexpr int kHostSiocgifaddr = 0xc0206921;
[[maybe_unused]] constexpr int kHostSiocgifnetmask = 0xc0206925;
[[maybe_unused]] constexpr int kHostSiocgifbrdaddr = 0xc0206923;
[[maybe_unused]] constexpr int kHostSiocgifdstaddr = 0xc0206922;
[[maybe_unused]] constexpr int kHostSiocgifflags = 0xc0206911;
[[maybe_unused]] constexpr int kHostSiocgifmtu = 0xc0206933;
[[maybe_unused]] constexpr int kHostSiocgifhwaddr = 0xc0206927;
[[maybe_unused]] constexpr int kHostSiocgifindex = 0xc0206933;

int HostIoctl(int fd, int request, void* arg) {
  using Fn = int (*)(int, unsigned long, ...);
  static Fn fn = host::Resolve<Fn>("ioctl");
  int result = fn(fd, static_cast<unsigned long>(request), arg);
  if (result < 0) return FailWithLastError();
  return result;
}

}  // namespace

int IoctlSocket(int fd, unsigned long request, void* arg);
int IoctlFile(int fd, unsigned long request, void* arg);

}  // namespace gesher

extern "C" {

int ioctl(int fd, unsigned long request, ...) {
  // /dev/binder ioctls go to the broker (binder_internal.h).
  {
    va_list peek;
    va_start(peek, request);
    void* arg = va_arg(peek, void*);
    va_end(peek);
    int result = -1;
    if (gesher::BinderIoctl(fd, request, arg, &result)) return result;
  }
  va_list ap;
  va_start(ap, request);
  void* arg = va_arg(ap, void*);
  va_end(ap);

  // Linux request numbers (asm-generic).
  switch (request) {
    case TCGETS:
    case TCSETS:
    case TCSETSW:
    case TCSETSF: {
      // Termios ioctls: the guest termios struct is Linux's; Darwin's
      // differs in layout. tcgetattr/tcsetattr are the supported route
      // (termios_darwin.cc); raw TCGETS answers ENOTTY.
      errno = ENOTTY;
      return -1;
    }
    case TIOCGWINSZ: {
      struct winsize* ws = static_cast<struct winsize*>(arg);
      struct {
        unsigned short ws_row;
        unsigned short ws_col;
        unsigned short ws_xpixel;
        unsigned short ws_ypixel;
      } host_ws{};
      if (gesher::HostIoctl(fd, gesher::kHostTiocgwinsz, &host_ws) < 0) return -1;
      ws->ws_row = host_ws.ws_row;
      ws->ws_col = host_ws.ws_col;
      ws->ws_xpixel = host_ws.ws_xpixel;
      ws->ws_ypixel = host_ws.ws_ypixel;
      return 0;
    }
    case TIOCSWINSZ: {
      struct winsize* ws = static_cast<struct winsize*>(arg);
      struct {
        unsigned short ws_row;
        unsigned short ws_col;
        unsigned short ws_xpixel;
        unsigned short ws_ypixel;
      } host_ws{ws->ws_row, ws->ws_col, ws->ws_xpixel, ws->ws_ypixel};
      return gesher::HostIoctl(fd, gesher::kHostTiocswinsz, &host_ws);
    }
    case TIOCGPGRP: {
      int pgrp = 0;
      if (gesher::HostIoctl(fd, gesher::kHostTiocgpgrp, &pgrp) < 0) return -1;
      *static_cast<int*>(arg) = pgrp;
      return 0;
    }
    case TIOCSPGRP: {
      int pgrp = *static_cast<int*>(arg);
      return gesher::HostIoctl(fd, gesher::kHostTiocspgrp, &pgrp);
    }
    case TIOCSTI: {
      char c = *static_cast<char*>(arg);
      return gesher::HostIoctl(fd, gesher::kHostTiocsti, &c);
    }
    case TCFLSH:
      return gesher::HostIoctl(fd, gesher::kHostTiocflush, arg);
    case TIOCSCTTY:
      return gesher::HostIoctl(fd, gesher::kHostTiocsctty, arg);
    case TIOCNOTTY:
      return gesher::HostIoctl(fd, gesher::kHostTiocnotty, arg);
    case FIONREAD: {
      if (gesher::IsSocketFd(fd)) return gesher::IoctlSocket(fd, request, arg);
      int available = 0;
      if (gesher::HostIoctl(fd, gesher::kHostFionread, &available) < 0) return -1;
      *static_cast<int*>(arg) = available;
      return 0;
    }
    case FIONBIO: {
      int on = *static_cast<int*>(arg);
      return gesher::HostIoctl(fd, gesher::kHostFionbio, &on);
    }
    case FIOCLEX:
      return gesher::HostIoctl(fd, gesher::kHostFioclex, nullptr);
    case FIONCLEX:
      return gesher::HostIoctl(fd, gesher::kHostFionclex, nullptr);
    case FIOASYNC: {
      int on = *static_cast<int*>(arg);
      return gesher::HostIoctl(fd, gesher::kHostFioasync, &on);
    }
    case SIOCATMARK: {
      if (!gesher::IsSocketFd(fd)) {
        errno = ENOTTY;
        return -1;
      }
      return gesher::IoctlSocket(fd, request, arg);
    }
    case SIOCGIFCONF:
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFFLAGS:
    case SIOCGIFMTU:
    case SIOCGIFHWADDR:
    case SIOCGIFINDEX:
      return gesher::IoctlSocket(fd, request, arg);
    case SYNC_IOC_FILE_INFO:
    case SYNC_IOC_MERGE:
      if (gesher::IsSyncFence(fd)) return gesher::SyncFenceIoctl(fd, request, arg);
      errno = ENOTTY;
      return -1;
    case FICLONE:
    case FICLONERANGE:
    case FIDEDUPERANGE:
      errno = EOPNOTSUPP;
      return -1;
    default:
      break;
  }
  if (gesher::IsSocketFd(fd)) {
    return gesher::IoctlSocket(fd, request, arg);
  }
  errno = ENOTTY;
  return -1;
}

}  // extern "C"
