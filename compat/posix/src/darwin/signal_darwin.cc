// gesher-base: Linux signal semantics on Darwin. Guest signals (Linux
// numbers, Linux siginfo/ucontext layouts) are emulated over a pending
// queue: kill/raise/pthread_kill enqueue, a host SIGINFO nudge interrupts
// the target thread, and delivery runs the guest handler with a
// translated siginfo. Hardware faults (SIGSEGV/SIGBUS/SIGILL/SIGFPE/
// SIGTRAP) arrive through real host handlers and are translated,
// including the arm64 register state ART's fault handler reads and
// writes back.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include "../internal.h"
#include <gesher/futex_interrupt.h>
#include <gesher/ptrace_state.h>
#include <gesher/signal_delivery.h>
#include "host_libc.h"

#include <sys/ucontext.h>

extern "C" int pthread_threadid_np(pthread_t thread, uint64_t* thread_id);

namespace gesher {
namespace {

// Guest (Linux) -> host (Darwin) signal numbers. 0 = no host equivalent
// (queue-only delivery).
constexpr int kGuestToHost[65] = {
    0,  1,  2,  3,  4,  5,  6,  10, 8,  9,  30, 11, 31, 13, 14, 15, 0,  20, 19, 17, 18, 21,
    22, 16, 24, 25, 26, 27, 28, 23, 0,  12, 0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0};

constexpr int kHostNudge = 29;  // SIGINFO: no guest signal maps to it

bool IsStopSignal(int sig) {
  return sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
}

bool DefaultIgnores(int sig) {
  return sig == SIGCHLD || sig == SIGURG || sig == SIGWINCH || sig == SIGIO || sig == SIGCONT;
}

bool DefaultStops(int sig) { return IsStopSignal(sig); }

struct GuestAction {
  sighandler_t handler = SIG_DFL;
  void (*sigaction_handler)(int, siginfo_t*, void*) = nullptr;
  sigset_t mask{};
  int flags = 0;
};

struct ThreadState {
  pthread_t thread{};
  int32_t tid = 0;
  sigset_t mask{};
  std::deque<PendingSignal> pending;
  std::condition_variable cv;
  bool registered = false;
  // The thread's futex waits are interruptible while a bionic shim wait has
  // attached `futex_cell` (AttachThreadFutexInterrupt): a signal directed at
  // it then ends the wait (futex_interrupt.h). The cell lives with the state,
  // which senders keep alive through their shared_ptr while they request.
  gesher_futex_interrupt futex_cell = GESHER_FUTEX_INTERRUPT_INIT;
  std::atomic<bool> futex_attached{false};
};

std::mutex g_mutex;
GuestAction g_actions[65];
std::deque<PendingSignal> g_process_pending;
std::map<pthread_t, std::shared_ptr<ThreadState>> g_threads;
std::condition_variable g_process_cv;
std::atomic<bool> g_initialized{false};
std::atomic<int32_t> g_next_tid{0};

int32_t AssignLinuxTid() {
  using Fn = int (*)();
  static Fn main_np = host::Resolve<Fn>("pthread_main_np");
  if (main_np() != 0) return static_cast<int32_t>(getpid());
  int32_t expected = 0;
  g_next_tid.compare_exchange_strong(expected, static_cast<int32_t>(getpid()) + 1);
  return g_next_tid.fetch_add(1);
}

thread_local ThreadState* g_self = nullptr;
thread_local bool g_last_restart = false;
// Guest handlers run on this thread, and how many of them lacked SA_RESTART
// (SignalHandlerCounts). Delivery happens in the host's nudge handler as well
// as at explicit delivery points, so a blocking wait that a signal ended has
// usually had its handler run by the time it returns; the counts are how the
// bionic shim tells.
thread_local uint64_t g_handlers_run = 0;
thread_local uint64_t g_handlers_without_restart = 0;

ThreadState* Self() {
  if (g_self != nullptr) return g_self;
  std::lock_guard<std::mutex> lock(g_mutex);
  pthread_t self = pthread_self();
  auto it = g_threads.find(self);
  if (it != g_threads.end()) {
    g_self = it->second.get();
    return g_self;
  }
  auto state = std::make_shared<ThreadState>();
  state->thread = self;
  state->tid = AssignLinuxTid();
  state->registered = true;
  g_threads[self] = state;
  g_self = state.get();
  return g_self;
}

bool Blocked(const ThreadState* thread, int sig) {
  return (thread->mask & (1ULL << (sig - 1))) != 0;
}

void Nudge(const std::shared_ptr<ThreadState>& thread) {
  // A wait on a futex word has no host signal to end it early on its own
  // (ulock waits restart): ask the attached cell.
  if (thread->futex_attached.load(std::memory_order_acquire)) {
    gesher_futex_interrupt_request(&thread->futex_cell);
  }
  using Fn = int (*)(pthread_t, int);
  static Fn fn = host::Resolve<Fn>("pthread_kill");
  fn(thread->thread, kHostNudge);
}

void DeliverOne(ThreadState* thread, const PendingSignal& pending);
extern "C" void AsyncSignalHandler(int host_sig, siginfo_t* host_info, void* context);
int HostToGuestSignal(int host_sig);
int EnqueueProcessImpl(const PendingSignal& pending);
void DeliverPending(ThreadState* thread);

struct HostSigaction {
  void* handler_fn;
  void* sa_trampoline;
  uint32_t sa_mask;
  int sa_flags;
};

void HostSigactionSet(int host_sig, void (*handler)(int, siginfo_t*, void*), int flags) {
  using Fn = int (*)(int, const HostSigaction*, HostSigaction*);
  static Fn fn = host::Resolve<Fn>("sigaction");
  HostSigaction action{};
  action.handler_fn = reinterpret_cast<void*>(handler);
  action.sa_mask = 0;
  action.sa_flags = flags;
  fn(host_sig, &action, nullptr);
}

void TerminateWithSignal(int sig) {
  int host_sig = kGuestToHost[sig];
  if (host_sig == 0) host_sig = 6;  // SIGABRT
  // Restore the host default and re-raise so the process dies (and cores)
  // with the right signal.
  HostSigactionSet(host_sig, reinterpret_cast<void (*)(int, siginfo_t*, void*)>(reinterpret_cast<void*>(SIG_DFL)), 0);
  using MaskFn = int (*)(int, const uint32_t*, uint32_t*);
  static MaskFn mask_fn = host::Resolve<MaskFn>("pthread_sigmask");
  uint32_t unblock = (1u << (host_sig - 1));
  mask_fn(2 /* Darwin SIG_UNBLOCK; Linux's 1 is SIG_BLOCK here */, &unblock, nullptr);
  using RaiseFn = int (*)(int);
  static RaiseFn raise_fn = host::Resolve<RaiseFn>("raise");
  raise_fn(host_sig);
  ptrace::RecordExit(sig);  // wait status: signaled by sig
  _exit(128 + sig);
}

void DeliverOne(ThreadState* thread, const PendingSignal& pending) {
  int sig = pending.signo;
  GuestAction action;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    action = g_actions[sig];
  }
  if (action.handler == SIG_IGN) return;
  if (action.handler == SIG_DFL) {
    if (DefaultIgnores(sig)) return;
    if (sig == SIGCONT) {
      // Resume: the host SIGCONT was already sent by the sender path.
      return;
    }
    if (DefaultStops(sig)) {
      int host_sig = kGuestToHost[sig];
      if (host_sig != 0) {
        HostSigactionSet(host_sig, reinterpret_cast<void (*)(int, siginfo_t*, void*)>(reinterpret_cast<void*>(SIG_DFL)), 0);
        using RaiseFn = int (*)(int);
        static RaiseFn raise_fn = host::Resolve<RaiseFn>("raise");
        raise_fn(host_sig);
        // Resumed by SIGCONT: restore the async handler so the next stop
        // signal reaches the guest disposition again.
        HostSigactionSet(host_sig, AsyncSignalHandler, 0x0040);
      }
      return;
    }
    TerminateWithSignal(sig);
    return;
  }
  // Run the guest handler with the signal (and sa_mask) blocked, unless
  // SA_NODEFER.
  sigset_t saved_mask = thread->mask;
  if (!(action.flags & SA_NODEFER)) thread->mask |= (1ULL << (sig - 1));
  thread->mask |= action.mask;
  g_last_restart = (action.flags & SA_RESTART) != 0;
  ++g_handlers_run;
  if (!g_last_restart) ++g_handlers_without_restart;
  siginfo_t info = pending.info;
  if (action.flags & SA_SIGINFO) {
    ucontext_t context{};
    context.uc_sigmask = saved_mask;
    action.sigaction_handler(sig, &info, &context);
  } else {
    action.handler(sig);
  }
  thread->mask = saved_mask;
  if (action.flags & SA_RESETHAND) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_actions[sig].handler = SIG_DFL;
    g_actions[sig].sigaction_handler = nullptr;
  }
}

