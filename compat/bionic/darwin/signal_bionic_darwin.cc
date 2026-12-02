// gesher bionic shim: signals, Darwin backend.
//
// gesher_posix's signal layer (signal_darwin.cc) already implements the
// guest signal model: per-thread masks, pending queues, SA_SIGINFO
// handlers with arm64 ucontext translation, sigwait, async cross-process
// delivery, fault delivery. This backend adapts bionic's ABI to it:
// bionic's struct sigaction layout, its 64-bit sigset_t words, its
// SIGRTMIN (32 + 10 reserved = 42), and handler delivery in bionic's
// ucontext form. Signal numbers are Linux's on both sides.

#include "../shim_internal.h"

#include <gesher/bionic_shim.h>
#include <gesher/fork.h>
#include <gesher/signal_delivery.h>

#include <errno.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

extern "C" int gesher_kill_other(pid_t pid, int sig);

namespace gesher::bionic {
namespace {

constexpr int kNsig = 65;  // signals 1..64
constexpr int kSigrtMin = 32 + 10;
constexpr uintptr_t kSigDfl = 0, kSigIgn = 1;
constexpr int kSiQueue = -1;

// bionic's LP64 struct sigaction.
struct BionicSigaction {
  int32_t sa_flags;
  int32_t pad;
  uintptr_t handler;
  uint64_t sa_mask;
  uintptr_t sa_restorer;
};

// Linux siginfo_t (128 bytes) — the same layout gesher_posix delivers.
struct BionicSiginfo {
  int32_t signo;
  int32_t error;
  int32_t code;
  int32_t pad;
  int32_t pid;
  uint32_t uid;
  uint64_t value;
  uint8_t rest[128 - 32];
};
static_assert(sizeof(BionicSiginfo) == 128);
static_assert(sizeof(siginfo_t) == 128);

struct BionicStack {
  void* ss_sp;
  int32_t ss_flags;
  uint64_t ss_size;
};
static_assert(sizeof(BionicStack) == 24);

// The installed bionic handlers, by signal. The posix layer holds the
// trampoline; delivery converts siginfo (identical layout) and passes the
// posix ucontext, whose arm64 kernel layout is bionic's.
struct Installed {
  uintptr_t handler = kSigDfl;
  int32_t flags = 0;
  uint64_t mask = 0;
};
Installed g_installed[kNsig];
std::mutex g_installed_mutex;

void Trampoline(int sig, siginfo_t* info, void* ucontext) {
  Installed installed;
  {
    std::lock_guard<std::mutex> lock(g_installed_mutex);
    installed = g_installed[sig];
  }
  if (installed.handler == kSigDfl || installed.handler == kSigIgn) return;
  BionicSiginfo copy{};
  if (info != nullptr) std::memcpy(&copy, info, sizeof(copy));
  copy.signo = sig;
  if (installed.flags & SA_SIGINFO) {
    reinterpret_cast<void(BIONIC_SYSV*)(int, BionicSiginfo*, void*)>(installed.handler)(
        sig, &copy, ucontext);
  } else {
    reinterpret_cast<void(BIONIC_SYSV*)(int)>(installed.handler)(sig);
  }
}

sigset_t ToSigset(uint64_t word) {
  sigset_t set;
  sigemptyset(&set);
  for (int sig = 1; sig < kNsig; ++sig) {
    if (word & (1ull << (sig - 1))) sigaddset(&set, sig);
  }
  return set;
}

uint64_t FromSigset(const sigset_t& set) {
  uint64_t word = 0;
  for (int sig = 1; sig < kNsig; ++sig) {
    if (sigismember(&set, sig) == 1) word |= 1ull << (sig - 1);
  }
  return word;
}

int BIONIC_SYSV CurrentSigrtmin() { return kSigrtMin; }
int BIONIC_SYSV CurrentSigrtmax() { return kNsig - 1; }

int BIONIC_SYSV Sigaction(int sig, const BionicSigaction* act, BionicSigaction* old) {
  if (sig < 1 || sig >= kNsig) return errno = EINVAL, -1;
  struct sigaction host_act {};
  struct sigaction host_old {};
  {
    std::lock_guard<std::mutex> lock(g_installed_mutex);
    if (old != nullptr) {
      old->sa_flags = g_installed[sig].flags;
      old->pad = 0;
      old->handler = g_installed[sig].handler;
      old->sa_mask = g_installed[sig].mask;
      old->sa_restorer = 0;
    }
    if (act == nullptr) return 0;
    host_act.sa_flags = act->sa_flags;
    host_act.sa_mask = ToSigset(act->sa_mask);
    if (act->handler == kSigDfl) {
      host_act.sa_handler = SIG_DFL;
    } else if (act->handler == kSigIgn) {
      host_act.sa_handler = SIG_IGN;
    } else {
      host_act.sa_sigaction = Trampoline;
      host_act.sa_flags |= SA_SIGINFO;
    }
    if (sigaction(sig, &host_act, &host_old) != 0) return -1;
    g_installed[sig] = {act->handler, act->sa_flags, act->sa_mask};
  }
  return 0;
}

uintptr_t BIONIC_SYSV Signal(int sig, uintptr_t handler) {
  BionicSigaction act{}, old{};
  act.handler = handler;
  act.sa_flags = SA_RESTART;
  if (Sigaction(sig, &act, &old) != 0) return static_cast<uintptr_t>(-1);
  return old.handler;
}

int BIONIC_SYSV Sigemptyset(uint64_t* set) {
  if (set == nullptr) return errno = EINVAL, -1;
  *set = 0;
  return 0;
}
int BIONIC_SYSV Sigfillset(uint64_t* set) {
  if (set == nullptr) return errno = EINVAL, -1;
  *set = ~0ull;
  return 0;
}
int BIONIC_SYSV Sigaddset(uint64_t* set, int sig) {
  if (set == nullptr || sig < 1 || sig >= kNsig) return errno = EINVAL, -1;
  *set |= 1ull << (sig - 1);
  return 0;
}
int BIONIC_SYSV Sigdelset(uint64_t* set, int sig) {
  if (set == nullptr || sig < 1 || sig >= kNsig) return errno = EINVAL, -1;
  *set &= ~(1ull << (sig - 1));
  return 0;
}
int BIONIC_SYSV Sigismember(const uint64_t* set, int sig) {
  if (set == nullptr || sig < 1 || sig >= kNsig) return errno = EINVAL, -1;
  return (*set & (1ull << (sig - 1))) != 0 ? 1 : 0;
}

int BIONIC_SYSV PthreadSigmask(int how, const uint64_t* set, uint64_t* old) {
  sigset_t host_set, host_old;
  sigemptyset(&host_old);
  if (set != nullptr) host_set = ToSigset(*set);
  if (pthread_sigmask(how, set != nullptr ? &host_set : nullptr, &host_old) != 0) {
    return errno;
  }
  if (old != nullptr) *old = FromSigset(host_old);
  return 0;
}

int BIONIC_SYSV Sigprocmask(int how, const uint64_t* set, uint64_t* old) {
  return PthreadSigmask(how, set, old) == 0 ? 0 : -1;
}

int BIONIC_SYSV Raise(int sig) { return tgkill(getpid(), gettid(), sig); }

int BIONIC_SYSV Kill(int pid, int sig) {
  if (pid == getpid() || pid == 0 || pid < -1) return kill(pid, sig);
  return gesher_kill_other(pid, sig);
}

int BIONIC_SYSV Killpg(int pgrp, int sig) { return kill(-pgrp, sig); }

int BIONIC_SYSV Sigqueue(int pid, int sig, uint64_t value) {
  if (sig < 1 || sig >= kNsig) return errno = EINVAL, -1;
  if (pid == getpid()) {
    gesher::PendingSignal pending;
    pending.signo = sig;
    pending.info.si_signo = sig;
    pending.info.si_code = kSiQueue;
    pending.info.si_pid = getpid();
    pending.info.si_uid = getuid();
    pending.info.si_value.sival_ptr = reinterpret_cast<void*>(value);
    return gesher::EnqueueProcess(pending);
  }
  // Queued values do not cross processes in this transport (the host kill
  // carries no value); an ordinary signal still goes.
  return gesher_kill_other(pid, sig);
}

int BIONIC_SYSV PthreadKill(uint64_t thread, int sig) {
  void* lifetime = nullptr;
  const int result = PthreadSignalTarget(thread, &lifetime);
  if (result != 0) return result;
  const int32_t tid = static_cast<int32_t>(reinterpret_cast<intptr_t>(lifetime));
  return tgkill(getpid(), tid, sig) == 0 ? 0 : errno;
}

int BIONIC_SYSV Tgkill(int tgid, int tid, int sig) { return tgkill(tgid, tid, sig); }
int BIONIC_SYSV Tkill(int tid, int sig) { return tgkill(getpid(), tid, sig); }

void BIONIC_SYSV DeliverSignalsToGuestThread() { gesher::DeliverPendingSignals(); }

int BIONIC_SYSV Sigpending(uint64_t* set) {
  if (set == nullptr) return errno = EINVAL, -1;
  sigset_t host;
  if (sigpending(&host) != 0) return -1;
  *set = FromSigset(host);
  return 0;
}

int BIONIC_SYSV Sigwait(const uint64_t* set, int* sig) {
  if (set == nullptr || sig == nullptr) return EINVAL;
  sigset_t host = ToSigset(*set);
  return sigwait(&host, sig);
}

int BIONIC_SYSV Sigwaitinfo(const uint64_t* set, BionicSiginfo* info) {
  if (set == nullptr) return errno = EINVAL, -1;
  sigset_t host = ToSigset(*set);
  siginfo_t host_info{};
  const int result = sigwaitinfo(&host, &host_info);
  if (result > 0 && info != nullptr) std::memcpy(info, &host_info, sizeof(*info));
  return result;
}

int BIONIC_SYSV Sigtimedwait(const uint64_t* set, BionicSiginfo* info,
                             const struct timespec* timeout) {
  if (set == nullptr) return errno = EINVAL, -1;
  sigset_t host = ToSigset(*set);
  siginfo_t host_info{};
  const int result = sigtimedwait(&host, &host_info, timeout);
  if (result > 0 && info != nullptr) std::memcpy(info, &host_info, sizeof(*info));
  return result;
}

int BIONIC_SYSV Sigsuspend(const uint64_t* set) {
  if (set == nullptr) return errno = EINVAL, -1;
  sigset_t host = ToSigset(*set);
  return sigsuspend(&host);
}

int BIONIC_SYSV Pause() { return pause(); }

int BIONIC_SYSV Sigaltstack(const BionicStack* ss, BionicStack* old) {
  stack_t host_ss{}, host_old{};
  if (ss != nullptr) {
    host_ss.ss_sp = ss->ss_sp;
    host_ss.ss_flags = ss->ss_flags;
    host_ss.ss_size = static_cast<size_t>(ss->ss_size);
  }
  if (sigaltstack(ss != nullptr ? &host_ss : nullptr, old != nullptr ? &host_old : nullptr) !=
      0) {
    return -1;
  }
  if (old != nullptr) {
    old->ss_sp = host_old.ss_sp;
    old->ss_flags = host_old.ss_flags;
    old->ss_size = host_old.ss_size;
  }
  return 0;
}

const char* const kNames[32] = {"",     "HUP",  "INT",  "QUIT", "ILL",  "TRAP", "ABRT",
                                "BUS",  "FPE",  "KILL", "USR1", "SEGV", "USR2", "PIPE",
                                "ALRM", "TERM", "STKFLT", "CHLD", "CONT", "STOP", "TSTP",
                                "TTIN", "TTOU", "URG",  "XCPU", "XFSZ", "VTALRM", "PROF",
                                "WINCH", "IO",  "PWR",  "SYS"};
const char* const kDescriptions[32] = {
    "", "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/breakpoint trap",
    "Aborted", "Bus error", "Floating-point exception", "Killed", "User defined signal 1",
    "Segmentation fault", "User defined signal 2", "Broken pipe", "Alarm clock",
    "Terminated", "Stack fault", "Child exited", "Continued", "Stopped (signal)",
    "Stopped", "Stopped (tty input)", "Stopped (tty output)", "Urgent I/O condition",
    "CPU time limit exceeded", "File size limit exceeded", "Virtual timer expired",
    "Profiling timer expired", "Window changed", "I/O possible", "Power failure",
    "Bad system call"};

const char* g_sys_siglist[kNsig];
const char* g_sys_signame[kNsig];

char* BIONIC_SYSV Strsignal(int sig) {
  if (sig < 1 || sig >= kNsig) return const_cast<char*>("Unknown signal");
  return const_cast<char*>(g_sys_siglist[sig]);
}

void BIONIC_SYSV Psignal(int sig, const char* msg) {
  if (msg != nullptr && msg[0] != '\0') std::fprintf(stderr, "%s: ", msg);
  std::fprintf(stderr, "%s\n", Strsignal(sig));
}

[[noreturn]] void BIONIC_SYSV Abort() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGABRT);
  pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
  Raise(SIGABRT);
  struct sigaction act {};
  act.sa_handler = SIG_DFL;
  sigemptyset(&act.sa_mask);
  sigaction(SIGABRT, &act, nullptr);
  Raise(SIGABRT);
  _exit(128 + SIGABRT);
}

