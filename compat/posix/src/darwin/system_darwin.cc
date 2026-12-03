// gesher-base: uname, statvfs, priorities, resource limits and usage on
// Darwin. Limits map to the host's; the guest-only ones (SIGPENDING,
// MSGQUEUE, NICE, RTPRIO, RTTIME, LOCKS) report Linux-like values.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>

#include "../internal.h"
#include <gesher/resource_limits.h>
#include "../ofd_internal.h"
#include "host_libc.h"

namespace gesher {
namespace {

constexpr int kHostRlimitCpu = 0;
constexpr int kHostRlimitFsize = 1;
constexpr int kHostRlimitData = 2;
constexpr int kHostRlimitStack = 3;
constexpr int kHostRlimitCore = 4;
constexpr int kHostRlimitAs = 5;
constexpr int kHostRlimitMemlock = 6;
constexpr int kHostRlimitNproc = 7;
constexpr int kHostRlimitNofile = 8;
constexpr int kHostRlimitRss = 5;  // Darwin folds RSS into AS
constexpr int kHostRusageSelf = 0;
constexpr int kHostRusageChildren = -1;
constexpr int kHostRusageThread = 1;

int HostResource(int resource) {
  switch (resource) {
    case RLIMIT_CPU:
      return kHostRlimitCpu;
    case RLIMIT_FSIZE:
      return kHostRlimitFsize;
    case RLIMIT_DATA:
      return kHostRlimitData;
    case RLIMIT_STACK:
      return kHostRlimitStack;
    case RLIMIT_CORE:
      return kHostRlimitCore;
    case RLIMIT_RSS:
      return kHostRlimitRss;
    case RLIMIT_NPROC:
      return kHostRlimitNproc;
    case RLIMIT_NOFILE:
      return kHostRlimitNofile;
    case RLIMIT_MEMLOCK:
      return kHostRlimitMemlock;
    case RLIMIT_AS:
      return kHostRlimitAs;
    default:
      return -1;
  }
}

struct HostRlimit {
  uint64_t rlim_cur;
  uint64_t rlim_max;
};

bool GuestOnlyLimit(int resource, struct rlimit* out) {
  switch (resource) {
    case RLIMIT_LOCKS:
      out->rlim_cur = RLIM_INFINITY;
      out->rlim_max = RLIM_INFINITY;
      return true;
    case RLIMIT_SIGPENDING:
      out->rlim_cur = 62704;
      out->rlim_max = 62704;
      return true;
    case RLIMIT_MSGQUEUE:
      out->rlim_cur = 819200;
      out->rlim_max = 819200;
      return true;
    case RLIMIT_NICE:
      out->rlim_cur = 0;
      out->rlim_max = 0;
      return true;
    case RLIMIT_RTPRIO:
      out->rlim_cur = 0;
      out->rlim_max = 0;
      return true;
    case RLIMIT_RTTIME:
      out->rlim_cur = RLIM_INFINITY;
      out->rlim_max = RLIM_INFINITY;
      return true;
    default:
      return false;
  }
}

}  // namespace
}  // namespace gesher

