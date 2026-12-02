// gesher-base: <sys/ioctl.h>. Device ioctls do not exist on Windows; ioctl
// answers the requests gesher-base implements (sockets, network interfaces, a
// native fence's SYNC_IOC_FILE_INFO) and fails the rest with ENOTTY.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define SIOCINQ  FIONREAD

// Interface ioctls on a socket (<net/if.h>). SIOCGIFCONF takes an ifconf;
// the other requests take an ifreq naming the interface.
#define SIOCGIFCONF  0x8912
#define SIOCGIFFLAGS 0x8913
#define SIOCGIFADDR  0x8915
#define SIOCGIFMTU   0x8921
#define SIOCGIFINDEX 0x8933
#define SIOCGIFNETMASK 0x891B
#define SIOCGIFBRDADDR 0x8919
#define SIOCGIFDSTADDR 0x8917
#define SIOCGIFHWADDR  0x8927
#define SIOCATMARK     0x8905

// Terminal ioctls (asm-generic values).
#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TCGETA     0x5405
#define TCSETA     0x5406
#define TCSETAW    0x5407
#define TCSETAF    0x5408
#define TCSBRK     0x5409
#define TCXONC     0x540A
#define TCFLSH     0x540B
#define TIOCEXCL   0x540C
#define TIOCNXCL   0x540D
#define TIOCSCTTY  0x540E
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCOUTQ   0x5411
#define TIOCSTI    0x5412
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define TIOCMGET   0x5415
#define TIOCMBIS   0x5416
#define TIOCMBIC   0x5417
#define TIOCMSET   0x5418
#define TIOCGSOFTCAR 0x5419
#define TIOCSSOFTCAR 0x541A
#define FIONREAD   0x541B
#define FIONBIO    0x5421
#define FIOASYNC   0x5452
#define TIOCNOTTY  0x5422
#define TIOCSETD   0x5423
#define TIOCGETD   0x5424
#define TCSBRKP    0x5425
#define TIOCSBRK   0x5427
#define TIOCCBRK   0x5428
#define TIOCGSID   0x5429
#define TIOCGPTN   0x80045430
#define TIOCSPTLCK 0x40045431
#define TIOCGDEV   0x80045432
#define TCGETX     0x5432
#define TCSETX     0x5433
#define TCSETXF    0x5434
#define TCSETXW    0x5435
#define TIOCSIG    0x40045436
#define TIOCVHANGUP 0x5437
#define TIOCGPKT   0x80045438
#define TIOCGPTLCK 0x80045439
#define TIOCGEXCL  0x80045440
#define TIOCGPTPEER 0x5441
#define TIOCGISO7816 0x80245442
#define TIOCSISO7816 0x40245443
#define FIOCLEX    0x5451
#define FIONCLEX   0x5450
#define FICLONE    0x40049409
#define FICLONERANGE 0x4020940d
#define FIDEDUPERANGE 0xc0189436
// Linux ioctl request encoding (asm-generic/ioctl.h), which AOSP headers
// such as linux/android/binder.h build their requests with.
#ifndef _IOC_NRBITS
#include <linux/ioctl.h>
#endif

#define FS_IOC_GETFLAGS 0x80086601
#define FS_IOC_SETFLAGS 0x40086602
#define FS_IOC_GETVERSION 0x80087601
#define FS_IOC_SETVERSION 0x40087602

struct winsize {
  unsigned short ws_row;
  unsigned short ws_col;
  unsigned short ws_xpixel;
  unsigned short ws_ypixel;
};

int ioctl(int fd, unsigned long request, ...);

#ifdef __cplusplus
}
#endif
