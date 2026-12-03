// gesher bionic shim: ptrace(2) between Gesher processes, Darwin backend
// (docs/decisions/0093-cross-process-ptrace.md).
//
// A tracer and its tracee are separate macOS processes. Memory access is
// mach_vm_read_overwrite / mach_vm_write on the tracee's task port
// (task_for_pid; same-uid Gesher processes), with mach_vm_protect
// (VM_PROT_COPY) for the FOLL_FORCE write. A non-child tracee's exit
// status comes from its SharedState, which the tracee records on exit
// (ptrace_state_darwin). What Linux keeps in
// the kernel for each process (dumpable, uid, Yama's ptracer exception, its
// tracer and whether it is stopped) is in gesher-base's per-process shared
// state (gesher/ptrace_state.h); this file is the tracer's side:
//  - PTRACE_ATTACH / PTRACE_SEIZE check Linux's permissions without
//    CAP_SYS_PTRACE and with Yama's ptrace_scope 1 (the same uid; the tracee
//    is dumpable; the tracer is its ancestor or the one PR_SET_PTRACER
//    allowed, or any with PR_SET_PTRACER_ANY; one tracer per tracee; never
//    the caller itself), then claim the tracee. ATTACH asks the tracee's
//    guard to stop it, as the attach SIGSTOP does: the guard suspends every
//    thread of the tracee at a safe point, and the tracer's wait4 then reports
//    the stop as Linux does (0x137f, WIFSTOPPED with SIGSTOP).
//  - PTRACE_INTERRUPT stops a seized tracee (PTRACE_EVENT_STOP).
//  - PTRACE_PEEKTEXT/PEEKDATA/POKETEXT/POKEDATA read and write the stopped
//    tracee's memory with ReadProcessMemory/WriteProcessMemory. A Gesher
//    process maps loaded code at the addresses the code sees, and the arm64
//    translator's guest addresses are host addresses (docs/arm64.md), so the
//    address a tracer passes is the tracee's address as is. A word that is
//    not mapped fails with EIO, as Linux's ptrace_access_vm. A POKE to a
//    mapped page that is not writable writes anyway, as Linux's FOLL_FORCE
//    does (copy-on-write for a file's pages), and tells the tracee's arm64
//    translator to drop code it translated.
//  - PTRACE_CONT and PTRACE_DETACH resume the tracee (DETACH also releases
//    it); a signal in `data` is then sent to it, except after an event stop.
//    A tracer that exits releases its tracees (kills them first with
//    PTRACE_O_EXITKILL); the tracee's guard watches it.
//  - PTRACE_TRACEME makes the parent the tracer, once.
// The registers of a stopped thread are not provided: an arm64 guest's live
// registers belong to the translator, not to the Windows thread context, so
// GETREGS/GETREGSET/PEEKUSER and the like fail with EIO (an unsupported
// request), as do requests Linux does not have. Signal-, syscall-, exec-,
// fork- and exit-stops are not produced either; options that would ask for
// them fail with EINVAL.
//
// Two entry points: `ptrace`, bionic's libc function (a PEEK returns the
// word), and the system call (a PEEK stores it at `data` and returns 0),
// which raw `syscall` instructions and syscall(2) reach.

#include "../shim_internal.h"

#include <gesher/bionic_shim.h>
#include <gesher/fork.h>
#include <gesher/ptrace_state.h>

#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

// Mach VM access to the tracee (declared locally; no mach headers).
using mach_port_t = uint32_t;
using kern_return_t = int;
using mach_vm_address_t = uint64_t;
using mach_vm_size_t = uint64_t;
using vm_prot_t = int;
extern "C" mach_port_t mach_task_self();
extern "C" kern_return_t task_for_pid(mach_port_t target_tport, int pid, mach_port_t* task);
extern "C" kern_return_t mach_vm_read_overwrite(mach_port_t target_task, mach_vm_address_t address,
                                                mach_vm_size_t size, mach_vm_address_t data,
                                                mach_vm_size_t* out_size);
extern "C" kern_return_t mach_vm_write(mach_port_t target_task, mach_vm_address_t address,
                                       uintptr_t data, uint32_t data_count);
extern "C" kern_return_t mach_vm_protect(mach_port_t target_task, mach_vm_address_t address,
                                         mach_vm_size_t size, int set_maximum, vm_prot_t new_prot);