void DeliverPending(ThreadState* thread) {
  while (true) {
    PendingSignal next;
    bool have = false;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      // Thread-directed first, then process-directed.
      for (auto it = thread->pending.begin(); it != thread->pending.end(); ++it) {
        if (!Blocked(thread, it->signo)) {
          next = *it;
          thread->pending.erase(it);
          have = true;
          break;
        }
      }
      if (!have) {
        for (auto it = g_process_pending.begin(); it != g_process_pending.end(); ++it) {
          if (!Blocked(thread, it->signo)) {
            next = *it;
            g_process_pending.erase(it);
            have = true;
            break;
          }
        }
      }
    }
    if (!have) return;
    DeliverOne(thread, next);
  }
}

thread_local bool g_delivery_deferred = false;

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

struct AsyncSlot {
  std::atomic<bool> filled{false};
  PendingSignal pending;
};

AsyncSlot g_async_slots[65];
std::atomic<uint64_t> g_async_pending{0};

void DrainAsync() {
  uint64_t bits = g_async_pending.exchange(0);
  for (int sig = 1; sig < 65; ++sig) {
    if (!(bits & (1ULL << (sig - 1)))) continue;
    AsyncSlot& slot = g_async_slots[sig];
    if (!slot.filled.exchange(false)) continue;
    EnqueueProcessImpl(slot.pending);
  }
}

