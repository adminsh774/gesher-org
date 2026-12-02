// gesher-base: the per-process ptrace state and the tracee's stop guard
// (include/gesher/ptrace_state.h, docs/decisions/0093-cross-process-ptrace.md).
// The design matches ptrace_state.cc; the section is a named shared-memory
// segment and the request/done events are named semaphores. The guard stops
// the process by suspending every other thread (thread_suspend). A thread
// suspended while holding one of Gesher's process-shared mutexes blocks its
// waiters until the resume, as a stopped Linux thread blocks futex waiters;
// the waits that matter here are timed (revocation) or robust.
#include <gesher/ptrace_state.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "../internal.h"
#include "host_libc.h"

// Mach thread control, resolved at runtime (no mach headers in the check
// build; the declarations are the stable Mach ABI).
extern "C" {
using mach_port_t = uint32_t;
using kern_return_t = int;
mach_port_t mach_task_self();
kern_return_t task_threads(mach_port_t task, mach_port_t** threads, uint32_t* count);
kern_return_t thread_suspend(mach_port_t thread);
kern_return_t thread_resume(mach_port_t thread);
kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t name);
kern_return_t vm_deallocate(mach_port_t task, uintptr_t address, uintptr_t size);
mach_port_t pthread_mach_thread_np(pthread_t thread);
}