unsigned BIONIC_SYSV Alarm(unsigned seconds) { return alarm(seconds); }
long BIONIC_SYSV AlarmSyscall(unsigned seconds) { return alarm(seconds); }

int BIONIC_SYSV Getitimer(int which, struct itimerval* value) {
  return getitimer(which, value);
}
int BIONIC_SYSV Setitimer(int which, const struct itimerval* value, struct itimerval* old) {
  return setitimer(which, value, old);
}

}  // namespace

void SignalForkChild() {
  // gesher_posix's signal layer reinitializes itself in the child
  // (SignalAfterFork); the installed-handler table is process state the
  // child inherits unchanged, as on Linux.
}

bool SignalsAuthoritative() { return true; }

void RegisterSignal(SymbolTable& t) {
#define E(name, fn) t[name] = reinterpret_cast<void*>(&fn)
  E("__libc_current_sigrtmin", CurrentSigrtmin);
  E("__libc_current_sigrtmax", CurrentSigrtmax);
  E("sigaction", Sigaction);
  E("sigaction64", Sigaction);
  E("signal", Signal);
  E("bsd_signal", Signal);
  E("sysv_signal", Signal);
  E("sigemptyset", Sigemptyset);
  E("sigemptyset64", Sigemptyset);
  E("sigfillset", Sigfillset);
  E("sigfillset64", Sigfillset);
  E("sigaddset", Sigaddset);
  E("sigaddset64", Sigaddset);
  E("sigdelset", Sigdelset);
  E("sigdelset64", Sigdelset);
  E("sigismember", Sigismember);
  E("sigismember64", Sigismember);
  E("sigprocmask", Sigprocmask);
  E("sigprocmask64", Sigprocmask);
  E("pthread_sigmask", PthreadSigmask);
  E("pthread_sigmask64", PthreadSigmask);
  E("raise", Raise);
  E("kill", Kill);
  E("killpg", Killpg);
  E("sigqueue", Sigqueue);
  E("pthread_kill", PthreadKill);
  E("tgkill", Tgkill);
  E("tkill", Tkill);
  E("__gesher_deliver_signals", DeliverSignalsToGuestThread);
  E("sigpending", Sigpending);
  E("sigpending64", Sigpending);
  E("sigwait", Sigwait);
  E("sigwait64", Sigwait);
  E("sigwaitinfo", Sigwaitinfo);
  E("sigwaitinfo64", Sigwaitinfo);
  E("sigtimedwait", Sigtimedwait);
  E("sigtimedwait64", Sigtimedwait);
  E("sigsuspend", Sigsuspend);
  E("sigsuspend64", Sigsuspend);
  E("pause", Pause);
  E("sigaltstack", Sigaltstack);
  E("strsignal", Strsignal);
  E("psignal", Psignal);
  E("abort", Abort);
  E("alarm", Alarm);
  E("__gesher_alarm_syscall", AlarmSyscall);
  E("getitimer", Getitimer);
  E("setitimer", Setitimer);
#undef E
  for (int i = 1; i < kNsig; ++i) {
    g_sys_siglist[i] = i < 32 ? kDescriptions[i] : "Real-time signal";
    g_sys_signame[i] = i < 32 ? kNames[i] : "RT";
  }
  t["sys_siglist"] = g_sys_siglist;
  t["sys_signame"] = g_sys_signame;
}

}  // namespace gesher::bionic