extern "C" void AsyncSignalHandler(int host_sig, siginfo_t* host_info_raw, void*) {
  int sig = HostToGuestSignal(host_sig);
  if (sig <= 0 || sig >= 65) return;
  AsyncSlot& slot = g_async_slots[sig];
  PendingSignal pending{};
  pending.signo = sig;
  pending.info.si_signo = sig;
  pending.info.si_errno = 0;
  const auto* host_info = reinterpret_cast<const HostSiginfo*>(host_info_raw);
  if (host_info != nullptr) {
    pending.info.si_code = host_info->h_code;
    pending.info.si_pid = host_info->h_pid;
    pending.info.si_uid = host_info->h_uid;
    pending.info.si_status = host_info->h_status;
    pending.info.si_addr = host_info->h_addr;
    pending.info.si_value.sival_ptr = host_info->h_value.sival_ptr;
  } else {
    pending.info.si_code = SI_USER;
  }
  if (sig == SIGCHLD && host_info != nullptr) {
    // si_status carries the exit code, or the host signal number for
    // CLD_KILLED/CLD_DUMPED/CLD_STOPPED: translate the signal form.
    if (host_info->h_code == 2 || host_info->h_code == 3 || host_info->h_code == 5) {
      pending.info.si_status = HostToGuestSignal(host_info->h_status);
    }
  }
  slot.pending = pending;
  slot.filled.store(true, std::memory_order_release);
  g_async_pending.fetch_or(1ULL << (sig - 1), std::memory_order_release);
  if (g_self != nullptr) {
    if (g_mutex.try_lock()) {
      g_mutex.unlock();
      DeliverPending(g_self);
    } else {
      g_delivery_deferred = true;
    }
  }
}

extern "C" void NudgeHandler(int, siginfo_t*, void*) {
  if (g_self == nullptr) return;  // not registered yet; registration delivers
  if (!g_mutex.try_lock()) {
    g_delivery_deferred = true;
    return;
  }
  g_mutex.unlock();
  DrainAsync();
  DeliverPending(g_self);
}

// ------------------------------------------------------------ fault signals

struct HostArmThreadState {
  uint64_t x[29];
  uint64_t fp;
  uint64_t lr;
  uint64_t sp;
  uint64_t pc;
  uint32_t cpsr;
  uint32_t pad;
};

