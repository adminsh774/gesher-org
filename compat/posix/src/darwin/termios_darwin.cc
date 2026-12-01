// gesher-base: termios on Darwin. The guest termios (Linux layout and
// flag values) translates to and from the host's; baud rates map through
// the B* tables (Darwin's B* constants are the rates themselves).
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

struct HostTermios {
  unsigned long c_iflag;
  unsigned long c_oflag;
  unsigned long c_cflag;
  unsigned long c_lflag;
  unsigned char c_cc[20];
  unsigned long c_ispeed;
  unsigned long c_ospeed;
};

// Linux (guest) -> Darwin flag pairs.
struct FlagPair {
  tcflag_t guest;
  unsigned long host;
};

const FlagPair kIflags[] = {
    {IGNBRK, 0x00000001}, {BRKINT, 0x00000002}, {IGNPAR, 0x00000004}, {PARMRK, 0x00000008},
    {INPCK, 0x00000010},  {ISTRIP, 0x00000020}, {INLCR, 0x00000040},  {IGNCR, 0x00000080},
    {ICRNL, 0x00000100},  {IXON, 0x00000200},   {IXOFF, 0x00000400},  {IXANY, 0x00000800},
    {IMAXBEL, 0x00002000}, {IUTF8, 0x00004000},
};
const FlagPair kOflags[] = {
    {OPOST, 0x00000001}, {ONLCR, 0x00000002}, {OCRNL, 0x00000010}, {ONOCR, 0x00000020},
    {ONLRET, 0x00000040},
};
const FlagPair kCflags[] = {
    {CSIZE, 0x00000300}, {PARENB, 0x00001000}, {PARODD, 0x00002000}, {HUPCL, 0x00004000},
    {CREAD, 0x00000800}, {CLOCAL, 0x00008000},
};
const FlagPair kLflags[] = {
    {ISIG, 0x00000080},   {ICANON, 0x00000100}, {ECHO, 0x00000008},  {ECHOE, 0x00000002},
    {ECHOK, 0x00000004},  {ECHONL, 0x00000010}, {NOFLSH, 0x80000000}, {TOSTOP, 0x00400000},
    {IEXTEN, 0x00000400}, {ECHOCTL, 0x00000040}, {ECHOKE, 0x00000001}, {FLUSHO, 0x00800000},
    {PENDIN, 0x20000000},
};

unsigned long ToHost(tcflag_t guest, const FlagPair* pairs, size_t count) {
  unsigned long host = 0;
  for (size_t i = 0; i < count; ++i) {
    if (pairs[i].guest == CSIZE) {
      unsigned long size = 0;
      switch (guest & CSIZE) {
        case CS5:
          size = 0x00000000;
          break;
        case CS6:
          size = 0x00000100;
          break;
        case CS7:
          size = 0x00000200;
          break;
        default:
          size = 0x00000300;
          break;
      }
      host |= size;
      continue;
    }
    if (guest & pairs[i].guest) host |= pairs[i].host;
  }
  return host;
}

tcflag_t ToGuest(unsigned long host, const FlagPair* pairs, size_t count) {
  tcflag_t guest = 0;
  for (size_t i = 0; i < count; ++i) {
    if (pairs[i].guest == CSIZE) {
      switch (host & 0x00000300) {
        case 0x00000000:
          guest |= CS5;
          break;
        case 0x00000100:
          guest |= CS6;
          break;
        case 0x00000200:
          guest |= CS7;
          break;
        default:
          guest |= CS8;
          break;
      }
      continue;
    }
    if (host & pairs[i].host) guest |= pairs[i].guest;
  }
  return guest;
}

unsigned long BaudToRate(speed_t baud) {
  switch (baud) {
    case B0:
      return 0;
    case B50:
      return 50;
    case B75:
      return 75;
    case B110:
      return 110;
    case B134:
      return 134;
    case B150:
      return 150;
    case B200:
      return 200;
    case B300:
      return 300;
    case B600:
      return 600;
    case B1200:
      return 1200;
    case B1800:
      return 1800;
    case B2400:
      return 2400;
    case B4800:
      return 4800;
    case B9600:
      return 9600;
    case B19200:
      return 19200;
    case B38400:
      return 38400;
    case B57600:
      return 57600;
    case B115200:
      return 115200;
    case B230400:
      return 230400;
    case B460800:
      return 460800;
    case B500000:
      return 500000;
    case B576000:
      return 576000;
    case B921600:
      return 921600;
    case B1000000:
      return 1000000;
    case B1152000:
      return 1152000;
    case B1500000:
      return 1500000;
    case B2000000:
      return 2000000;
    case B2500000:
      return 2500000;
    case B3000000:
      return 3000000;
    case B3500000:
      return 3500000;
    case B4000000:
      return 4000000;
    default:
      return baud;  // termios2-style direct rate
  }
}