extern "C" {

int uname(struct utsname* buf) {
  if (buf == nullptr) {
    errno = EFAULT;
    return -1;
  }
  memset(buf, 0, sizeof(*buf));
  strncpy(buf->sysname, "Linux", sizeof(buf->sysname) - 1);
  gesher_gethostname(buf->nodename, sizeof(buf->nodename));
  strncpy(buf->release, "6.1.0-gesher", sizeof(buf->release) - 1);
  strncpy(buf->version, "#1 SMP PREEMPT gesher", sizeof(buf->version) - 1);
  strncpy(buf->machine, "aarch64", sizeof(buf->machine) - 1);
  strncpy(buf->domainname, "(none)", sizeof(buf->domainname) - 1);
  return 0;
}

int getrlimit(int resource, struct rlimit* rlim) {
  if (rlim == nullptr) {
    errno = EFAULT;
    return -1;
  }
  if (gesher::GuestOnlyLimit(resource, rlim)) return 0;
  int host_resource = gesher::HostResource(resource);
  if (host_resource < 0) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(int, gesher::HostRlimit*);
  static Fn fn = gesher::host::Resolve<Fn>("getrlimit");
  gesher::HostRlimit host{};
  if (fn(host_resource, &host) < 0) return gesher::FailWithLastError();
  rlim->rlim_cur = host.rlim_cur == UINT64_MAX ? RLIM_INFINITY : host.rlim_cur;
  rlim->rlim_max = host.rlim_max == UINT64_MAX ? RLIM_INFINITY : host.rlim_max;
  return 0;
}

int setrlimit(int resource, const struct rlimit* rlim) {
  if (rlim == nullptr) {
    errno = EFAULT;
    return -1;
  }
  struct rlimit guest_only;
  if (gesher::GuestOnlyLimit(resource, &guest_only)) return 0;
  int host_resource = gesher::HostResource(resource);
  if (host_resource < 0) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(int, const gesher::HostRlimit*);
  static Fn fn = gesher::host::Resolve<Fn>("setrlimit");
  gesher::HostRlimit host{rlim->rlim_cur == RLIM_INFINITY ? UINT64_MAX : rlim->rlim_cur,
                          rlim->rlim_max == RLIM_INFINITY ? UINT64_MAX : rlim->rlim_max};
  if (fn(host_resource, &host) < 0) return gesher::FailWithLastError();
  return 0;
}

int prlimit(pid_t pid, int resource, const struct rlimit* new_limit, struct rlimit* old_limit) {
  if (pid != 0 && pid != getpid()) {
    errno = ESRCH;
    return -1;
  }
  if (old_limit != nullptr && getrlimit(resource, old_limit) < 0) return -1;
  if (new_limit != nullptr) return setrlimit(resource, new_limit);
  return 0;
}

int getrusage(int who, struct rusage* usage) {
  if (usage == nullptr) {
    errno = EFAULT;
    return -1;
  }
  int host_who;
  switch (who) {
    case RUSAGE_SELF:
      host_who = gesher::kHostRusageSelf;
      break;
    case RUSAGE_CHILDREN:
      host_who = gesher::kHostRusageChildren;
      break;
    case RUSAGE_THREAD:
      host_who = gesher::kHostRusageThread;
      break;
    default:
      errno = EINVAL;
      return -1;
  }
  struct HostRusage {
    struct {
      int64_t tv_sec;
      int32_t tv_usec;
    } ru_utime;
    struct {
      int64_t tv_sec;
      int32_t tv_usec;
    } ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
  };
  using Fn = int (*)(int, HostRusage*);
  static Fn fn = gesher::host::Resolve<Fn>("getrusage");
  HostRusage host{};
  if (fn(host_who, &host) < 0) return gesher::FailWithLastError();
  memset(usage, 0, sizeof(*usage));
  usage->ru_utime.tv_sec = host.ru_utime.tv_sec;
  usage->ru_utime.tv_usec = host.ru_utime.tv_usec;
  usage->ru_stime.tv_sec = host.ru_stime.tv_sec;
  usage->ru_stime.tv_usec = host.ru_stime.tv_usec;
  usage->ru_maxrss = host.ru_maxrss / 1024;  // Darwin reports bytes; Linux KiB
  usage->ru_ixrss = host.ru_ixrss;
  usage->ru_idrss = host.ru_idrss;
  usage->ru_isrss = host.ru_isrss;
  usage->ru_minflt = host.ru_minflt;
  usage->ru_majflt = host.ru_majflt;
  usage->ru_nswap = host.ru_nswap;
  usage->ru_inblock = host.ru_inblock;
  usage->ru_oublock = host.ru_oublock;
  usage->ru_msgsnd = host.ru_msgsnd;
  usage->ru_msgrcv = host.ru_msgrcv;
  usage->ru_nsignals = host.ru_nsignals;
  usage->ru_nvcsw = host.ru_nvcsw;
  usage->ru_nivcsw = host.ru_nivcsw;
  return 0;
}

int getpriority(int which, id_t who) {
  using Fn = int (*)(int, unsigned int);
  static Fn fn = gesher::host::Resolve<Fn>("getpriority");
  errno = 0;
  int result = fn(which, static_cast<unsigned int>(who));
  if (result < 0 && errno != 0) return gesher::FailWithLastError();
  return result;
}

int setpriority(int which, id_t who, int prio) {
  using Fn = int (*)(int, unsigned int, int);
  static Fn fn = gesher::host::Resolve<Fn>("setpriority");
  if (fn(which, static_cast<unsigned int>(who), prio) < 0) return gesher::FailWithLastError();
  return 0;
}

int statvfs(const char* path, struct statvfs* buf) {
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  struct HostStatvfs {
    unsigned long f_bsize;
    unsigned long f_frsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_favail;
    unsigned long f_fsid;
    unsigned long f_flag;
    unsigned long f_namemax;
    int f_type;
    unsigned int f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    unsigned int f_flags_ext;
    unsigned int f_reserved[7];
  };
  using Fn = int (*)(const char*, HostStatvfs*);
  static Fn fn = gesher::host::Resolve<Fn>("statvfs");
  HostStatvfs host_stat{};
  if (fn(host.c_str(), &host_stat) < 0) return gesher::FailWithLastError();
  memset(buf, 0, sizeof(*buf));
  buf->f_bsize = host_stat.f_bsize;
  buf->f_frsize = host_stat.f_frsize;
  buf->f_blocks = host_stat.f_blocks;
  buf->f_bfree = host_stat.f_bfree;
  buf->f_bavail = host_stat.f_bavail;
  buf->f_files = host_stat.f_files;
  buf->f_ffree = host_stat.f_ffree;
  buf->f_favail = host_stat.f_favail;
  buf->f_fsid = host_stat.f_fsid;
  buf->f_flag = host_stat.f_flag & 0x3;  // ST_RDONLY|ST_NOSUID coincide
  buf->f_namemax = host_stat.f_namemax;
  return 0;
}

int fstatvfs(int fd, struct statvfs* buf) {
  char path[1024];
  if (gesher::host::fcntl()(fd, 50 /* F_GETPATH */, path) < 0) {
    errno = EBADF;
    return -1;
  }
  struct HostStatvfs {
    unsigned long f_bsize;
    unsigned long f_frsize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    uint64_t f_favail;
    unsigned long f_fsid;
    unsigned long f_flag;
    unsigned long f_namemax;
    int f_type;
    unsigned int f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    unsigned int f_flags_ext;
    unsigned int f_reserved[7];
  };
  using Fn = int (*)(int, HostStatvfs*);
  static Fn fn = gesher::host::Resolve<Fn>("fstatvfs");
  HostStatvfs host_stat{};
  if (fn(fd, &host_stat) < 0) return gesher::FailWithLastError();
  memset(buf, 0, sizeof(*buf));
  buf->f_bsize = host_stat.f_bsize;
  buf->f_frsize = host_stat.f_frsize;
  buf->f_blocks = host_stat.f_blocks;
  buf->f_bfree = host_stat.f_bfree;
  buf->f_bavail = host_stat.f_bavail;
  buf->f_files = host_stat.f_files;
  buf->f_ffree = host_stat.f_ffree;
  buf->f_favail = host_stat.f_favail;
  buf->f_fsid = host_stat.f_fsid;
  buf->f_flag = host_stat.f_flag & 0x3;
  buf->f_namemax = host_stat.f_namemax;
  return 0;
}

namespace {

// Darwin's struct statfs (sys/mount.h).
struct HostStatfs {
  uint32_t f_bsize;
  int32_t f_iosize;
  uint64_t f_blocks;
  uint64_t f_bfree;
  uint64_t f_bavail;
  uint64_t f_files;
  uint64_t f_ffree;
  int32_t f_fsid[2];
  uint32_t f_owner;
  uint32_t f_type;
  uint32_t f_flags;
  uint32_t f_fssubtype;
  char f_fstypename[16];
  char f_mntonname[1024];
  char f_mntfromname[1024];
  uint32_t f_flags_ext;
  uint32_t f_reserved[7];
};

long StatfsType(const char* fstypename) {
  // Linux's f_type magics for the filesystems Darwin mounts.
  if (strcmp(fstypename, "apfs") == 0) return 0x41465300;
  if (strcmp(fstypename, "hfs") == 0) return 0x482b;
  if (strcmp(fstypename, "msdos") == 0) return 0x4d44;
  if (strcmp(fstypename, "exfat") == 0) return 0x2011bab0;
  if (strcmp(fstypename, "ntfs") == 0) return 0x5346544e;
  if (strcmp(fstypename, "nfs") == 0) return 0x6969;
  if (strcmp(fstypename, "smbfs") == 0) return 0x517b;
  if (strcmp(fstypename, "devfs") == 0) return 0x1373;
  return 0;
}

void FillStatfs(struct statfs* buf, const HostStatfs& host_stat) {
  memset(buf, 0, sizeof(*buf));
  buf->f_type = StatfsType(host_stat.f_fstypename);
  buf->f_bsize = host_stat.f_bsize;
  buf->f_blocks = host_stat.f_blocks;
  buf->f_bfree = host_stat.f_bfree;
  buf->f_bavail = host_stat.f_bavail;
  buf->f_files = host_stat.f_files;
  buf->f_ffree = host_stat.f_ffree;
  buf->f_fsid.__val[0] = host_stat.f_fsid[0];
  buf->f_fsid.__val[1] = host_stat.f_fsid[1];
  memcpy(buf->f_fstypename, host_stat.f_fstypename, sizeof(buf->f_fstypename));
  buf->f_namelen = 255;
  buf->f_frsize = host_stat.f_bsize;
  // Darwin MNT_* -> Linux ST_* (MNT_LOCAL coincides).
  uint32_t host_flags = host_stat.f_flags;
  long flags = 0;
  if (host_flags & 0x1) flags |= ST_RDONLY;
  if (host_flags & 0x2) flags |= ST_SYNCHRONOUS;
  if (host_flags & 0x4) flags |= ST_NOEXEC;
  if (host_flags & 0x8) flags |= ST_NOSUID;
  if (host_flags & 0x10) flags |= ST_NODEV;
  if (host_flags & 0x1000) flags |= MNT_LOCAL;
  if (host_flags & 0x10000000) flags |= ST_NOATIME;
  buf->f_flags = flags;
}

}  // namespace

int statfs(const char* path, struct statfs* buf) {
  gesher::HostPath host;
  if (!gesher::DiskPath(path, &host, ENOENT)) return -1;
  using Fn = int (*)(const char*, HostStatfs*);
  static Fn fn = gesher::host::Resolve<Fn>("statfs");
  HostStatfs host_stat{};
  if (fn(host.c_str(), &host_stat) < 0) return gesher::FailWithLastError();
  FillStatfs(buf, host_stat);
  return 0;
}

int fstatfs(int fd, struct statfs* buf) {
  using Fn = int (*)(int, HostStatfs*);
  static Fn fn = gesher::host::Resolve<Fn>("fstatfs");
  HostStatfs host_stat{};
  if (fn(fd, &host_stat) < 0) return gesher::FailWithLastError();
  FillStatfs(buf, host_stat);
  return 0;
}

int getloadavg(double loadavg[], int nelem) {
  using Fn = int (*)(double[], int);
  static Fn fn = gesher::host::Resolve<Fn>("getloadavg");
  int result = fn(loadavg, nelem);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

}  // extern "C"

namespace gesher {

// The usage of the children this process has reaped, from the host's
// RUSAGE_CHILDREN (Darwin keeps it itself; no per-child recording is
// needed). Times in 100 ns units, ru_maxrss converted from the host's
// bytes to KiB.
ChildUsage ReapedChildUsage() {
  struct rusage usage = {};
  if (::getrusage(RUSAGE_CHILDREN, &usage) != 0) return {};
  auto hundred_ns = [](const struct timeval& t) {
    return (static_cast<uint64_t>(t.tv_sec) * 1000000 + static_cast<uint64_t>(t.tv_usec)) * 10;
  };
  ChildUsage out;
  out.user_100ns = hundred_ns(usage.ru_utime);
  out.kernel_100ns = hundred_ns(usage.ru_stime);
  out.maxrss_kib = static_cast<uint64_t>(usage.ru_maxrss);
  out.minflt = static_cast<uint64_t>(usage.ru_minflt);
  return out;
}

// rlim_cur of `resource`, as the host holds it (getrlimit above maps the
// guest's Linux resource numbers); RLIM_INFINITY for an unknown resource or
// one the host cannot report, as process.cc's does. The bionic shim's
// RLIMIT_NOFILE / RLIMIT_FSIZE wrappers (resource_limits_bionic.cc) read it on
// every descriptor-making and growing call.
rlim_t CurrentLimit(int resource) {
  struct rlimit limit = {};
  const int saved = errno;
  const int result = ::getrlimit(resource, &limit);
  errno = saved;
  return result == 0 ? limit.rlim_cur : RLIM_INFINITY;
}

// The lowest descriptor >= `from` and < `limit` that no open file uses, or -1
// when every one of them is in use. Descriptors are the host's here, so an
// open one is a number the host's F_GETFD accepts (EBADF otherwise).
int LowestFreeDescriptor(int from, int limit) {
  limit = std::min(limit, kDescriptorTableSize);
  const int saved = errno;
  int found = -1;
  for (int fd = std::max(from, 0); fd < limit; ++fd) {
    if (host::fcntl()(fd, F_GETFD) < 0 && errno == EBADF) {
      found = fd;
      break;
    }
  }
  errno = saved;
  return found;
}

}  // namespace gesher

