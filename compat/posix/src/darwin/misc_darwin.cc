// gesher-base: identity, sysconf/pathconf, environment, and smaller
// interfaces on Darwin. The guest identity model matches the Win32
// backend: the app uid (GESHER_UID or 10000), never the host uid.
#include <errno.h>
#include <mntent.h>
#include <stdio.h>
#include <limits.h>
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>

#include "../internal.h"
#include <gesher/environment.h>
#include <gesher/font_environment.h>
#include "../ofd_internal.h"
#include "../system_linker.h"
#include "host_libc.h"

namespace gesher {
namespace {

uid_t AppUid() {
  static const uid_t uid = [] {
    const char* env = getenv("GESHER_UID");
    char* end = nullptr;
    unsigned long value = env != nullptr ? strtoul(env, &end, 10) : 0;
    return env != nullptr && *env != '\0' && *end == '\0' && value < 0x7fffffff
               ? static_cast<uid_t>(value)
               : static_cast<uid_t>(10000);
  }();
  return uid;
}

long HostSysctlLong(const char* name, long fallback) {
  using Fn = int (*)(const char*, void*, size_t*, void*, size_t);
  static Fn fn = host::Resolve<Fn>("sysctlbyname");
  long value = 0;
  size_t size = sizeof(value);
  if (fn(name, &value, &size, nullptr, 0) == 0) return value;
  int32_t value32 = 0;
  size = sizeof(value32);
  if (fn(name, &value32, &size, nullptr, 0) == 0) return value32;
  return fallback;
}

long HostSysconf(int host_name) {
  using Fn = long (*)(int);
  static Fn fn = host::Resolve<Fn>("sysconf");
  return fn(host_name);
}

// Darwin _SC_* values for the names we forward.
constexpr int kHostScPagesize = 29;
constexpr int kHostScNprocessorsConf = 57;
constexpr int kHostScNprocessorsOnln = 58;
constexpr int kHostScPhysPages = 200;
constexpr int kHostScAvphysPages = 201;
[[maybe_unused]] constexpr int kHostScClkTck = 3;    // answered as 100, without host sysconf
[[maybe_unused]] constexpr int kHostScOpenMax = 5;   // answered from getrlimit, without host sysconf
constexpr int kHostScArgMax = 1;
constexpr int kHostScChildMax = 2;
constexpr int kHostScNgroupsMax = 4;
constexpr int kHostScStreamMax = 6;
constexpr int kHostScLineMax = 43;
constexpr int kHostScReDupMax = 44;
constexpr int kHostScIovMax = 56;
constexpr int kHostScHostNameMax = 72;
constexpr int kHostScThreadStackMin = 79;

long PathconfValue(int name) {
  switch (name) {
    case _PC_LINK_MAX:
      return 32767;
    case _PC_MAX_CANON:
      return 255;
    case _PC_MAX_INPUT:
      return 255;
    case _PC_NAME_MAX:
      return 255;
    case _PC_PATH_MAX:
      return 4096;
    case _PC_PIPE_BUF:
      return 512;
    case _PC_CHOWN_RESTRICTED:
      return 1;
    case _PC_NO_TRUNC:
      return 1;
    case _PC_VDISABLE:
      return 0;
    case _PC_SYNC_IO:
      return -1;
    case _PC_ASYNC_IO:
      return -1;
    case _PC_PRIO_IO:
      return -1;
    case _PC_SOCK_MAXBUF:
      return 1048576;
    case _PC_FILESIZEBITS:
      return 64;
    case _PC_REC_INCR_XFER_SIZE:
    case _PC_REC_MAX_XFER_SIZE:
    case _PC_REC_MIN_XFER_SIZE:
    case _PC_REC_XFER_ALIGN:
    case _PC_ALLOC_SIZE_MIN:
    case _PC_SYMLINK_MAX:
      return -1;
    default:
      errno = EINVAL;
      return -1;
  }
}

int CheckOwner(uid_t owner, gid_t group) {
  uid_t app = AppUid();
  if ((owner != static_cast<uid_t>(-1) && owner != app) ||
      (group != static_cast<gid_t>(-1) && group != app)) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

std::atomic<unsigned long long> rand_state{0x853c49e6748fea9bULL};

}  // namespace
}  // namespace gesher

extern "C" {

long sysconf(int name) {
  switch (name) {
    case _SC_PAGESIZE:
      return gesher::HostSysconf(gesher::kHostScPagesize);
    case _SC_NPROCESSORS_CONF:
      return gesher::HostSysconf(gesher::kHostScNprocessorsConf);
    case _SC_NPROCESSORS_ONLN:
      return gesher::HostSysconf(gesher::kHostScNprocessorsOnln);
    case _SC_PHYS_PAGES: {
      long pages = gesher::HostSysconf(gesher::kHostScPhysPages);
      if (pages > 0) return pages;
      long page_size = gesher::HostSysconf(gesher::kHostScPagesize);
      long memsize = gesher::HostSysctlLong("hw.memsize", 0);
      return page_size > 0 ? memsize / page_size : -1;
    }
    case _SC_AVPHYS_PAGES: {
      long pages = gesher::HostSysconf(gesher::kHostScAvphysPages);
      if (pages > 0) return pages;
      return sysconf(_SC_PHYS_PAGES);
    }
    case _SC_CLK_TCK:
      return 100;
    case _SC_OPEN_MAX: {
      struct rlimit limit;
      if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
        return static_cast<long>(limit.rlim_cur);
      }
      return 8192;
    }
    case _SC_ARG_MAX:
      return gesher::HostSysconf(gesher::kHostScArgMax);
    case _SC_CHILD_MAX:
      return gesher::HostSysconf(gesher::kHostScChildMax);
    case _SC_NGROUPS_MAX:
      return gesher::HostSysconf(gesher::kHostScNgroupsMax);
    case _SC_STREAM_MAX:
      return gesher::HostSysconf(gesher::kHostScStreamMax);
    case _SC_TZNAME_MAX:
      return -1;
    case _SC_LINE_MAX:
      return gesher::HostSysconf(gesher::kHostScLineMax);
    case _SC_RE_DUP_MAX:
      return gesher::HostSysconf(gesher::kHostScReDupMax);
    case _SC_IOV_MAX:
      return gesher::HostSysconf(gesher::kHostScIovMax);
    case _SC_GETGR_R_SIZE_MAX:
    case _SC_GETPW_R_SIZE_MAX:
      return 1024;
    case _SC_LOGIN_NAME_MAX:
      return 256;
    case _SC_TTY_NAME_MAX:
      return 32;
    case _SC_HOST_NAME_MAX:
      return gesher::HostSysconf(gesher::kHostScHostNameMax);
    case _SC_THREAD_DESTRUCTOR_ITERATIONS:
      return 4;
    case _SC_THREAD_KEYS_MAX:
      return 1024;
    case _SC_THREAD_STACK_MIN:
      return gesher::HostSysconf(gesher::kHostScThreadStackMin);
    case _SC_THREAD_THREADS_MAX:
      return -1;
    case _SC_SEM_VALUE_MAX:
      return 0x7fffffff;
    case _SC_SIGQUEUE_MAX: {
      struct rlimit limit;
      if (getrlimit(RLIMIT_SIGPENDING, &limit) != 0) return -1;
      return limit.rlim_cur > static_cast<rlim_t>(LONG_MAX) ? LONG_MAX
                                                            : static_cast<long>(limit.rlim_cur);
    }
    case _SC_RTSIG_MAX:
      return 32;
    case _SC_VERSION:
    case _SC_THREADS:
    case _SC_THREAD_SAFE_FUNCTIONS:
    case _SC_THREAD_ATTR_STACKADDR:
    case _SC_THREAD_ATTR_STACKSIZE:
    case _SC_MAPPED_FILES:
    case _SC_MEMORY_PROTECTION:
    case _SC_FSYNC:
    case _SC_MONOTONIC_CLOCK:
    case _SC_TIMERS:
      return 200809L;
    case _SC_XOPEN_VERSION:
      return 700;
    case _SC_2_VERSION:
    case _SC_2_C_BIND:
      return 200809L;
    case _SC_JOB_CONTROL:
    case _SC_SAVED_IDS:
    case _SC_REALTIME_SIGNALS:
    case _SC_PRIORITY_SCHEDULING:
    case _SC_ASYNCHRONOUS_IO:
    case _SC_PRIORITIZED_IO:
    case _SC_SYNCHRONIZED_IO:
    case _SC_MEMLOCK:
    case _SC_MEMLOCK_RANGE:
    case _SC_MESSAGE_PASSING:
    case _SC_SEMAPHORES:
    case _SC_SHARED_MEMORY_OBJECTS:
    case _SC_THREAD_PRIORITY_SCHEDULING:
    case _SC_THREAD_PRIO_INHERIT:
    case _SC_THREAD_PRIO_PROTECT:
    case _SC_THREAD_PROCESS_SHARED:
    case _SC_XOPEN_UNIX:
    case _SC_XOPEN_CRYPT:
    case _SC_XOPEN_ENH_I18N:
    case _SC_XOPEN_SHM:
    case _SC_XOPEN_LEGACY:
    case _SC_XOPEN_REALTIME:
    case _SC_XOPEN_REALTIME_THREADS:
      return -1;
    default:
      errno = EINVAL;
      return -1;
  }
}

long pathconf(const char* path, int name) {
  struct stat st;
  if (stat(path, &st) < 0) return -1;
  return gesher::PathconfValue(name);
}

long fpathconf(int fd, int name) {
  struct stat st;
  if (fstat(fd, &st) < 0) return -1;
  return gesher::PathconfValue(name);
}

int chown(const char* path, uid_t owner, gid_t group) {
  if (gesher::system_linker::RefuseChange(path) != 0) return -1;
  struct stat st;
  if (stat(path, &st) < 0) return -1;
  return gesher::CheckOwner(owner, group);
}

int lchown(const char* path, uid_t owner, gid_t group) {
  struct stat st;
  if (lstat(path, &st) < 0) return -1;
  return gesher::CheckOwner(owner, group);
}

int fchown(int fd, uid_t owner, gid_t group) {
  if (gesher::system_linker::RefuseChangeHandle(fd) != 0) return -1;
  struct stat st;
  if (fstat(fd, &st) < 0) return -1;
  return gesher::CheckOwner(owner, group);
}

int fchownat(int dirfd, const char* path, uid_t owner, gid_t group, int flags) {
  if (path != nullptr && gesher::system_linker::RefuseChange(path) != 0) return -1;
  struct stat st;
  if (fstatat(dirfd, path, &st, flags) < 0) return -1;
  return gesher::CheckOwner(owner, group);
}

uid_t getuid(void) { return gesher::AppUid(); }
uid_t geteuid(void) { return gesher::AppUid(); }
gid_t getgid(void) { return gesher::AppUid(); }
gid_t getegid(void) { return gesher::AppUid(); }

int setuid(uid_t uid) { return uid == gesher::AppUid() ? 0 : (errno = EPERM, -1); }
int seteuid(uid_t uid) { return setuid(uid); }
int setgid(gid_t gid) { return gid == gesher::AppUid() ? 0 : (errno = EPERM, -1); }
int setegid(gid_t gid) { return setgid(gid); }

int setreuid(uid_t ruid, uid_t euid) {
  uid_t app = gesher::AppUid();
  if ((ruid != static_cast<uid_t>(-1) && ruid != app) ||
      (euid != static_cast<uid_t>(-1) && euid != app)) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int setregid(gid_t rgid, gid_t egid) {
  gid_t app = gesher::AppUid();
  if ((rgid != static_cast<gid_t>(-1) && rgid != app) ||
      (egid != static_cast<gid_t>(-1) && egid != app)) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int setresuid(uid_t ruid, uid_t euid, uid_t suid) {
  uid_t app = gesher::AppUid();
  if ((ruid != static_cast<uid_t>(-1) && ruid != app) ||
      (euid != static_cast<uid_t>(-1) && euid != app) ||
      (suid != static_cast<uid_t>(-1) && suid != app)) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int setresgid(gid_t rgid, gid_t egid, gid_t sgid) {
  gid_t app = gesher::AppUid();
  if ((rgid != static_cast<gid_t>(-1) && rgid != app) ||
      (egid != static_cast<gid_t>(-1) && egid != app) ||
      (sgid != static_cast<gid_t>(-1) && sgid != app)) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int getgroups(int size, gid_t list[]) {
  if (size < 0) {
    errno = EINVAL;
    return -1;
  }
  if (size == 0) return 1;
  list[0] = gesher::AppUid();
  return 1;
}

int setgroups(size_t size, const gid_t* list) {
  (void)list;
  if (size > 1) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int gesher_gethostname(char* name, size_t len) {
  using Fn = int (*)(char*, size_t);
  static Fn fn = gesher::host::Resolve<Fn>("gethostname");
  if (fn(name, len) < 0) return gesher::FailWithLastError();
  return 0;
}

int getpagesize(void) { return static_cast<int>(sysconf(_SC_PAGESIZE)); }

pid_t setsid(void) {
  using Fn = pid_t (*)();
  static Fn fn = gesher::host::Resolve<Fn>("setsid");
  pid_t result = fn();
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int setpgid(pid_t pid, pid_t pgid) {
  using Fn = int (*)(pid_t, pid_t);
  static Fn fn = gesher::host::Resolve<Fn>("setpgid");
  if (fn(pid, pgid) < 0) return gesher::FailWithLastError();
  return 0;
}

pid_t getpgid(pid_t pid) {
  using Fn = pid_t (*)(pid_t);
  static Fn fn = gesher::host::Resolve<Fn>("getpgid");
  pid_t result = fn(pid);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

pid_t getpgrp(void) { return getpgid(0); }

pid_t getsid(pid_t pid) {
  using Fn = pid_t (*)(pid_t);
  static Fn fn = gesher::host::Resolve<Fn>("getsid");
  pid_t result = fn(pid);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int nice(int inc) {
  using Fn = int (*)(int);
  static Fn fn = gesher::host::Resolve<Fn>("nice");
  int result = fn(inc);
  if (result < 0) return gesher::FailWithLastError();
  return result;
}

int gesher_rand(void) {
  unsigned long long state = gesher::rand_state.load();
  while (true) {
    unsigned long long next = state * 6364136223846793005ULL + 1442695040888963407ULL;
    if (gesher::rand_state.compare_exchange_weak(state, next)) {
      return static_cast<int>((next >> 33) & 0x7fffffff);
    }
  }
}

void gesher_srand(unsigned int seed) {
  gesher::rand_state.store(seed == 0 ? 0x853c49e6748fea9bULL : seed);
}

long random(void) { return gesher_rand(); }
void srandom(unsigned int seed) { gesher_srand(seed); }

int setenv(const char* name, const char* value, int overwrite) {
  // Font keys keep their tracked ownership (font_environment.h).
  if (auto written = gesher::WriteFontEnvironment(name, value, overwrite)) {
    return *written == 0 ? 0 : -1;
  }
  using Fn = int (*)(const char*, const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("setenv");
  if (fn(name, value, overwrite) < 0) return gesher::FailWithLastError();
  return 0;
}

int putenv(char* assignment) {
  using Fn = int (*)(char*);
  static Fn fn = gesher::host::Resolve<Fn>("putenv");
  if (fn(assignment) < 0) return gesher::FailWithLastError();
  return 0;
}

int unsetenv(const char* name) {
  using Fn = int (*)(const char*);
  static Fn fn = gesher::host::Resolve<Fn>("unsetenv");
  if (fn(name) < 0) return gesher::FailWithLastError();
  return 0;
}

int clearenv(void) {
  using Fn = int (*)();
  static Fn fn = gesher::host::Resolve<Fn>("clearenv");
  if (fn() < 0) return gesher::FailWithLastError();
  return 0;
}

int prctl(int option, ...) {
  va_list ap;
  va_start(ap, option);
  long result = gesher::Prctl(option, ap);
  va_end(ap);
  return static_cast<int>(result);
}

int personality(unsigned long persona) {
  if (persona == 0xffffffffUL) return 0;  // PER_LINUX
  if (persona == 0) return 0;
  errno = EINVAL;
  return -1;
}

int sched_getcpu(void) { return 0; }

int gesher_cpu_count(const cpu_set_t* set) {
  int count = 0;
  for (size_t i = 0; i < sizeof(set->__bits) / sizeof(set->__bits[0]); ++i) {
    count += __builtin_popcountll(set->__bits[i]);
  }
  return count;
}

int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t* mask) {
  (void)pid;
  (void)cpusetsize;
  // Darwin has no per-CPU affinity mask; thread affinity tags are a
  // different mechanism. Accept any mask naming at least one CPU (the
  // scheduler still places threads), reject an empty mask like Linux.
  if (mask == nullptr || gesher_cpu_count(mask) == 0) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t* mask) {
  (void)pid;
  if (mask == nullptr || cpusetsize == 0) {
    errno = EINVAL;
    return -1;
  }
  long cpus = sysconf(_SC_NPROCESSORS_ONLN);
  if (cpus <= 0) cpus = 1;
  memset(mask, 0, cpusetsize);
  size_t words = cpusetsize / sizeof(unsigned long);
  for (long cpu = 0; cpu < cpus; ++cpu) {
    size_t word = static_cast<size_t>(cpu) / (sizeof(unsigned long) * 8);
    if (word >= words) break;
    mask->__bits[word] |= 1UL << (cpu % (sizeof(unsigned long) * 8));
  }
  return 0;
}

int sched_getparam(pid_t pid, struct sched_param* param) {
  (void)pid;
  if (param == nullptr) {
    errno = EINVAL;
    return -1;
  }
  param->sched_priority = 0;
  return 0;
}

int sched_setparam(pid_t pid, const struct sched_param* param) {
  (void)pid;
  if (param == nullptr) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

int sched_getscheduler(pid_t pid) {
  (void)pid;
  return SCHED_OTHER;
}

int sched_setscheduler(pid_t pid, int policy, const struct sched_param* param) {
  (void)pid;
  if (param == nullptr) {
    errno = EINVAL;
    return -1;
  }
  if (policy != SCHED_OTHER && policy != SCHED_BATCH && policy != SCHED_IDLE) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}

int sched_get_priority_max(int policy) {
  return policy == SCHED_OTHER || policy == SCHED_BATCH || policy == SCHED_IDLE ? 0 : -1;
}

int sched_get_priority_min(int policy) {
  return policy == SCHED_OTHER || policy == SCHED_BATCH || policy == SCHED_IDLE ? 0 : -1;
}

int sched_rr_get_interval(pid_t pid, struct timespec* tp) {
  (void)pid;
  if (tp == nullptr) {
    errno = EINVAL;
    return -1;
  }
  tp->tv_sec = 0;
  tp->tv_nsec = 10000000;
  return 0;
}

int unshare(int flags) {
  (void)flags;
  errno = ENOSYS;
  return -1;
}

int setns(int fd, int nstype) {
  (void)fd;
  (void)nstype;
  errno = ENOSYS;
  return -1;
}

void openlog(const char* ident, int option, int facility) {
  using Fn = void (*)(const char*, int, int);
  static Fn fn = gesher::host::Resolve<Fn>("openlog");
  fn(ident, option, facility);
}

void syslog(int priority, const char* format, ...) {
  using Fn = void (*)(int, const char*, ...);
  static Fn fn = gesher::host::Resolve<Fn>("syslog");
  char buffer[2048];
  va_list ap;
  va_start(ap, format);
  vsnprintf(buffer, sizeof(buffer), format, ap);
  va_end(ap);
  fn(priority, "%s", buffer);
}

void closelog(void) {
  using Fn = void (*)();
  static Fn fn = gesher::host::Resolve<Fn>("closelog");
  fn();
}

}  // extern "C"

namespace gesher {
// The POSIX environment table (stdlib.h's environ macro): Darwin's own,
// reached through _NSGetEnviron so no shadow table is needed.
char*** EnvironmentSlot() {
  using Fn = char*** (*)();
  static Fn fn = host::Resolve<Fn>("_NSGetEnviron");
  return fn();
}
}  // namespace gesher

extern "C" char*** gesher_environment_slot() { return gesher::EnvironmentSlot(); }

// --- mntent ------------------------------------------------------------------
// The mount table is the guest's own (/proc/mounts, served by procfs):
// setmntent opens it and getmntent parses its lines, unescaping the
// \040-style octal escapes procfs writes for spaces and friends.

namespace {

struct MntentState {
  struct mntent entry = {};
  char fsname[1024] = {};
  char dir[1024] = {};
  char type[128] = {};
  char opts[1024] = {};
  char line[4096] = {};
};

void UnescapeMountField(char* field) {
  char* read = field;
  char* write = field;
  while (*read != '\0') {
    if (read[0] == '\\' && read[1] >= '0' && read[1] <= '7' && read[2] >= '0' &&
        read[2] <= '7' && read[3] >= '0' && read[3] <= '7') {
      *write++ = static_cast<char>(((read[1] - '0') << 6) | ((read[2] - '0') << 3) |
                                   (read[3] - '0'));
      read += 4;
    } else {
      *write++ = *read++;
    }
  }
  *write = '\0';
}

struct mntent* ParseMountLine(char* line, MntentState* state) {
  char* fields[6];
  int count = 0;
  char* p = line;
  while (count < 6) {
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0' || *p == '\n') break;
    fields[count++] = p;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n') ++p;
    if (*p != '\0') *p++ = '\0';
  }
  if (count < 4) return nullptr;
  auto copy = [](char* dst, size_t size, const char* src) {
    ::strncpy(dst, src, size - 1);
    dst[size - 1] = '\0';
    UnescapeMountField(dst);
  };
  copy(state->fsname, sizeof(state->fsname), fields[0]);
  copy(state->dir, sizeof(state->dir), fields[1]);
  copy(state->type, sizeof(state->type), fields[2]);
  copy(state->opts, sizeof(state->opts), fields[3]);
  state->entry.mnt_fsname = state->fsname;
  state->entry.mnt_dir = state->dir;
  state->entry.mnt_type = state->type;
  state->entry.mnt_opts = state->opts;
  state->entry.mnt_freq = count > 4 ? ::atoi(fields[4]) : 0;
  state->entry.mnt_passno = count > 5 ? ::atoi(fields[5]) : 0;
  return &state->entry;
}

}  // namespace

extern "C" FILE* setmntent(const char* filename, const char* /*type*/) {
  if (filename == nullptr) {
    errno = EINVAL;
    return nullptr;
  }
  return fopen(filename, "r");
}

extern "C" struct mntent* getmntent(FILE* stream) {
  static thread_local MntentState state;
  if (stream == nullptr) return nullptr;
  while (fgets(state.line, sizeof(state.line), stream) != nullptr) {
    if (struct mntent* entry = ParseMountLine(state.line, &state)) return entry;
  }
  return nullptr;
}

extern "C" struct mntent* getmntent_r(FILE* stream, struct mntent* entry, char* buffer,
                                       int buffer_size) {
  if (stream == nullptr || entry == nullptr || buffer == nullptr || buffer_size < 256) {
    errno = EINVAL;
    return nullptr;
  }
  // The caller's buffer holds the four strings back to back.
  MntentState state;
  while (fgets(state.line, sizeof(state.line), stream) != nullptr) {
    struct mntent* parsed = ParseMountLine(state.line, &state);
    if (parsed == nullptr) continue;
    const size_t need = ::strlen(state.fsname) + ::strlen(state.dir) +
                        ::strlen(state.type) + ::strlen(state.opts) + 4;
    if (need > static_cast<size_t>(buffer_size)) {
      errno = ERANGE;
      return nullptr;
    }
    char* at = buffer;
    auto place = [&at](const char* src) {
      char* dst = at;
      ::strcpy(dst, src);
      at += ::strlen(src) + 1;
      return dst;
    };
    entry->mnt_fsname = place(state.fsname);
    entry->mnt_dir = place(state.dir);
    entry->mnt_type = place(state.type);
    entry->mnt_opts = place(state.opts);
    entry->mnt_freq = state.entry.mnt_freq;
    entry->mnt_passno = state.entry.mnt_passno;
    return entry;
  }
  return nullptr;
}

extern "C" int endmntent(FILE* stream) {
  if (stream != nullptr) fclose(stream);
  return 1;
}

// The option `opt` in the comma-separated mnt_opts, alone or as opt=value.
extern "C" char* hasmntopt(const struct mntent* mnt, const char* opt) {
  size_t len = ::strlen(opt);
  char* p = mnt->mnt_opts;
  while (p != nullptr && *p != '\0') {
    if (::strncmp(p, opt, len) == 0 && (p[len] == '\0' || p[len] == ',' || p[len] == '=')) {
      return p;
    }
    p = ::strchr(p, ',');
    if (p != nullptr) ++p;
  }
  return nullptr;
}

// The POSIX environment of host code and loaded Android libraries (the bionic
// shim's getenv/putenv, gesher/environment.h). On Darwin the host's environ
// is already POSIX and one table serves both, so these are the host calls:
// putenv keeps the caller's storage, as on Linux (the Windows backend needs
// its own table because UCRT copies and frees).
namespace gesher {

char* GetEnvironment(const char* name) { return ::getenv(name); }

int PutEnvironment(char* assignment) { return ::putenv(assignment); }

}  // namespace gesher