struct HostArmNeonState {
  uint8_t q[32 * 16];
  uint32_t fpsr;
  uint32_t fpcr;
};

struct HostMcontext {
  void* es;   // arm_exception_state64*
  void* ss;   // arm_thread_state64*
  void* ns;   // arm_neon_state64*
};

struct HostUcontext {
  int uc_onstack;
  uint32_t uc_sigmask;
  stack_t uc_stack;
  void* uc_link;
  size_t uc_mcsize;
  HostMcontext* uc_mcontext;
};

int HostToGuestSignal(int host_sig) {
  for (int guest = 1; guest < 65; ++guest) {
    if (kGuestToHost[guest] == host_sig) return guest;
  }
  return host_sig;
}

int TranslateFaultCode(int guest_sig, int host_code) {
  if (guest_sig == SIGFPE) {
    // Darwin FPE codes -> Linux: FLTDIV 1->3, FLTOVF 2->4, FLTUND 3->5,
    // FLTRES 4->6, FLTINV 5->7, FLTSUB 6->8, INTDIV 7->1, INTOVF 8->2.
    switch (host_code) {
      case 1: return 3;
      case 2: return 4;
      case 3: return 5;
      case 4: return 6;
      case 5: return 7;
      case 6: return 8;
      case 7: return 1;
      case 8: return 2;
      default: return host_code;
    }
  }
  return host_code;  // SEGV/BUS/ILL/TRAP codes coincide
}

extern "C" void FaultHandler(int host_sig, siginfo_t* host_info, void* host_context) {
  int sig = HostToGuestSignal(host_sig);
  GuestAction action;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    action = g_actions[sig];
  }
  if (action.handler == SIG_DFL || action.handler == SIG_IGN) {
    if (action.handler == SIG_DFL) {
      siginfo_t report_info{};
      report_info.si_signo = sig;
      report_info.si_code = TranslateFaultCode(sig, host_info != nullptr ? host_info->si_code : 0);
      report_info.si_addr = host_info != nullptr ? host_info->si_addr : nullptr;
      ReportCrash(sig, &report_info, host_context);
    }
    TerminateWithSignal(sig);
    return;
  }
  if (CrashTraceEnabled()) {
    siginfo_t report_info{};
    report_info.si_signo = sig;
    report_info.si_code = TranslateFaultCode(sig, host_info != nullptr ? host_info->si_code : 0);
    report_info.si_addr = host_info != nullptr ? host_info->si_addr : nullptr;
    ReportCrash(sig, &report_info, host_context);
  }
  siginfo_t info{};
  info.si_signo = sig;
  info.si_errno = 0;
  info.si_code = TranslateFaultCode(sig, host_info != nullptr ? host_info->si_code : 0);
  info.si_addr = host_info != nullptr ? host_info->si_addr : nullptr;

  ucontext_t guest_context{};
#if defined(__aarch64__)
  auto* host_uc = static_cast<HostUcontext*>(host_context);
  HostArmThreadState* host_state = nullptr;
  if (host_uc != nullptr && host_uc->uc_mcontext != nullptr) {
    host_state = static_cast<HostArmThreadState*>(host_uc->uc_mcontext->ss);
  }
  if (host_state != nullptr) {
    guest_context.uc_mcontext.fault_address = reinterpret_cast<uint64_t>(info.si_addr);
    for (int i = 0; i < 29; ++i) guest_context.uc_mcontext.regs[i] = host_state->x[i];
    guest_context.uc_mcontext.regs[29] = host_state->fp;
    guest_context.uc_mcontext.regs[30] = host_state->lr;
    guest_context.uc_mcontext.sp = host_state->sp;
    guest_context.uc_mcontext.pc = host_state->pc;
    guest_context.uc_mcontext.pstate = host_state->cpsr;
    auto* host_neon = static_cast<HostArmNeonState*>(host_uc->uc_mcontext->ns);
    if (host_neon != nullptr) {
      guest_context.__fpregs_mem.fpcr = host_neon->fpcr;
      guest_context.__fpregs_mem.fpsr = host_neon->fpsr;
      memcpy(guest_context.__fpregs_mem.vregs, host_neon->q, sizeof(host_neon->q));
    }
  }
  ThreadState* thread = Self();
  sigset_t saved_mask = thread->mask;
  if (!(action.flags & SA_NODEFER)) thread->mask |= (1ULL << (sig - 1));
  thread->mask |= action.mask;
  guest_context.uc_sigmask = saved_mask;
  if (action.flags & SA_SIGINFO) {
    action.sigaction_handler(sig, &info, &guest_context);
  } else {
    action.handler(sig);
  }
  thread->mask = saved_mask;
  if (action.flags & SA_RESETHAND) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_actions[sig].handler = SIG_DFL;
    g_actions[sig].sigaction_handler = nullptr;
  }
  // Write back the (possibly adjusted) register state.
  if (host_state != nullptr) {
    for (int i = 0; i < 29; ++i) host_state->x[i] = guest_context.uc_mcontext.regs[i];
    host_state->fp = guest_context.uc_mcontext.regs[29];
    host_state->lr = guest_context.uc_mcontext.regs[30];
    host_state->sp = guest_context.uc_mcontext.sp;
    host_state->pc = guest_context.uc_mcontext.pc;
    host_state->cpsr = static_cast<uint32_t>(guest_context.uc_mcontext.pstate);
  }