extern "C" kern_return_t mach_vm_region(mach_port_t target_task, mach_vm_address_t* address,
                                        mach_vm_size_t* size, int flavor, void* info,
                                        uint32_t* info_count, mach_port_t* object_name);
extern "C" kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t name);
constexpr int KERN_SUCCESS = 0;
[[maybe_unused]] constexpr vm_prot_t VM_PROT_READ = 1;  // Mach protection bits; only WRITE|COPY are issued
constexpr vm_prot_t VM_PROT_WRITE = 2;
[[maybe_unused]] constexpr vm_prot_t VM_PROT_EXECUTE = 4;
constexpr vm_prot_t VM_PROT_COPY = 16;
constexpr int VM_REGION_BASIC_INFO_64 = 9;
struct vm_region_basic_info_64 {
  vm_prot_t protection;
  vm_prot_t max_protection;
  uint32_t inheritance;
  uint32_t shared;
  uint32_t reserved;
  uint64_t offset;
  int behavior;
  uint16_t user_wired_count;
};

namespace gesher::bionic {
namespace {

namespace pt = gesher::ptrace;

constexpr int kTraceme = 0, kPeektext = 1, kPeekdata = 2, kPoketext = 4,
              kPokedata = 5, kCont = 7, kKill = 8, kDetach = 17, kAttach = 16,
              kSetoptions = 0x4200, kSeize = 0x4206, kInterrupt = 0x4207;
constexpr int kEIO = 5;
constexpr uint64_t kOptTracesysgood = 1;
constexpr uint64_t kOptExitkill = static_cast<uint64_t>(pt::kOptExitkill);
constexpr uint64_t kSupportedOptions = kOptTracesysgood | kOptExitkill;
constexpr int kStatusAttachStop = 0x137f;  // WIFSTOPPED, WSTOPSIG SIGSTOP
constexpr int kStatusEventStop = 0x80057f;  // SIGTRAP | PTRACE_EVENT_STOP << 8
constexpr int kWnowait = 0x01000000, kWclone = static_cast<int>(0x80000000u),
              kWall = 0x40000000;
constexpr int kMaxSignal = 64;
// How long after a process's creation ATTACH waits for it to publish its
// ptrace state and start its guard (its executable's start-up, before main;
// a loaded machine can take seconds). A process older than that without a
// state is not a Gesher process: EPERM at once.
constexpr uint64_t kStartupWaitMs = 10000;

enum class TraceeState { kRunning, kStopPending, kStopped };

struct Tracee {
  mach_port_t task = 0;  // the tracee's task port (0: not acquired)
  pt::Remote remote;
  TraceeState state = TraceeState::kRunning;
  int64_t requested_epoch = 0;  // the guard's stop count when the stop was asked
  int stop_status = 0;
  bool seized = false;
};

std::mutex g_mutex;
std::map<int, Tracee> g_tracees;  // this process's tracees, by pid
int g_tracees_pid = 0;            // the process they belong to

void Release(Tracee& t) {
  pt::CloseRemote(&t.remote);
  if (t.task != 0) mach_port_deallocate(mach_task_self(), t.task);
  t.task = 0;
}

uint64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool ProcessAlive(int pid) { return kill(pid, 0) == 0 || errno == EPERM; }

mach_port_t TaskForPid(int pid) {
  mach_port_t task = 0;
  if (task_for_pid(mach_task_self(), pid, &task) != KERN_SUCCESS) return 0;
  return task;
}

// The map, emptied in a process cloned from the tracer: Linux's forked child
// traces nothing. A fork empties it in the child at once (PtraceForkChild);
// in a clone made otherwise (none is) its views are unmapped here, and its
// handles, whose inheritance is not known, left alone. Called with g_mutex
// held.
std::map<int, Tracee>& Tracees() {
  const int self = getpid();
  if (g_tracees_pid != self) {
    // A forked child traces nothing; the parent's remotes are closed
    // without touching the tracees' states.
    for (auto& entry : g_tracees) pt::CloseRemote(&entry.second.remote);
    g_tracees.clear();
    g_tracees_pid = self;
  }
  return g_tracees;
}

// --- ancestry (Yama) -----------------------------------------------------------

// The parent of `pid`, while it runs and is older than it; 0 otherwise
// (Linux reparents an orphan to init).
int ParentOf(int pid) {
  // proc_pidinfo(PROC_PIDTBSDINFO): pbi_ppid follows flags/status/xstatus/pid.
  struct BsdInfo {
    uint32_t pbi_flags;
    uint32_t pbi_status;
    uint32_t pbi_xstatus;
    uint32_t pbi_pid;
    uint32_t pbi_ppid;
    uint8_t rest[232];
  };
  using Fn = int (*)(int, int, uint64_t, void*, int);
  static Fn proc_pidinfo = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "proc_pidinfo"));
  if (proc_pidinfo == nullptr) return 0;
  BsdInfo info{};
  if (proc_pidinfo(pid, 3 /* PROC_PIDTBSDINFO */, 0, &info, sizeof(info)) <= 0) return 0;
  const int parent = static_cast<int>(info.pbi_ppid);
  if (parent <= 0) return 0;
  const int64_t parent_start = pt::ProcessStartTime(parent);
  const int64_t start = pt::ProcessStartTime(pid);
  if (parent_start == 0 || start == 0 || parent_start > start) return 0;
  return parent;
}