speed_t RateToBaud(unsigned long rate) {
  switch (rate) {
    case 0:
      return B0;
    case 50:
      return B50;
    case 75:
      return B75;
    case 110:
      return B110;
    case 134:
      return B134;
    case 150:
      return B150;
    case 200:
      return B200;
    case 300:
      return B300;
    case 600:
      return B600;
    case 1200:
      return B1200;
    case 1800:
      return B1800;
    case 2400:
      return B2400;
    case 4800:
      return B4800;
    case 9600:
      return B9600;
    case 19200:
      return B19200;
    case 38400:
      return B38400;
    case 57600:
      return B57600;
    case 115200:
      return B115200;
    case 230400:
      return B230400;
    case 460800:
      return B460800;
    case 500000:
      return B500000;
    case 576000:
      return B576000;
    case 921600:
      return B921600;
    case 1000000:
      return B1000000;
    case 1152000:
      return B1152000;
    case 1500000:
      return B1500000;
    case 2000000:
      return B2000000;
    case 2500000:
      return B2500000;
    case 3000000:
      return B3000000;
    case 3500000:
      return B3500000;
    case 4000000:
      return B4000000;
    default:
      return static_cast<speed_t>(rate);
  }
}

// Guest c_cc indices (Linux) -> host indices (Darwin).
const int kCcMap[] = {
    0,   // VINTR
    1,   // VQUIT
    2,   // VERASE
    3,   // VKILL
    4,   // VEOF
    5,   // VTIME
    6,   // VMIN
    7,   // VSWTC (host VEOL2 slot)
    8,   // VSTART
    9,   // VSTOP
    10,  // VSUSP
    11,  // VEOL
    12,  // VREPRINT
    13,  // VDISCARD
    14,  // VWERASE
    15,  // VLNEXT
    16,  // VEOL2
    17,  // VDSUSP
};

void ToHostTermios(const struct termios* guest, HostTermios* host) {
  memset(host, 0, sizeof(*host));
  host->c_iflag = ToHost(guest->c_iflag, kIflags, sizeof(kIflags) / sizeof(kIflags[0]));
  host->c_oflag = ToHost(guest->c_oflag, kOflags, sizeof(kOflags) / sizeof(kOflags[0]));
  host->c_cflag = ToHost(guest->c_cflag, kCflags, sizeof(kCflags) / sizeof(kCflags[0]));
  host->c_lflag = ToHost(guest->c_lflag, kLflags, sizeof(kLflags) / sizeof(kLflags[0]));
  if (guest->c_cflag & CRTSCTS) host->c_cflag |= 0x00030000;  // CCTS_OFLOW|CRTS_IFLOW
  for (size_t i = 0; i < sizeof(kCcMap) / sizeof(kCcMap[0]); ++i) {
    host->c_cc[kCcMap[i]] = guest->c_cc[i];
  }
  host->c_ispeed = BaudToRate(guest->c_ispeed);
  host->c_ospeed = BaudToRate(guest->c_ospeed);
}

void ToGuestTermios(const HostTermios* host, struct termios* guest) {
  memset(guest, 0, sizeof(*guest));
  guest->c_iflag = ToGuest(host->c_iflag, kIflags, sizeof(kIflags) / sizeof(kIflags[0]));
  guest->c_oflag = ToGuest(host->c_oflag, kOflags, sizeof(kOflags) / sizeof(kOflags[0]));
  guest->c_cflag = ToGuest(host->c_cflag, kCflags, sizeof(kCflags) / sizeof(kCflags[0]));
  guest->c_lflag = ToGuest(host->c_lflag, kLflags, sizeof(kLflags) / sizeof(kLflags[0]));
  if (host->c_cflag & 0x00030000) guest->c_cflag |= CRTSCTS;
  for (size_t i = 0; i < sizeof(kCcMap) / sizeof(kCcMap[0]); ++i) {
    guest->c_cc[i] = host->c_cc[kCcMap[i]];
  }
  guest->c_ispeed = RateToBaud(host->c_ispeed);
  guest->c_ospeed = RateToBaud(host->c_ospeed);
}