#else
  (void)host_context;
  (void)guest_context;
  (void)info;
#endif
}

void InstallHostHandlers() {
  // Host SA_SIGINFO is 0x0040 and SA_ONSTACK 0x0001 on Darwin.
  HostSigactionSet(kHostNudge, NudgeHandler, 0x0040);
  for (int guest : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) {
    HostSigactionSet(kGuestToHost[guest], FaultHandler, 0x0040 | 0x0001);
  }
  // Every other translatable signal gets an async handler so a host kill
  // from another process reaches the guest disposition instead of the
  // host default. SIGKILL/SIGSTOP keep kernel semantics; SIGCONT's
  // handler runs after the kernel resumes the process.
  for (int guest = 1; guest < 65; ++guest) {
    int host_sig = kGuestToHost[guest];
    if (host_sig == 0 || guest == SIGKILL || guest == SIGSTOP) continue;
    if (guest == SIGSEGV || guest == SIGBUS || guest == SIGILL || guest == SIGFPE ||
        guest == SIGTRAP) {
      continue;
    }
    HostSigactionSet(host_sig, AsyncSignalHandler, 0x0040);
  }
}

void EnsureInitialized() {
  bool expected = false;
  if (g_initialized.compare_exchange_strong(expected, true)) {
    InstallHostHandlers();
  }
}

PendingSignal MakeKillSignal(int sig, int code, const union sigval* value) {
  PendingSignal pending;
  pending.signo = sig;
  pending.info.si_signo = sig;
  pending.info.si_errno = 0;
  pending.info.si_code = code;
  pending.info.si_pid = getpid();
  pending.info.si_uid = getuid();
  if (value != nullptr) pending.info.si_value = *value;
  return pending;
}

int EnqueueProcessImpl(const PendingSignal& pending) {
  std::shared_ptr<ThreadState> target;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_process_pending.push_back(pending);
    for (auto& [thread, state] : g_threads) {
      if (!Blocked(state.get(), pending.signo)) {
        target = state;
        break;
      }
    }
  }
  g_process_cv.notify_all();
  if (target != nullptr) Nudge(target);
  return 0;
}

int EnqueueThread(int32_t tid, const PendingSignal& pending) {
  std::shared_ptr<ThreadState> target;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& [thread, state] : g_threads) {
      if (state->tid == tid) {
        state->pending.push_back(pending);
        target = state;
        break;
      }
    }
  }
  if (target == nullptr) {
    errno = ESRCH;
    return -1;
  }
  target->cv.notify_all();
  if (!Blocked(target.get(), pending.signo)) Nudge(target);
  return 0;
}

}  // namespace

void RegisterThread(pthread_t thread, sigset_t inherited_mask) {
  EnsureInitialized();
  std::lock_guard<std::mutex> lock(g_mutex);
  auto state = std::make_shared<ThreadState>();
  state->thread = thread;
  state->tid = AssignLinuxTid();
  state->mask = inherited_mask;
  state->registered = true;
  g_threads[thread] = state;
}

void UnregisterThread(pthread_t thread) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_threads.erase(thread);
  if (g_self != nullptr && g_self->thread == thread) g_self = nullptr;
}

