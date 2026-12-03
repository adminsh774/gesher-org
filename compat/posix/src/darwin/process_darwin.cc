// gesher-base: process creation and control on Darwin. fork is the host
// fork, taken with the fork set held (every subsystem registry locked,
// in a fixed order) so the child's copies are consistent; subsystem
// AfterFork resets then make the child's state Linux-shaped (no POSIX
// locks, no pending signals, rebuilt kqueues, restarted threads).
// execve is the host execve with path translation; wait* translate the
// status word's signal numbers back to Linux's.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "../internal.h"
#include <gesher/fork.h>
#include <gesher/ptrace_state.h>
#include <gesher/storage_policy.h>
#include "../ofd_internal.h"
#include "host_libc.h"

#include <linux/sched.h>
#include <sys/prctl.h>

namespace gesher {
namespace {

// The fork set, in lock order. Unlock runs in reverse.
void LockForkSet() {
  // The fork.h registry (bionic/elf locks) first: its orders (Loader 100,
  // Descriptors 200, Process 300) sit outside the posix subsystem band.
  AcquireForkLocks(nullptr, nullptr, 5000);
  SignalForkLock();
  OfdForkLock();
  RecordLockForkLock();
  FutexForkLock();
  TimerForkLock();
  EventForkLock();
  InotifyForkLock();
  SocketForkLock();
  NetlinkForkLock();
  MemfdForkLock();
  MmanForkLock();
  ProcfsForkLock();
  PthreadForkLock();
  logging::LoggingForkLock();
  properties::PropertiesForkLock();
  StoragePolicyForkLock();
  stdio::StdioForkLock();
  RevocableForkLock();
  system_linker::LinkerForkLock();
  FontEnvironmentForkLock();
  ptrace::PtraceForkLock();
  BinderForkLock();
}

void UnlockForkSet(bool child = false) {
  BinderForkUnlock();
  ptrace::PtraceForkUnlock();
  FontEnvironmentForkUnlock();
  system_linker::LinkerForkUnlock();
  RevocableForkUnlock();
  stdio::StdioForkUnlock();
  StoragePolicyForkUnlock();
  properties::PropertiesForkUnlock();
  logging::LoggingForkUnlock();
  PthreadForkUnlock();
  ProcfsForkUnlock();
  MmanForkUnlock();
  MemfdForkUnlock();
  NetlinkForkUnlock();
  SocketForkUnlock();
  InotifyForkUnlock();
  EventForkUnlock();
  TimerForkUnlock();
  FutexForkUnlock();
  RecordLockForkUnlock();
  OfdForkUnlock();
  SignalForkUnlock();
  ReleaseForkLocks(child);
}

std::atomic<bool> g_job_watch_started{false};
void StartJobDeathWatch();

void RunAfterForkChild() {
  SignalAfterFork();
  RecordLockAfterFork();
  FutexAfterFork();
  TimerAfterFork();
  EventAfterFork();
  InotifyAfterFork();
  SocketAfterFork();
  NetlinkAfterFork();
  PthreadAfterFork();
  // Threads do not survive the fork: the watcher starts again in the child.
  g_job_watch_started.store(false);
  StartJobDeathWatch();
}

// The job-death watcher (services track, services_zygote_darwin.cc): a
// process in a kill-on-close job watches the job FIFO. The owner writes one
// byte and holds the FIFO open; EOF after the byte means the owner ended,
// and this process ends with it (137, as a job kill reads). GESHER_JOB_FIFO
// names the FIFO when set (empty disables the watch, for breakaway spawns);
// when it is unset the process is adoptable and derives the device FIFO
// from GESHER_BINDER, waiting for the owner to create it.
void StartJobDeathWatch() {
  if (g_job_watch_started.exchange(true)) return;
  using GetenvFn = char* (*)(const char*);
  static GetenvFn getenv_fn = host::Resolve<GetenvFn>("getenv");
  if (getenv_fn == nullptr) return;
  std::string path;
  if (const char* job_fifo = getenv_fn("GESHER_JOB_FIFO")) {
    if (job_fifo[0] == '\0') return;
    path = job_fifo;
  } else {
    const char* device = getenv_fn("GESHER_BINDER");
    if (device == nullptr || device[0] == '\0') return;
    const char* tmp = getenv_fn("TMPDIR");
    path = std::string(tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/gesher-job-" +
           device + ".fifo";
  }
  struct Watch {
    std::string path;
  };
  auto* watch = new Watch{path};
  using ThreadFn = void* (*)(void*);
  using CreateFn = int (*)(void*, const void*, ThreadFn, void*);
  using DetachFn = int (*)(void*);
  static CreateFn create_fn = host::Resolve<CreateFn>("pthread_create");
  static DetachFn detach_fn = host::Resolve<DetachFn>("pthread_detach");
  if (create_fn == nullptr) return;
  ThreadFn run = [](void* arg) -> void* {
    const std::string& fifo = static_cast<Watch*>(arg)->path;
    using OpenFn = int (*)(const char*, int, ...);
    using ReadFn = long (*)(int, void*, size_t);
    using CloseFn = int (*)(int);
    using PollFn = int (*)(void*, unsigned long, int);
    using UsleepFn = int (*)(unsigned int);
    using ExitFn = void (*)(int);
    using ErrorFn = int* (*)();
    static OpenFn open_fn = host::Resolve<OpenFn>("open");
    static ReadFn read_fn = host::Resolve<ReadFn>("read");
    static CloseFn close_fn = host::Resolve<CloseFn>("close");
    static PollFn poll_fn = host::Resolve<PollFn>("poll");
    static UsleepFn usleep_fn = host::Resolve<UsleepFn>("usleep");
    static ExitFn exit_fn = host::Resolve<ExitFn>("_exit");
    static ErrorFn error_fn = host::Resolve<ErrorFn>("__error");
    if (open_fn == nullptr || read_fn == nullptr || exit_fn == nullptr) return nullptr;
    constexpr int kNonblock = 0x0004;
    constexpr int kPollIn = 0x0001;
    constexpr int kEagain = 35;
    struct PollFd {
      int fd;
      short events;
      short revents;
    };
    for (;;) {
      int fd = open_fn(fifo.c_str(), kNonblock);
      if (fd < 0) {
        if (usleep_fn != nullptr) usleep_fn(250 * 1000);
        continue;
      }
      bool saw_byte = false;
      for (;;) {
        PollFd poll_fd{fd, static_cast<short>(kPollIn), 0};
        if (poll_fn != nullptr) poll_fn(&poll_fd, 1, 250);
        char byte = 0;
        long n = read_fn(fd, &byte, 1);
        if (n == 1) {
          saw_byte = true;
        } else if (n == 0) {
          if (saw_byte) exit_fn(137);
          // No writer yet (adoption): poll reports POLLHUP at once and read
          // returns 0, so without a sleep this loop spins on a core until
          // the owner opens the FIFO and writes the byte.
          if (usleep_fn != nullptr) usleep_fn(250 * 1000);
        } else if (error_fn == nullptr || *error_fn() != kEagain) {
          break;  // reopen
        } else if (usleep_fn != nullptr) {
          usleep_fn(50 * 1000);  // EAGAIN despite poll: do not spin
        }
      }
      if (close_fn != nullptr) close_fn(fd);
      // A reopen that keeps failing on read must not spin either.
      if (usleep_fn != nullptr) usleep_fn(250 * 1000);
    }
  };
  void* thread = nullptr;
  if (create_fn(&thread, nullptr, run, watch) == 0 && detach_fn != nullptr) detach_fn(thread);
}

pid_t HostFork() {
  using Fn = pid_t (*)();
  static Fn fn = host::Resolve<Fn>("fork");
  return fn();
}

int HostSignalToGuest(int host_sig) {
  // Inverse of signal_darwin's table.
  static const int kHostToGuest[32] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  7,  11, 31,
                                       13, 14, 15, 23, 19, 20, 18, 17, 21, 22, 29, 24, 25,
                                       26, 27, 28, 0,  10, 12};
  if (host_sig < 0 || host_sig >= 32) return host_sig;
  return kHostToGuest[host_sig];
}

int TranslateWaitStatus(int host_status) {
  int low = host_status & 0x7f;
  if (low == 0) return host_status;  // exited: code already in bits 8-15
  if (low == 0x7f) {
    // Stopped: stopsig in bits 8-15.
    int stop_sig = HostSignalToGuest((host_status >> 8) & 0xff);
    return 0x7f | (stop_sig << 8);
  }
  if (host_status == 0xffff) return host_status;  // continued
  int guest_sig = HostSignalToGuest(low);
  int core = host_status & 0x80;
  return guest_sig | core;
}

int TranslateWaitOptions(int options) {
  int host_options = 0;
  if (options & WNOHANG) host_options |= 1;
  if (options & WUNTRACED) host_options |= 2;
  if (options & WEXITED) host_options |= 4;
  if (options & WCONTINUED) host_options |= 0x10;
  if (options & WNOWAIT) host_options |= 0x20;
  return host_options;
}

void TranslateRusage(const void* host_raw, struct rusage* usage) {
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
  const auto* host = static_cast<const HostRusage*>(host_raw);
  memset(usage, 0, sizeof(*usage));
  usage->ru_utime.tv_sec = host->ru_utime.tv_sec;
  usage->ru_utime.tv_usec = host->ru_utime.tv_usec;
  usage->ru_stime.tv_sec = host->ru_stime.tv_sec;
  usage->ru_stime.tv_usec = host->ru_stime.tv_usec;
  usage->ru_maxrss = host->ru_maxrss / 1024;
  usage->ru_ixrss = host->ru_ixrss;
  usage->ru_idrss = host->ru_idrss;
  usage->ru_isrss = host->ru_isrss;
  usage->ru_minflt = host->ru_minflt;
  usage->ru_majflt = host->ru_majflt;
  usage->ru_nswap = host->ru_nswap;
  usage->ru_inblock = host->ru_inblock;
  usage->ru_oublock = host->ru_oublock;
  usage->ru_msgsnd = host->ru_msgsnd;
  usage->ru_msgrcv = host->ru_msgrcv;
  usage->ru_nsignals = host->ru_nsignals;
  usage->ru_nvcsw = host->ru_nvcsw;
  usage->ru_nivcsw = host->ru_nivcsw;
}

// Prctl state. (Dumpable lives in the ptrace state: ptrace_state_darwin.cc.)
std::atomic<unsigned long> g_timerslack{50000};
std::atomic<int> g_child_subreaper{0};
std::atomic<int> g_pdeathsig{0};
std::atomic<int> g_tsc{1};
thread_local int g_clear_tid = 0;

}  // namespace

long Prctl(int option, va_list args) {
  switch (option) {
    case PR_SET_NAME: {
      const char* input = va_arg(args, const char*);
      if (input == nullptr) {
        errno = EFAULT;
        return -1;
      }
      size_t length = strnlen(input, 15);
      while (length && (static_cast<unsigned char>(input[length]) & 0xc0) == 0x80) --length;
      char name[16];
      memcpy(name, input, length);
      name[length] = 0;
      int error = pthread_setname_np(pthread_self(), name);
      if (error != 0) {
        errno = error;
        return -1;
      }
      return 0;
    }
    case PR_GET_NAME: {
      char* out = va_arg(args, char*);
      if (out == nullptr) {
        errno = EFAULT;
        return -1;
      }
      int error = pthread_getname_np(pthread_self(), out, 16);
      if (error != 0) {
        errno = error;
        return -1;
      }
      return 0;
    }
    case PR_GET_DUMPABLE: {
      int dumpable = ptrace::GetDumpable();
      if (dumpable < 0) {
        errno = -dumpable;
        return -1;
      }
      return dumpable;
    }
    case PR_SET_DUMPABLE: {
      int value = va_arg(args, int);
      if (value != 0 && value != 1 && value != 2) {
        errno = EINVAL;
        return -1;
      }
      int result = ptrace::SetDumpable(value == 2 ? 1 : static_cast<uint64_t>(value));
      if (result < 0) {
        errno = -result;
        return -1;
      }
      return 0;
    }
    case PR_SET_NO_NEW_PRIVS: {
      unsigned long value = va_arg(args, unsigned long);
      if (value != 1) {
        errno = EINVAL;
        return -1;
      }
      return 0;
    }
    case PR_CAPBSET_READ: {
      unsigned cap = static_cast<unsigned>(va_arg(args, int));
      if (cap > 40) {
        errno = EINVAL;
        return -1;
      }
      return 0;  // no capability is in the bounding set
    }
    case PR_CAPBSET_DROP: {
      unsigned cap = static_cast<unsigned>(va_arg(args, int));
      if (cap > 40) {
        errno = EINVAL;
        return -1;
      }
      return 0;
    }
    case PR_SET_PDEATHSIG: {
      int sig = va_arg(args, int);
      if (sig < 0 || sig >= 65) {
        errno = EINVAL;
        return -1;
      }
      g_pdeathsig.store(sig);
      return 0;
    }
    case PR_GET_PDEATHSIG: {
      int* out = va_arg(args, int*);
      if (out == nullptr) {
        errno = EFAULT;
        return -1;
      }
      *out = g_pdeathsig.load();
      return 0;
    }
    case PR_SET_CHILD_SUBREAPER: {
      int value = va_arg(args, int);
      g_child_subreaper.store(value != 0 ? 1 : 0);
      return 0;
    }
    case PR_GET_CHILD_SUBREAPER: {
      int* out = va_arg(args, int*);
      if (out == nullptr) {
        errno = EFAULT;
        return -1;
      }
      *out = g_child_subreaper.load();
      return 0;
    }
    case PR_SET_TIMERSLACK: {
      unsigned long value = va_arg(args, unsigned long);
      g_timerslack.store(value == 0 ? 50000 : value);
      return 0;
    }
    case PR_GET_TIMERSLACK:
      return static_cast<long>(g_timerslack.load());
    case PR_SET_TSC: {
      int value = va_arg(args, int);
      if (value != 1 && value != 2) {
        errno = EINVAL;
        return -1;
      }
      g_tsc.store(value);
      return 0;
    }
    case PR_GET_TSC: {
      int* out = va_arg(args, int*);
      if (out == nullptr) {
        errno = EFAULT;
        return -1;
      }
      *out = g_tsc.load();
      return 0;
    }
    case PR_GET_TID_ADDRESS: {
      int** out = va_arg(args, int**);
      if (out == nullptr) {
        errno = EFAULT;
        return -1;
      }
      *out = &g_clear_tid;
      return LinuxTid();
    }
    case PR_SET_PTRACER: {
      unsigned long value = va_arg(args, unsigned long);
      int result = ptrace::SetPtracer(value);
      if (result < 0) {
        errno = -result;
        return -1;
      }
      return 0;
    }
    case PR_SET_VMA:
      return 0;  // anonymous VMA naming is accepted, not recorded
    default:
      errno = EINVAL;
      return -1;
  }
}

}  // namespace gesher