int HostAction(int action) {
  switch (action) {
    case TCSANOW:
      return 0;
    case TCSADRAIN:
      return 1;
    case TCSAFLUSH:
      return 2;
    default:
      return -1;
  }
}

}  // namespace
}  // namespace gesher

extern "C" {

int tcgetattr(int fd, struct termios* t) {
  if (t == nullptr) {
    errno = EFAULT;
    return -1;
  }
  using Fn = int (*)(int, gesher::HostTermios*);
  static Fn fn = gesher::host::Resolve<Fn>("tcgetattr");
  gesher::HostTermios host{};
  if (fn(fd, &host) < 0) return gesher::FailWithLastError();
  gesher::ToGuestTermios(&host, t);
  return 0;
}

int tcsetattr(int fd, int action, const struct termios* t) {
  if (t == nullptr) {
    errno = EFAULT;
    return -1;
  }
  int host_action = gesher::HostAction(action);
  if (host_action < 0) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(int, int, const gesher::HostTermios*);
  static Fn fn = gesher::host::Resolve<Fn>("tcsetattr");
  gesher::HostTermios host{};
  gesher::ToHostTermios(t, &host);
  if (fn(fd, host_action, &host) < 0) return gesher::FailWithLastError();
  return 0;
}

int tcdrain(int fd) {
  using Fn = int (*)(int);
  static Fn fn = gesher::host::Resolve<Fn>("tcdrain");
  if (fn(fd) < 0) return gesher::FailWithLastError();
  return 0;
}

int tcflush(int fd, int queue) {
  int host_queue;
  switch (queue) {
    case TCIFLUSH:
      host_queue = 1;
      break;
    case TCOFLUSH:
      host_queue = 2;
      break;
    case TCIOFLUSH:
      host_queue = 3;
      break;
    default:
      errno = EINVAL;
      return -1;
  }
  using Fn = int (*)(int, int);
  static Fn fn = gesher::host::Resolve<Fn>("tcflush");
  if (fn(fd, host_queue) < 0) return gesher::FailWithLastError();
  return 0;
}

int tcsendbreak(int fd, int duration) {
  using Fn = int (*)(int, int);
  static Fn fn = gesher::host::Resolve<Fn>("tcsendbreak");
  if (fn(fd, duration) < 0) return gesher::FailWithLastError();
  return 0;
}

int tcflow(int fd, int action) {
  int host_action;
  switch (action) {
    case TCOOFF:
      host_action = 1;
      break;
    case TCOON:
      host_action = 2;
      break;
    case TCIOFF:
      host_action = 3;
    break;
    case TCION:
      host_action = 4;
      break;
    default:
      errno = EINVAL;
      return -1;
  }
  using Fn = int (*)(int, int);
  static Fn fn = gesher::host::Resolve<Fn>("tcflow");
  if (fn(fd, host_action) < 0) return gesher::FailWithLastError();
  return 0;
}

pid_t tcgetpgrp(int fd) {
  using Fn = pid_t (*)(int);
  static Fn fn = gesher::host::Resolve<Fn>("tcgetpgrp");
  pid_t result = fn(fd);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int tcsetpgrp(int fd, pid_t pgrp) {
  using Fn = int (*)(int, pid_t);
  static Fn fn = gesher::host::Resolve<Fn>("tcsetpgrp");
  if (fn(fd, pgrp) < 0) return gesher::FailWithLastError();
  return 0;
}

speed_t cfgetispeed(const struct termios* t) { return t->c_ispeed; }
speed_t cfgetospeed(const struct termios* t) { return t->c_ospeed; }

int cfsetispeed(struct termios* t, speed_t speed) {
  t->c_ispeed = speed;
  return 0;
}

int cfsetospeed(struct termios* t, speed_t speed) {
  t->c_ospeed = speed;
  return 0;
}

int cfsetspeed(struct termios* t, speed_t speed) {
  t->c_ispeed = speed;
  t->c_ospeed = speed;
  return 0;
}

void cfmakeraw(struct termios* t) {
  t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
  t->c_oflag &= ~OPOST;
  t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  t->c_cflag &= ~(CSIZE | PARENB);
  t->c_cflag |= CS8;
  t->c_cc[VMIN] = 1;
  t->c_cc[VTIME] = 0;
}

int tcgetwinsize(int fd, struct winsize* ws) {
  return ioctl(fd, TIOCGWINSZ, ws);
}

int tcsetwinsize(int fd, const struct winsize* ws) {
  return ioctl(fd, TIOCSWINSZ, const_cast<struct winsize*>(ws));
}

}  // extern "C"