sigset_t CurrentMask() { return Self()->mask; }

bool LastDeliveryRestart() { return g_last_restart; }

void SignalHandlerCounts(uint64_t* ran, uint64_t* without_restart) {
  *ran = g_handlers_run;
  *without_restart = g_handlers_without_restart;
}

gesher_futex_interrupt* AttachThreadFutexInterrupt() {
  ThreadState* self = Self();
  // Hook the cell (clearing any stale request) before Nudge can see the
  // thread as attached; detach reverses the order. A Nudge that still
  // lands in the detach window is serialized by the cell lock inside
  // gesher_futex_interrupt_request/attach and cleared by the next attach.
  gesher_futex_interrupt_attach(&self->futex_cell);
  self->futex_attached.store(true, std::memory_order_release);
  return &self->futex_cell;
}

void DetachThreadFutexInterrupt() {
  Self()->futex_attached.store(false, std::memory_order_release);
  gesher_futex_interrupt_attach(nullptr);
}

int ThreadKill(int tid, int sig) {
  if (sig < 0 || sig >= 65) {
    errno = EINVAL;
    return -1;
  }
  EnsureInitialized();
  if (sig == 0) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& [thread, state] : g_threads) {
      if (state->tid == tid) return 0;
    }
    errno = ESRCH;
    return -1;
  }
  if (sig == SIGKILL) {
    using Fn = int (*)(pthread_t, int);
    static Fn fn = host::Resolve<Fn>("pthread_kill");
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& [thread, state] : g_threads) {
      if (state->tid == tid) {
        fn(thread, 9);
        return 0;
      }
    }
    errno = ESRCH;
    return -1;
  }
  return EnqueueThread(tid, MakeKillSignal(sig, -6 /* SI_TKILL */, nullptr));
}

int ProcessKill(int pid, int sig) {
  if (sig < 0 || sig >= 65) {
    errno = EINVAL;
    return -1;
  }
  EnsureInitialized();
  if (pid == getpid() || pid == 0) {
    if (sig == 0) return 0;
    using RaiseFn = int (*)(int);
    static RaiseFn raise_fn = host::Resolve<RaiseFn>("raise");
    if (sig == SIGKILL) {
      raise_fn(9);
      return 0;
    }
    if (sig == SIGSTOP) {
      raise_fn(17);
      return 0;
    }
    if (sig == SIGCONT) {
      raise_fn(19);
      return EnqueueProcess(MakeKillSignal(sig, SI_USER, nullptr));
    }
    return EnqueueProcess(MakeKillSignal(sig, SI_USER, nullptr));
  }
  // Other processes: translate and use the host kill.
  int host_sig = sig == 0 ? 0 : kGuestToHost[sig];
  if (sig != 0 && host_sig == 0) {
    errno = EINVAL;
    return -1;
  }
  using Fn = int (*)(pid_t, int);
  static Fn fn = host::Resolve<Fn>("kill");
  if (fn(pid, host_sig) < 0) return FailWithLastError();
  return 0;
}

int EnqueueProcess(const PendingSignal& pending) { return EnqueueProcessImpl(pending); }

void DeliverPendingSignals() {
  EnsureInitialized();
  g_delivery_deferred = false;
  DrainAsync();
  DeliverPending(Self());
}

bool DeliveryDeferred() { return g_delivery_deferred; }

pid_t LinuxTid() { return Self()->tid; }

std::vector<pid_t> ListLinuxTids() {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::vector<pid_t> tids;
  for (const auto& [thread, state] : g_threads) {
    (void)thread;
    tids.push_back(state->tid);
  }
  return tids;
}

void SignalForkLock() { g_mutex.lock(); }
void SignalForkUnlock() { g_mutex.unlock(); }

// In the child after fork: only the calling thread exists. Its mask and
// the dispositions carry over; pending signals do not (Linux clears the
// child's pending set).
void SignalAfterFork() {
  pthread_t self = pthread_self();
  std::shared_ptr<ThreadState> mine;
  auto it = g_threads.find(self);
  if (it != g_threads.end()) mine = it->second;
  g_threads.clear();
  g_process_pending.clear();
  g_next_tid.store(0);
  if (mine != nullptr) {
    mine->pending.clear();
    mine->tid = AssignLinuxTid();
    g_threads[self] = mine;
    g_self = mine.get();
  } else {
    g_self = nullptr;
  }
}

}  // namespace gesher