extern "C" {

pid_t fork(void) {
  gesher::LockForkSet();
  pid_t pid = gesher::HostFork();
  if (pid == 0) {
    gesher::RunAfterForkChild();
    gesher::UnlockForkSet(true);
    return 0;
  }
  gesher::UnlockForkSet();
  if (pid < 0) return gesher::FailWithLastError();
  return pid;
}

pid_t vfork(void) {
  // The fork set and registry resets need a real fork; vfork's shared
  // address space cannot host them. fork is a valid vfork substitute
  // (the child may not rely on sharing memory).
  return fork();
}

pid_t getppid(void) {
  using Fn = pid_t (*)();
  static Fn fn = gesher::host::Resolve<Fn>("getppid");
  return fn();
}

int execve(const char* pathname, char* const argv[], char* const envp[]) {
  gesher::HostPath host;
  if (!gesher::DiskPath(pathname, &host, ENOENT)) return -1;
  // Carry the guest mask across exec as the host mask (the new image's
  // signal layer adopts the host mask as its initial guest mask).
  sigset_t guest_mask = gesher::CurrentMask();
  uint32_t host_mask = 0;
  for (int sig = 1; sig < 32; ++sig) {
    if (guest_mask & (1ULL << (sig - 1))) {
      int host_sig = 0;
      // guest -> host via the inverse table
      static const int kGuestToHost[32] = {0,  1,  2,  3,  4,  5,  6,  10, 8,  9,  30, 11, 31,
                                           13, 14, 15, 0,  20, 19, 17, 18, 21, 22, 16, 24, 25,
                                           26, 27, 28, 23, 0,  12};
      host_sig = kGuestToHost[sig];
      if (host_sig != 0) host_mask |= (1u << (host_sig - 1));
    }
  }
  using MaskFn = int (*)(int, const uint32_t*, uint32_t*);
  static MaskFn mask_fn = gesher::host::Resolve<MaskFn>("pthread_sigmask");
  mask_fn(3 /* Darwin SIG_SETMASK; Linux's 2 is SIG_UNBLOCK here */, &host_mask, nullptr);
  using Fn = int (*)(const char*, char* const[], char* const[]);
  static Fn fn = gesher::host::Resolve<Fn>("execve");
  // A child's storage identity comes from the frozen launch identity,
  // never from environment entries guest code may have changed.
  std::vector<std::string> child_env = gesher::ExternalStorageChildEnvironment(envp);
  std::vector<char*> child_envp;
  child_envp.reserve(child_env.size() + 1);
  for (std::string& entry : child_env) child_envp.push_back(entry.data());
  child_envp.push_back(nullptr);
  if (fn(host.c_str(), argv, child_envp.data()) < 0) return gesher::FailWithLastError();
  return -1;
}

int execveat(int dirfd, const char* pathname, char* const argv[], char* const envp[], int flags) {
  if (flags & AT_EMPTY_PATH) {
    char path[1024];
    if (gesher::host::fcntl()(dirfd, 50 /* F_GETPATH */, path) < 0) {
      errno = ENOENT;
      return -1;
    }
    return execve(path, argv, envp);
  }
  std::string resolved;
  if (pathname[0] == '/') {
    resolved = pathname;
  } else if (dirfd == AT_FDCWD) {
    resolved = pathname;
  } else {
    char dir[1024];
    if (gesher::host::fcntl()(dirfd, 50 /* F_GETPATH */, dir) < 0) {
      errno = EBADF;
      return -1;
    }
    resolved = std::string(dir) + "/" + pathname;
  }
  if (flags & AT_SYMLINK_NOFOLLOW) {
    struct stat st;
    if (lstat(resolved.c_str(), &st) < 0) return -1;
    if (S_ISLNK(st.st_mode)) {
      errno = ELOOP;
      return -1;
    }
  }
  return execve(resolved.c_str(), argv, envp);
}

int fexecve(int fd, char* const argv[], char* const envp[]) {
  char path[1024];
  if (gesher::host::fcntl()(fd, 50 /* F_GETPATH */, path) < 0) {
    errno = ENOENT;
    return -1;
  }
  return execve(path, argv, envp);
}

pid_t waitpid(pid_t pid, int* status, int options) {
  using Fn = pid_t (*)(pid_t, int*, int);
  static Fn fn = gesher::host::Resolve<Fn>("waitpid");
  int host_status = 0;
  pid_t result = fn(pid, &host_status, gesher::TranslateWaitOptions(options));
  if (result < 0) return gesher::FailWithLastError();
  if (status != nullptr && result > 0) *status = gesher::TranslateWaitStatus(host_status);
  return result;
}

pid_t wait(int* status) { return waitpid(-1, status, 0); }

pid_t wait4(pid_t pid, int* status, int options, struct rusage* usage) {
  using Fn = pid_t (*)(pid_t, int*, int, void*);
  static Fn fn = gesher::host::Resolve<Fn>("wait4");
  int host_status = 0;
  unsigned char host_rusage[256]{};
  pid_t result = fn(pid, &host_status, gesher::TranslateWaitOptions(options), host_rusage);
  if (result < 0) return gesher::FailWithLastError();
  if (status != nullptr && result > 0) *status = gesher::TranslateWaitStatus(host_status);
  if (usage != nullptr && result > 0) gesher::TranslateRusage(host_rusage, usage);
  return result;
}

pid_t wait3(int* status, int options, struct rusage* usage) {
  return wait4(-1, status, options, usage);
}

int waitid(idtype_t idtype, id_t id, siginfo_t* info, int options) {
  if (info == nullptr) {
    errno = EFAULT;
    return -1;
  }
  struct HostSiginfo {
    int h_signo;
    int h_errno;
    int h_code;
    int h_pid;
    unsigned int h_uid;
    int h_status;
    void* h_addr;
    union {
      int sival_int;
      void* sival_ptr;
    } h_value;
    long h_band;
    int h_fd;
  };
  using Fn = int (*)(int, unsigned int, HostSiginfo*, int);
  static Fn fn = gesher::host::Resolve<Fn>("waitid");
  int host_idtype;
  switch (idtype) {
    case P_ALL:
      host_idtype = 0;
      break;
    case P_PID:
      host_idtype = 1;
      break;
    case P_PGID:
      host_idtype = 2;
      break;
    default:
      errno = EINVAL;
      return -1;
  }
  HostSiginfo host_info{};
  if (fn(host_idtype, static_cast<unsigned int>(id), &host_info,
         gesher::TranslateWaitOptions(options)) < 0) {
    return gesher::FailWithLastError();
  }
  memset(info, 0, sizeof(*info));
  if (host_info.h_pid == 0) return 0;  // WNOHANG with nothing to report
  info->si_signo = SIGCHLD;
  info->si_code = host_info.h_code;  // CLD_* values coincide
  info->si_pid = host_info.h_pid;
  info->si_uid = getuid();
  if (host_info.h_code == CLD_EXITED) {
    info->si_status = host_info.h_status;
  } else {
    info->si_status = gesher::HostSignalToGuest(host_info.h_status);
  }
  return 0;
}

int clone(int (*fn)(void*), void* stack, int flags, void* arg, ...) {
  (void)fn;
  (void)stack;
  (void)arg;
  if (flags & CLONE_THREAD) {
    // Threads go through gesher_pthread_create (bionic's pthread_create
    // is patched to it); a raw thread clone has no stack-switch support.
    errno = ENOSYS;
    return -1;
  }
  if (flags & (CLONE_VM | CLONE_VFORK)) {
    // vfork-shaped clone: fork is the safe substitute when the caller
    // only needs a child that execs or exits (posix_spawn's pattern is
    // served by the bionic layer's own spawn, not this path).
    pid_t pid = fork();
    if (pid != 0) return pid;
    int result = fn(arg);
    _exit(result & 0xff);
  }
  pid_t pid = fork();
  if (pid != 0) return pid;
  int result = fn(arg);
  _exit(result & 0xff);
}

}  // extern "C"

// gesher-base: kill() of a process other than this one's children
// (process_bionic's KillOtherProcess on Win32; here the signal layer's
// translated host kill reaches any process).
extern "C" int gesher_kill_other(pid_t pid, int sig) {
  return gesher::ProcessKill(pid, sig);
}

// Starts the job-death watcher if this process belongs to a job (see
// StartJobDeathWatch). The host mains (dalvikvm, gesher-exec, binderd,
// servicemanager) call it at startup; fork children restart it through
// RunAfterForkChild.
extern "C" void gesher_start_job_death_watch(void) { gesher::StartJobDeathWatch(); }