// Whether `ancestor` is `pid` (when `or_self`) or one of its ancestors.
bool HasAncestor(int pid, int ancestor, bool or_self) {
  if (or_self && pid == ancestor) return true;
  int current = pid;
  for (int depth = 0; depth < 64; ++depth) {
    const int parent = ParentOf(current);
    if (parent == 0) break;
    if (parent == ancestor) return true;
    current = parent;
  }
  return false;
}

// --- requests ------------------------------------------------------------------

int Fail(int error) {
  errno = error;
  return -1;
}

// PTRACE_ATTACH / PTRACE_SEIZE (kernel/ptrace.c, ptrace_attach).
int64_t Attach(int pid, bool seize, uint64_t addr, uint64_t options) {
  if (seize) {
    if (addr != 0) return Fail(kEIO);
    if ((options & ~kSupportedOptions) != 0) return Fail(kEINVAL);
  }
  if (pid <= 0) return Fail(kESRCH);
  const int self = getpid();
  if (!ProcessAlive(pid)) return Fail(kESRCH);
  Tracee t;
  t.task = TaskForPid(pid);
  const int64_t start = pt::ProcessStartTime(pid);
  if (pid != self) {
    // A process that has just started publishes its state and starts its
    // guard during its start-up: wait for them a bounded time. One that
    // publishes no state, or has no guard to stop it, cannot be stopped as
    // Linux stops a tracee.
    const uint64_t deadline = NowMs() + kStartupWaitMs;
    for (;;) {
      if (!ProcessAlive(pid)) {
        Release(t);
        return Fail(kESRCH);
      }
      if (t.remote.state == nullptr) pt::OpenRemote(static_cast<uint32_t>(pid), &t.remote, start);
      if (t.remote.state != nullptr && t.remote.state->guard_tid != 0) break;
      if (NowMs() >= deadline) {
        Release(t);
        return Fail(kEPERM);
      }
      struct timespec ts{0, 5 * 1000000};
      nanosleep(&ts, nullptr);
    }
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  auto& tracees = Tracees();
  if (pid != self && tracees.count(pid) != 0) {
    Release(t);
    return Fail(kEPERM);  // already ours
  }
  pt::SharedState* state = t.remote.state;
  pt::AccessFacts facts = {};
  facts.same_process = pid == self;
  if (!facts.same_process) {
    facts.tracer_uid = static_cast<int>(getuid());
    facts.tracee_uid = static_cast<int>(state->uid);
    facts.tracee_dumpable = static_cast<int>(state->dumpable);
    facts.tracee_ptracer = static_cast<int>(state->ptracer);
    facts.tracer_is_ancestor = HasAncestor(pid, self, false);
    facts.tracer_descends_from_ptracer =
        facts.tracee_ptracer > 0 && HasAncestor(self, facts.tracee_ptracer, true);
  }
  if (int error = pt::MayAttach(facts); error != 0) {
    Release(t);
    return Fail(-error);
  }
  const int64_t me = pt::SelfTracerId();
  auto claim = [&] {
    int64_t expected = 0;
    return __atomic_compare_exchange_n(&state->tracer, &expected, me, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
  };
  if (!claim() && (pt::LiveTracer(state) != 0 || !claim())) {
    Release(t);
    return Fail(kEPERM);
  }
  __atomic_store_n(&state->options, seize ? static_cast<int32_t>(options) : 0, __ATOMIC_RELAXED);
  t.seized = seize;
  if (!seize) {
    t.requested_epoch = state->stop_epoch;
    t.state = TraceeState::kStopPending;
    t.stop_status = kStatusAttachStop;
    __atomic_store_n(&state->want_stop, 1, __ATOMIC_RELAXED);
  }
  pt::Notify(t.remote);
  tracees.emplace(pid, t);
  return 0;
}

// PTRACE_TRACEME: the parent becomes the tracer (it is not stopped by this).
// Linux checks no uid or dumpable flag here (ptrace_traceme only asks the
// security modules, and Yama's scope 1 allows it).
int64_t Traceme() {
  pt::SharedState* state = pt::Self();
  if (state == nullptr) return Fail(kEPERM);
  const int parent = getppid();
  int64_t start = 0;
  if (parent != 1) start = pt::ProcessStartTime(parent);
  const int64_t id = pt::TracerId(static_cast<uint32_t>(parent), start);
  int64_t expected = 0;
  if (pt::LiveTracer(state) != 0 ||
      !__atomic_compare_exchange_n(&state->tracer, &expected, id, false, __ATOMIC_ACQ_REL,
                                   __ATOMIC_RELAXED)) {
    return Fail(kEPERM);
  }
  // The guard watches the parent from now on.
  pt::Remote self_remote;
  if (pt::OpenRemote(static_cast<uint32_t>(getpid()), &self_remote)) {
    pt::Notify(self_remote);
    pt::CloseRemote(&self_remote);
  }
  return 0;
}

// The tracee `pid` of this process (kernel/ptrace.c, ptrace_check_attach):
// ESRCH unless this process traces it and, unless `any_state`, it is stopped.
// A child that called PTRACE_TRACEME naming this very process (its pid and
// creation time) is adopted here. Called with g_mutex.
Tracee* Find(int pid, bool any_state) {
  if (pid <= 0) return nullptr;
  auto& tracees = Tracees();
  auto it = tracees.find(pid);
  const int64_t me = pt::SelfTracerId();
  if (it == tracees.end()) {
    Tracee t;
    t.task = TaskForPid(pid);
    if (!pt::OpenRemote(static_cast<uint32_t>(pid), &t.remote, pt::ProcessStartTime(pid)) ||
        pt::LiveTracer(t.remote.state) != me) {
      Release(t);
      return nullptr;
    }
    it = tracees.emplace(pid, t).first;
    ChildWaitStateChanged();
  }
  Tracee& t = it->second;
  if (t.remote.state->tracer != me) return nullptr;  // released meanwhile
  if (any_state) return &t;
  const bool stopped = t.state != TraceeState::kRunning && t.remote.state->stopped != 0 &&
                       t.remote.state->stop_epoch > t.requested_epoch;
  if (!stopped) return nullptr;
  return &t;
}

// Asks the tracee's guard to resume it (the wait for that is WaitResumed,
// outside g_mutex).
void Resume(Tracee& t) {
  __atomic_store_n(&t.remote.state->want_stop, 0, __ATOMIC_RELAXED);
  pt::Notify(t.remote);
  t.state = TraceeState::kRunning;
}

// Waits until the guard has resumed `pid`, so that a stop asked right after is
// a new one: on the guard's answer, a bounded time.
void WaitResumed(int pid) {
  pt::Remote remote;
  if (!pt::OpenRemote(static_cast<uint32_t>(pid), &remote)) return;
  const uint64_t deadline = NowMs() + 5000;
  while (remote.state->stopped != 0 && NowMs() < deadline) {
    if (!ProcessAlive(pid)) break;
    struct timespec ts{0, 5 * 1000000};
    nanosleep(&ts, nullptr);
  }
  pt::CloseRemote(&remote);
}

// POKE: writes a word as Linux's ptrace_access_vm with FOLL_FORCE does, also
// to a mapped page that is not writable (a breakpoint in code, a patched
// constant): such a page is made writable for the write (copy-on-write for
// a file's or an image's pages, so the file is not changed) and protected
// again. Returns false (EIO) for memory that is not mapped, or that cannot be
// written even so. `*code` is set when the page was not writable: code
// pages are not, for the arm64 translator, which must then retranslate.
bool ForceWrite(mach_port_t task, uint64_t addr, uint64_t data, bool* code) {
  *code = false;
  if (task == 0) return false;
  if (mach_vm_write(task, addr, reinterpret_cast<uintptr_t>(&data), sizeof(data)) ==
      KERN_SUCCESS) {
    return true;
  }
  // Page by page: the word may straddle two pages. VM_PROT_COPY gives the
  // copy-on-write page Linux's FOLL_FORCE produces for a file's pages.
  const uint64_t first = addr & ~uint64_t{0x3fff};
  const uint64_t last = (addr + sizeof(data) - 1) & ~uint64_t{0x3fff};
  struct Page {
    uint64_t base;
    vm_prot_t old;
    bool changed;
  } pages[2] = {{first, 0, false}, {last, 0, false}};
  const int count = first == last ? 1 : 2;
  bool ok = true;
  for (int i = 0; i < count && ok; ++i) {
    mach_vm_address_t region = pages[i].base;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_64 info{};
    uint32_t info_count = sizeof(info) / sizeof(uint32_t);
    mach_port_t object = 0;
    if (mach_vm_region(task, &region, &region_size, VM_REGION_BASIC_INFO_64, &info,
                       &info_count, &object) != KERN_SUCCESS ||
        region > pages[i].base || region + region_size <= pages[i].base) {
      ok = false;
      break;
    }
    pages[i].old = info.protection;
    if (info.protection & VM_PROT_WRITE) continue;
    *code = true;
    if (mach_vm_protect(task, pages[i].base, 0x4000, 0,
                        info.protection | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
      ok = false;
      break;
    }
    pages[i].changed = true;
  }
  if (ok) {
    ok = mach_vm_write(task, addr, reinterpret_cast<uintptr_t>(&data), sizeof(data)) ==
         KERN_SUCCESS;
  }
  for (int i = 0; i < count; ++i) {
    if (!pages[i].changed) continue;
    mach_vm_protect(task, pages[i].base, 0x4000, 0, pages[i].old);
  }
  return ok;
}

int64_t Request(int request, int pid, uint64_t addr, uint64_t data, bool syscall_abi) {
  switch (request) {
    case kTraceme:
      return Traceme();
    case kAttach:
    case kSeize: {
      const int64_t result = Attach(pid, request == kSeize, addr, data);
      if (result == 0) ChildWaitStateChanged();
      return result;
    }
    default:
      break;
  }
  int signal_to_send = 0;
  bool wait_resumed = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    Tracee* t = Find(pid, request == kKill || request == kInterrupt);
    if (t == nullptr) return Fail(kESRCH);
    switch (request) {
      case kPeektext:
      case kPeekdata: {
        // ptrace_access_vm: a tracee that is no longer dumpable is not read.
        if (t->remote.state->dumpable == 0) return Fail(kEIO);
        uint64_t word = 0;
        mach_vm_size_t n = 0;
        if (t->task == 0 ||
            mach_vm_read_overwrite(t->task, addr, sizeof(word),
                                   reinterpret_cast<mach_vm_address_t>(&word), &n) !=
                KERN_SUCCESS ||
            n != sizeof(word)) {
          return Fail(kEIO);
        }
        if (!syscall_abi) return static_cast<int64_t>(word);
        // The kernel stores the word at `data` (put_user: EFAULT).
        std::memcpy(reinterpret_cast<void*>(data), &word, sizeof(word));
        return 0;
      }
      case kPoketext:
      case kPokedata: {
        if (t->remote.state->dumpable == 0) return Fail(kEIO);
        bool code = false;
        if (!ForceWrite(t->task, addr, data, &code)) return Fail(kEIO);
        // The tracee's own cache flush happens when its guard publishes the
        // code write (ptrace_state_darwin); arm64 I-cache is coherent with
        // the D-cache through the published epoch.
        // POKETEXT and POKEDATA are the same on Linux: either may write code.
        // The tracee's translator drops what it translated from the word
        // before it runs on.
        pt::RecordCodeWrite(t->remote, addr, sizeof(data));
        return 0;
      }
      case kCont:
      case kDetach: {
        if (data > static_cast<uint64_t>(kMaxSignal)) return Fail(kEIO);
        // A signal is injected only at a signal-delivery stop (the attach
        // SIGSTOP); at an event stop Linux ignores it.
        signal_to_send = t->stop_status == kStatusEventStop ? 0 : static_cast<int>(data);
        Resume(*t);
        wait_resumed = true;
        if (request == kDetach) {
          __atomic_store_n(&t->remote.state->options, 0, __ATOMIC_RELAXED);
          int64_t me = pt::SelfTracerId();
          __atomic_compare_exchange_n(&t->remote.state->tracer, &me, int64_t{0}, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
          pt::Notify(t->remote);
          Release(*t);
          Tracees().erase(pid);
        }
        break;
      }
      case kInterrupt:
        if (!t->seized) return Fail(kEIO);
        if (t->state == TraceeState::kRunning) {
          t->requested_epoch = t->remote.state->stop_epoch;
          t->state = TraceeState::kStopPending;
          t->stop_status = kStatusEventStop;
          __atomic_store_n(&t->remote.state->want_stop, 1, __ATOMIC_RELAXED);
          pt::Notify(t->remote);
        }
        return 0;
      case kKill:
        signal_to_send = 9;
        break;
      case kSetoptions:
        if ((data & ~kSupportedOptions) != 0) return Fail(kEINVAL);
        __atomic_store_n(&t->remote.state->options, static_cast<int32_t>(data), __ATOMIC_RELAXED);
        return 0;
      default:
        // Registers (GETREGS, GETREGSET, PEEKUSER...), single-stepping,
        // syscall stops, siginfo: not provided (see the top of this file).
        return Fail(kEIO);
    }
  }
  if (wait_resumed) WaitResumed(pid);
  if (signal_to_send != 0) KillOtherProcess(pid, signal_to_send);
  return 0;
}

// bionic's ptrace(): a PEEK returns the word.
int64_t BIONIC_SYSV Ptrace(int request, int pid, uint64_t addr, uint64_t data) {
  return Request(request, pid, addr, data, false);
}

// The system call (and bionic's __ptrace): a PEEK stores the word at `data`.
int64_t BIONIC_SYSV PtraceSyscall(int request, int pid, uint64_t addr, uint64_t data) {
  return Request(request, pid, addr, data, true);
}

// The arm64 translator's view of memory a tracer wrote (ptrace_state.h).
const pt::PublishedCodeWrites* BIONIC_SYSV PtraceCodeWrites() { return pt::CodeWrites(); }
void BIONIC_SYSV PtraceSetHaltHook(pt::HaltHook hook) { pt::SetHaltHook(hook); }

}  // namespace

void PtraceForkChild() {
  // A forked child traces nothing: its copies of the parent's tracees are
  // released, and nothing in their states (the parent's tracing) is
  // touched. g_mutex is the fork's (the fork set).
  for (auto& entry : g_tracees) Release(entry.second);
  g_tracees.clear();
  g_tracees_pid = getpid();
}

int PtraceWaitPoll(int pid, int options, int* status, bool* matched, bool (*is_child)(int)) {
  *matched = false;
  if ((options & kWclone) != 0 && (options & kWall) == 0) return 0;  // tracees are not clones
  std::lock_guard<std::mutex> lock(g_mutex);
  auto& tracees = Tracees();
  for (auto it = tracees.begin(); it != tracees.end(); ++it) {
    if (pid > 0 && it->first != pid) continue;
    Tracee& t = it->second;
    const int got = it->first;
    *matched = true;
    if (!ProcessAlive(got)) {
      // Its exit: the parent's to report when this process is the parent.
      if (is_child != nullptr && is_child(got)) {
        Release(t);
        tracees.erase(it);
        return 0;
      }
      if (status != nullptr) *status = pt::ExitStatus(t.remote);
      if ((options & kWnowait) == 0) {
        Release(t);
        tracees.erase(it);
      }
      return got;
    }
    if (t.state == TraceeState::kStopPending && t.remote.state->stopped != 0 &&
        t.remote.state->stop_epoch > t.requested_epoch) {
      if (status != nullptr) *status = t.stop_status;
      if ((options & kWnowait) == 0) t.state = TraceeState::kStopped;
      return got;
    }
  }
  return 0;
}

void RegisterPtrace(SymbolTable& t) {
  t["ptrace"] = reinterpret_cast<void*>(&Ptrace);
  // The system call's ABI: raw `syscall`/`svc #0` and syscall(2) (x86-64 101,
  // arm64 117). Not a libc name.
  t["__gesher_ptrace_syscall"] = reinterpret_cast<void*>(&PtraceSyscall);
  t["__gesher_ptrace_code_writes"] = reinterpret_cast<void*>(&PtraceCodeWrites);
  t["__gesher_ptrace_set_halt_hook"] = reinterpret_cast<void*>(&PtraceSetHaltHook);
}

}  // namespace gesher::bionic

// fork (gesher/fork.h, ADR 0092): the tracee table in a forked child (which
// empties it: a forked child traces nothing, Tracees()).
GESHER_FORK_LOCK(gesher::kForkOrderProcess, std::mutex, gesher::bionic::g_mutex);