extern "C" {

int sigemptyset(sigset_t* set) {
  *set = 0;
  return 0;
}

int sigfillset(sigset_t* set) {
  *set = ~0ULL;
  return 0;
}

int sigaddset(sigset_t* set, int signum) {
  if (signum < 1 || signum > 64) {
    errno = EINVAL;
    return -1;
  }
  *set |= (1ULL << (signum - 1));
  return 0;
}

int sigdelset(sigset_t* set, int signum) {
  if (signum < 1 || signum > 64) {
    errno = EINVAL;
    return -1;
  }
  *set &= ~(1ULL << (signum - 1));
  return 0;
}

int sigismember(const sigset_t* set, int signum) {
  if (signum < 1 || signum > 64) {
    errno = EINVAL;
    return -1;
  }
  return (*set & (1ULL << (signum - 1))) != 0 ? 1 : 0;
}

int gesher_sigaction_raw(int signum, const struct sigaction* act, struct sigaction* oldact) {
  gesher::EnsureInitialized();
  if (signum < 1 || signum > 64 || signum == SIGKILL || signum == SIGSTOP) {
    errno = EINVAL;
    return -1;
  }
  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  if (oldact != nullptr) {
    oldact->sa_handler = gesher::g_actions[signum].handler;
    if (gesher::g_actions[signum].flags & SA_SIGINFO) {
      oldact->sa_sigaction = gesher::g_actions[signum].sigaction_handler;
    }
    oldact->sa_mask = gesher::g_actions[signum].mask;
    oldact->sa_flags = gesher::g_actions[signum].flags;
    oldact->sa_restorer = nullptr;
  }
  if (act != nullptr) {
    gesher::g_actions[signum].handler = act->sa_handler;
    gesher::g_actions[signum].sigaction_handler =
        (act->sa_flags & SA_SIGINFO) ? act->sa_sigaction : nullptr;
    gesher::g_actions[signum].mask = act->sa_mask;
    gesher::g_actions[signum].flags = act->sa_flags;
  }
  return 0;
}

sighandler_t signal(int signum, sighandler_t handler) {
  struct sigaction act {};
  struct sigaction old {};
  act.sa_handler = handler;
  act.sa_flags = SA_RESTART;
  if (gesher_sigaction_raw(signum, &act, &old) < 0) return SIG_ERR;
  return old.sa_handler;
}

int sigaction(int signum, const struct sigaction* act, struct sigaction* oldact) {
  return gesher_sigaction_raw(signum, act, oldact);
}

sighandler_t bsd_signal(int signum, sighandler_t handler) { return signal(signum, handler); }

int gesher_sigprocmask_raw(int how, const sigset_t* set, sigset_t* oldset) {
  gesher::EnsureInitialized();
  gesher::ThreadState* thread = gesher::Self();
  if (oldset != nullptr) *oldset = thread->mask;
  if (set != nullptr) {
    sigset_t unblockable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));
    switch (how) {
      case SIG_BLOCK:
        thread->mask |= (*set & ~unblockable);
        break;
      case SIG_UNBLOCK:
        thread->mask &= ~*set;
        break;
      case SIG_SETMASK:
        thread->mask = (*set & ~unblockable);
        break;
      default:
        errno = EINVAL;
        return -1;
    }
  }
  gesher::DeliverPending(thread);
  return 0;
}

int sigprocmask(int how, const sigset_t* set, sigset_t* oldset) {
  return gesher_sigprocmask_raw(how, set, oldset);
}

int pthread_sigmask(int how, const sigset_t* set, sigset_t* oldset) {
  if (gesher_sigprocmask_raw(how, set, oldset) < 0) return errno;
  return 0;
}

int tgkill(pid_t tgid, pid_t tid, int sig) {
  if (tgid != getpid()) {
    errno = ESRCH;
    return -1;
  }
  return gesher::ThreadKill(tid, sig);
}

int kill(pid_t pid, int sig) { return gesher::ProcessKill(pid, sig); }

int raise(int sig) {
  gesher::ThreadState* thread = gesher::Self();
  if (gesher::EnqueueThread(thread->tid, gesher::MakeKillSignal(sig, SI_USER, nullptr)) < 0) {
    return -1;
  }
  gesher::DeliverPending(thread);
  return 0;
}