namespace gesher::ptrace {
namespace {

std::string SectionName(pid_t pid) { return "/gesher-ptrace-" + std::to_string(pid); }
std::string RequestName(pid_t pid) { return "/gesher-ptrace-req-" + std::to_string(pid); }
std::string DoneName(pid_t pid) { return "/gesher-ptrace-done-" + std::to_string(pid); }

std::mutex g_lock;
pid_t g_pid = 0;
SharedState* g_state = nullptr;
int g_section = -1;
sem_t* g_request = nullptr;
sem_t* g_done = nullptr;
std::atomic<bool> g_guard_running{false};
volatile int64_t g_self_tracer_id = 0;
int32_t g_fork_dumpable = -1;
PublishedCodeWrites g_code_writes = {};
volatile HaltHook g_halt_hook = nullptr;
pthread_t g_guard_thread{};

int64_t StartTimeOf(pid_t pid) {
  // kinfo_proc via sysctl(KERN_PROC_PID); p_starttime at offset 0.
  int mib[4] = {1 /* CTL_KERN */, 14 /* KERN_PROC */, 1 /* KERN_PROC_PID */, pid};
  unsigned char buffer[648];  // sizeof(kinfo_proc)
  size_t length = sizeof(buffer);
  using SysctlFn = int (*)(const int*, unsigned int, void*, size_t*, const void*, size_t);
  static SysctlFn sysctl_fn = host::Resolve<SysctlFn>("sysctl");
  if (sysctl_fn(mib, 4, buffer, &length, nullptr, 0) < 0 || length < 16) return 0;
  int64_t sec;
  int32_t usec;
  std::memcpy(&sec, buffer, 8);
  std::memcpy(&usec, buffer + 8, 4);
  return sec * 1000000LL + usec;
}

bool ProcessAlive(pid_t pid) {
  using KillFn = int (*)(pid_t, int);
  static KillFn kill_fn = host::Resolve<KillFn>("kill");
  if (kill_fn(pid, 0) == 0) return true;
  return errno == EPERM;
}

void Post(sem_t* sem) {
  if (sem != nullptr) sem_post(sem);
}

// Darwin has no sem_timedwait; poll sem_trywait until the CLOCK_REALTIME
// deadline (the guard thread's wait is a 100 ms tick, so the poll is fine).
void SemTimedWait(sem_t* sem, const struct timespec* deadline) {
  for (;;) {
    if (sem_trywait(sem) == 0) return;
    if (errno != EAGAIN) return;
    struct timespec now {};
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) return;
    if (now.tv_sec > deadline->tv_sec ||
        (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec)) {
      return;
    }
    struct timespec pause {0, 1000000};  // 1 ms
    nanosleep(&pause, nullptr);
  }
}

bool SuspendOthers() {
  mach_port_t task = mach_task_self();
  mach_port_t* threads = nullptr;
  uint32_t count = 0;
  if (task_threads(task, &threads, &count) != 0) return false;
  mach_port_t self = pthread_mach_thread_np(pthread_self());
  bool ok = true;
  for (uint32_t i = 0; i < count; ++i) {
    if (threads[i] == self) continue;
    if (thread_suspend(threads[i]) != 0) ok = false;
  }
  for (uint32_t i = 0; i < count; ++i) mach_port_deallocate(task, threads[i]);
  vm_deallocate(task, reinterpret_cast<uintptr_t>(threads), count * sizeof(mach_port_t));
  return ok;
}

void ResumeOthers() {
  mach_port_t task = mach_task_self();
  mach_port_t* threads = nullptr;
  uint32_t count = 0;
  if (task_threads(task, &threads, &count) != 0) return;
  mach_port_t self = pthread_mach_thread_np(pthread_self());
  for (uint32_t i = 0; i < count; ++i) {
    if (threads[i] == self) continue;
    thread_resume(threads[i]);
  }
  for (uint32_t i = 0; i < count; ++i) mach_port_deallocate(task, threads[i]);
  vm_deallocate(task, reinterpret_cast<uintptr_t>(threads), count * sizeof(mach_port_t));
}

void PublishCodeWrites() {
  if (g_state == nullptr) return;
  int64_t epoch = g_state->code_epoch;
  if (epoch == g_code_writes.epoch) return;
  for (int i = 0; i < kCodeWrites; ++i) {
    g_code_writes.writes[i].epoch = g_state->code_writes[i].epoch;
    g_code_writes.writes[i].address = g_state->code_writes[i].address;
    g_code_writes.writes[i].size = g_state->code_writes[i].size;
  }
  g_code_writes.epoch = epoch;
}

void* GuardMain(void*) {
  g_guard_running.store(true, std::memory_order_release);
  if (g_state != nullptr) {
    g_state->guard_tid = static_cast<int32_t>(LinuxTid());
  }
  while (true) {
    // Wait for a request; the tracer posts after changing want_stop/tracer.
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    timeout.tv_nsec += 100 * 1000 * 1000;
    if (timeout.tv_nsec >= 1000000000L) {
      timeout.tv_sec += 1;
      timeout.tv_nsec -= 1000000000L;
    }
    if (g_request != nullptr) SemTimedWait(g_request, &timeout);
    if (g_state == nullptr) continue;
    // Tracer death releases the process (or kills it under EXITKILL).
    int64_t tracer = LiveTracer(g_state);
    if (g_state->want_stop != 0 && tracer != 0) {
      // Interrupt parked waits: their owners release their mutex after the
      // resume and wait out the stop (ParkedScope).
      for (int i = 0; i < kParkedSlots; ++i) {
        if (g_state->parked[i].taken != 0) g_state->parked[i].restart = 1;
      }
      if (SuspendOthers()) {
        g_state->stopped = 1;
        __sync_add_and_fetch(&g_state->stop_epoch, 1);
        Post(g_done);
        // While stopped, watch for resume or tracer death.
        while (g_state->want_stop != 0 && LiveTracer(g_state) != 0) {
          struct timespec pause_ts{0, 20 * 1000 * 1000};
          nanosleep(&pause_ts, nullptr);
          // Threads the system started meanwhile join the stop.
          SuspendOthers();
        }
        PublishCodeWrites();
        HaltHook hook = g_halt_hook;
        if (hook != nullptr) hook();
        bool kill_self = (g_state->options & kOptExitkill) != 0 && LiveTracer(g_state) == 0 &&
                         g_state->tracer == 0;
        g_state->stopped = 0;
        ResumeOthers();
        Post(g_done);
        if (kill_self) {
          using KillFn = int (*)(pid_t, int);
          static KillFn kill_fn = host::Resolve<KillFn>("kill");
          kill_fn(getpid(), SIGKILL);
        }
      }
    }
  }
  return nullptr;
}

void CreateLocked() {
  pid_t pid = getpid();
  if (g_state != nullptr && g_pid == pid) return;
  // A cloned process: forget the parent's mappings.
  g_state = nullptr;
  g_section = -1;
  g_request = nullptr;
  g_done = nullptr;
  g_self_tracer_id = 0;
  std::string section = SectionName(pid);
  using ShmOpenFn = int (*)(const char*, int, mode_t);
  static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
  using ShmUnlinkFn = int (*)(const char*);
  static ShmUnlinkFn shm_unlink_fn = host::Resolve<ShmUnlinkFn>("shm_unlink");
  int fd = shm_open_fn(section.c_str(), O_RDWR | O_CREAT, 0600);
  if (fd < 0) return;
  if (ftruncate(fd, sizeof(SharedState)) < 0) {
    host::close()(fd);
    return;
  }
  void* memory = mmap(nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (memory == MAP_FAILED) {
    host::close()(fd);
    return;
  }
  auto* state = static_cast<SharedState*>(memory);
  if (state->version != kStateVersion || state->pid != pid) {
    std::memset(state, 0, sizeof(*state));
    state->pid = pid;
    state->dumpable = g_fork_dumpable >= 0 ? g_fork_dumpable : 1;
    state->uid = static_cast<int32_t>(getuid());
    state->start = StartTimeOf(pid);
    state->version = kStateVersion;
  }
  g_section = fd;
  g_state = state;
  g_pid = pid;
  g_request = sem_open(RequestName(pid).c_str(), O_CREAT, 0600, 0);
  if (g_request == SEM_FAILED) g_request = nullptr;
  g_done = sem_open(DoneName(pid).c_str(), O_CREAT, 0600, 0);
  if (g_done == SEM_FAILED) g_done = nullptr;
  if (!g_guard_running.load(std::memory_order_acquire)) {
    using CreateFn = int (*)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    static CreateFn create_fn = host::Resolve<CreateFn>("pthread_create");
    if (create_fn(&g_guard_thread, nullptr, GuardMain, nullptr) == 0) {
      pthread_detach(g_guard_thread);
    }
  }
  (void)shm_unlink_fn;
}

}  // namespace

int64_t SelfTracerId() {
  if (g_self_tracer_id != 0) return g_self_tracer_id;
  pid_t pid = getpid();
  int64_t start = StartTimeOf(pid);
  g_self_tracer_id = TracerId(static_cast<uint32_t>(pid), start);
  return g_self_tracer_id;
}

SharedState* Self() {
  std::lock_guard<std::mutex> lock(g_lock);
  CreateLocked();
  return g_state;
}

bool GuardRunning() { return g_guard_running.load(std::memory_order_acquire); }

int GetDumpable() {
  SharedState* state = Self();
  if (state == nullptr) return -EIO;
  return state->dumpable;
}

int SetDumpable(uint64_t value) {
  if (value > 1) return -EINVAL;
  SharedState* state = Self();
  if (state == nullptr) return -EIO;
  state->dumpable = static_cast<int32_t>(value);
  return 0;
}

int SetPtracer(uint64_t value) {
  SharedState* state = Self();
  if (state == nullptr) return -EIO;
  if (value == ~0ULL) {
    state->ptracer = -1;
    return 0;
  }
  if (value == 0) {
    state->ptracer = 0;
    return 0;
  }
  if (value > INT32_MAX || !ProcessAlive(static_cast<pid_t>(value))) return -EINVAL;
  state->ptracer = static_cast<int32_t>(value);
  return 0;
}

int TracerPid() {
  SharedState* state = Self();
  if (state == nullptr) return 0;
  int64_t tracer = LiveTracer(state);
  return tracer == 0 ? 0 : static_cast<int>(TracerIdPid(tracer));
}

int64_t ProcessStartTime(HANDLE process) {
  return StartTimeOf(static_cast<pid_t>(process));
}

bool TracerAlive(int64_t id) {
  if (id == 0) return false;
  pid_t pid = static_cast<pid_t>(TracerIdPid(id));
  if (!ProcessAlive(pid)) return false;
  int64_t start = StartTimeOf(pid);
  if (start == 0) return true;
  return static_cast<uint32_t>(start) == static_cast<uint32_t>(id >> 32);
}

int64_t LiveTracer(SharedState* state) {
  if (state == nullptr) return 0;
  int64_t tracer = state->tracer;
  if (tracer == 0) return 0;
  if (TracerAlive(tracer)) return tracer;
  __sync_bool_compare_and_swap(&state->tracer, tracer, 0);
  return 0;
}

int MayAttach(const AccessFacts& facts) {
  if (facts.same_process) return -EPERM;
  if (facts.tracer_uid == facts.tracee_uid && facts.tracee_dumpable != 0) {
    if (facts.tracee_ptracer == -1) return 0;
    if (facts.tracer_is_ancestor) return 0;
    if (facts.tracer_descends_from_ptracer) return 0;
    if (facts.tracee_ptracer == 0) {
      // Yama scope 1: only ancestors (handled above) without an exception.
      return -EPERM;
    }
    return -EPERM;
  }
  return -EPERM;
}

const PublishedCodeWrites* CodeWrites() { return &g_code_writes; }

void SetHaltHook(HaltHook hook) { g_halt_hook = hook; }

ParkedScope::ParkedScope() {
  SharedState* state = Self();
  if (state == nullptr) return;
  int32_t tid = static_cast<int32_t>(LinuxTid());
  for (int i = 0; i < kParkedSlots; ++i) {
    if (__sync_bool_compare_and_swap(&state->parked[i].taken, 0, 1)) {
      state->parked[i].tid = tid;
      state->parked[i].restart = 0;
      state->parked[i].file = -1;
      state->parked[i].overlapped = 0;
      slot_ = &state->parked[i];
      return;
    }
  }
}

ParkedScope::~ParkedScope() {
  if (slot_ != nullptr) {
    slot_->tid = 0;
    slot_->restart = 0;
    slot_->file = -1;
    __sync_bool_compare_and_swap(&slot_->taken, 1, 0);
  }
}

void ParkedScope::SetIo(HANDLE file, OVERLAPPED* overlapped) {
  if (slot_ == nullptr) return;
  slot_->file = file;
  slot_->overlapped = reinterpret_cast<int64_t>(overlapped);
}

void WaitWhileStopping() {
  SharedState* state = Self();
  if (state == nullptr) return;
  while (state->want_stop != 0 && LiveTracer(state) != 0) {
    struct timespec pause_ts{0, 5 * 1000 * 1000};
    nanosleep(&pause_ts, nullptr);
  }
}

bool OpenRemote(DWORD pid, Remote* out, int64_t start) {
  *out = Remote();
  using ShmOpenFn = int (*)(const char*, int, mode_t);
  static ShmOpenFn shm_open_fn = host::Resolve<ShmOpenFn>("shm_open");
  int fd = shm_open_fn(SectionName(static_cast<pid_t>(pid)).c_str(), O_RDWR, 0600);
  if (fd < 0) return false;
  void* memory = mmap(nullptr, sizeof(SharedState), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (memory == MAP_FAILED) {
    host::close()(fd);
    return false;
  }
  auto* state = static_cast<SharedState*>(memory);
  if (state->version != kStateVersion || state->pid != static_cast<int32_t>(pid)) {
    munmap(memory, sizeof(SharedState));
    host::close()(fd);
    return false;
  }
  if (start != 0 && state->start != start) {
    munmap(memory, sizeof(SharedState));
    host::close()(fd);
    return false;
  }
  out->section = fd;
  out->state = state;
  sem_t* request = sem_open(RequestName(static_cast<pid_t>(pid)).c_str(), 0);
  out->request = request == SEM_FAILED ? nullptr : request;
  sem_t* done = sem_open(DoneName(static_cast<pid_t>(pid)).c_str(), 0);
  out->done = done == SEM_FAILED ? nullptr : done;
  return true;
}

void CloseRemote(Remote* remote) {
  if (remote->state != nullptr) munmap(remote->state, sizeof(SharedState));
  if (remote->section >= 0) host::close()(remote->section);
  if (remote->request != nullptr) sem_close(static_cast<sem_t*>(remote->request));
  if (remote->done != nullptr) sem_close(static_cast<sem_t*>(remote->done));
  *remote = Remote();
}

void Notify(const Remote& remote) {
  if (remote.request != nullptr) sem_post(static_cast<sem_t*>(remote.request));
}

void RecordCodeWrite(const Remote& remote, uint64_t address, uint64_t size) {
  if (remote.state == nullptr) return;
  int64_t epoch = __sync_add_and_fetch(&remote.state->code_epoch, 1);
  CodeWrite& slot = remote.state->code_writes[(epoch - 1) % kCodeWrites];
  slot.address = static_cast<int64_t>(address);
  slot.size = static_cast<int64_t>(size);
  slot.epoch = epoch;
}

void PtraceForkLock() { g_lock.lock(); }
void PtraceForkUnlock() {
  // The child keeps the dumpable flag (CreateLocked reads it).
  if (g_state != nullptr) g_fork_dumpable = g_state->dumpable;
  g_lock.unlock();
}

void RecordExit(int status) {
  SharedState* state = Self();
  if (state == nullptr) return;
  __atomic_store_n(&state->exit_status, status, __ATOMIC_RELAXED);
  __atomic_store_n(&state->exited, 1, __ATOMIC_RELEASE);
}

int ExitStatus(const Remote& remote) {
  if (remote.state == nullptr) return 0;
  if (__atomic_load_n(&remote.state->exited, __ATOMIC_ACQUIRE) == 0) return 0;
  return __atomic_load_n(&remote.state->exit_status, __ATOMIC_RELAXED);
}

}  // namespace gesher::ptrace