int sigqueue(pid_t pid, int sig, const union sigval value) {
  if (pid != getpid() && pid != 0) {
    errno = ESRCH;
    return -1;
  }
  return gesher::EnqueueProcess(gesher::MakeKillSignal(sig, SI_QUEUE, &value));
}

int sigpending(sigset_t* set) {
  gesher::ThreadState* thread = gesher::Self();
  sigset_t result = 0;
  std::lock_guard<std::mutex> lock(gesher::g_mutex);
  for (const auto& pending : thread->pending) result |= (1ULL << (pending.signo - 1));
  for (const auto& pending : gesher::g_process_pending) result |= (1ULL << (pending.signo - 1));
  *set = result;
  return 0;
}

int sigwait(const sigset_t* set, int* sig) {
  siginfo_t info;
  int result = sigwaitinfo(set, &info);
  if (result < 0) return errno;
  *sig = result;
  return 0;
}

int sigwaitinfo(const sigset_t* set, siginfo_t* info) {
  return sigtimedwait(set, info, nullptr);
}

int sigtimedwait(const sigset_t* set, siginfo_t* info, const struct timespec* timeout) {
  gesher::EnsureInitialized();
  gesher::ThreadState* thread = gesher::Self();
  std::unique_lock<std::mutex> lock(gesher::g_mutex);
  auto find = [&]() -> int {
    for (auto it = thread->pending.begin(); it != thread->pending.end(); ++it) {
      if (*set & (1ULL << (it->signo - 1))) {
        if (info != nullptr) *info = it->info;
        int signo = it->signo;
        thread->pending.erase(it);
        return signo;
      }
    }
    for (auto it = gesher::g_process_pending.begin(); it != gesher::g_process_pending.end(); ++it) {
      if (*set & (1ULL << (it->signo - 1))) {
        if (info != nullptr) *info = it->info;
        int signo = it->signo;
        gesher::g_process_pending.erase(it);
        return signo;
      }
    }
    return 0;
  };
  while (true) {
    int signo = find();
    if (signo != 0) return signo;
    if (timeout == nullptr) {
      gesher::g_process_cv.wait(lock);
    } else {
      auto deadline = std::chrono::steady_clock::now() +
                      std::chrono::nanoseconds(timeout->tv_sec * 1000000000LL + timeout->tv_nsec);
      if (gesher::g_process_cv.wait_until(lock, deadline) == std::cv_status::timeout) {
        signo = find();
        if (signo != 0) return signo;
        errno = EAGAIN;
        return -1;
      }
    }
  }
}

int sigsuspend(const sigset_t* mask) {
  gesher::ThreadState* thread = gesher::Self();
  sigset_t saved = thread->mask;
  thread->mask = *mask;
  gesher::DeliverPending(thread);
  {
    std::unique_lock<std::mutex> lock(gesher::g_mutex);
    gesher::g_process_cv.wait(lock, [&] {
      for (const auto& pending : thread->pending) {
        if (!gesher::Blocked(thread, pending.signo)) return true;
      }
      for (const auto& pending : gesher::g_process_pending) {
        if (!gesher::Blocked(thread, pending.signo)) return true;
      }
      return false;
    });
  }
  gesher::DeliverPending(thread);
  thread->mask = saved;
  errno = EINTR;
  return -1;
}

int pause(void) {
  sigset_t mask = gesher::Self()->mask;
  return sigsuspend(&mask);
}

int sigaltstack(const stack_t* ss, stack_t* old_ss) {
  using Fn = int (*)(const stack_t*, stack_t*);
  static Fn fn = gesher::host::Resolve<Fn>("sigaltstack");
  if (fn(ss, old_ss) < 0) return gesher::FailWithLastError();
  return 0;
}

void abort(void) {
  gesher::EnsureInitialized();
  gesher::ThreadState* thread = gesher::Self();
  gesher::EnqueueThread(thread->tid, gesher::MakeKillSignal(SIGABRT, SI_USER, nullptr));
  gesher::DeliverPending(thread);
  gesher::TerminateWithSignal(SIGABRT);
  __builtin_unreachable();
}

}  // extern "C"
