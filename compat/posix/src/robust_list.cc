// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// set_robust_list(2)/get_robust_list(2) and the walk of the robust lists when
// a thread or process ends (Linux kernel/futex/core.c, exit_robust_list).
//
// A thread registers the head of a list of the lock words it owns; userspace
// alone maintains the list. Linux walks it as the thread exits, and so does
// Gesher, from the exit paths (gesher/robust_futex.h): each word the thread
// still owns becomes FUTEX_OWNER_DIED and a waiter learns of it
// (syscall.cc, gesher::futex::HandleDeath). The registry belongs to the
// executable, whichever module makes the system call.
//
// Exiting threads are stopped first. A process ending on one of its own exit
// paths asks its robust walker thread, which suspends every other thread of
// the process but the caller and then walks every list, and waits for it
// (bounded); Gesher's kill(2) of another process asks that process's walker
// the same way through two named events before terminating it. The walker
// exists only in a process that registered a list. Its events are named by
// the process ID and creation time, are created only if new, and grant access
// to the user alone.
//
// A walk implies the process's death, as on Linux, where only an ending
// thread or process walks: the walker stops the other threads for good and
// walks once, and a watchdog ends the process if no one else has a little
// after the requester's bounded wait: with the status the ending thread asked
// for, or as SIGKILL would when another process asked.

#include "futex_internal.h"

#include <errno.h>
#include <gesher/fork.h>
#include <gesher/robust_futex.h>
#include <gesher/tid.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wchar.h>
#include <windows.h>
#include <sddl.h>
#include <tlhelp32.h>

static_assert(sizeof(robust_list_head) == 24, "Linux's LP64 struct robust_list_head");

namespace {

struct RobustThread {
  DWORD win_tid;
  int32_t tid;
  uintptr_t head;
};

SRWLOCK g_lock = SRWLOCK_INIT;
RobustThread* g_threads = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;
// The walker: `g_request` starts a walk of every list with the other threads
// suspended (all but the requesting thread, or all when another process
// asks), and `g_done` reports it finished. Only the walker thread suspends
// threads and it never resumes them, so it keeps no table of them.
HANDLE g_request = nullptr;
HANDLE g_done = nullptr;
DWORD g_walker_pid = 0;
// A thread of this process ending it: its Windows thread ID (high half) and
// the exit status it ends the process with (low half), written together so
// that two ending threads cannot mix theirs. Zero when another process asks.
volatile LONG64 g_requester = 0;
// The watchdog ends the process if it is still alive `kTerminateAfterMs`
// after a walk began: the requester's bounded wait has passed and it has not
// ended the process (a request from something other than an ending exit or a
// kill, or an exit blocked on a lock a suspended thread holds). `g_started`
// tells it a walk began; `g_end_status` is the status it ends the process
// with, the requesting thread's or SIGKILL's, taken before any thread was
// suspended. `g_walker_failed` tells it no walk will come.
HANDLE g_started = nullptr;
volatile DWORD g_watchdog = 0;
volatile DWORD g_end_status = 128 + SIGKILL;
volatile LONG g_walker_failed = 0;
volatile LONG g_atexit = 0;
volatile LONG g_process_walked = 0;

// The bounded wait for a walk with the other threads stopped.
constexpr DWORD kStoppedWalkMs = 2000;
// Past that wait, with a margin for the requester to terminate the process
// itself (with its own status) on a loaded machine.
constexpr DWORD kTerminateAfterMs = 5000;
static_assert(kTerminateAfterMs > kStoppedWalkMs, "the requester ends the process first");

void WalkerName(DWORD pid, uint64_t created, wchar_t kind, wchar_t (&out)[80]) {
  swprintf(out, 80, L"Local\\Gesher.Robust.v2.%lu.%016llx.%lc", static_cast<unsigned long>(pid),
           static_cast<unsigned long long>(created), kind);
}

uint64_t CreationTime(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

// Inaccessible list memory ends the walk, as a faulting read ends Linux's.
bool ReadWord(uintptr_t address, uint64_t* value) {
  SIZE_T read = 0;
  return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), value,
                           sizeof(*value), &read) && read == sizeof(*value);
}

void Walk(uintptr_t head, int32_t tid) {
  if (head == 0 || tid <= 0) return;
  uint64_t first, offset, pending_raw;
  if (!ReadWord(head, &first) || !ReadWord(head + 8, &offset) || !ReadWord(head + 16, &pending_raw))
    return;
  const auto word = [offset](uintptr_t entry) {
    return reinterpret_cast<volatile int*>(entry + static_cast<uintptr_t>(offset));
  };
  // The low bit of each list pointer marks a PI futex.
  uintptr_t entry = static_cast<uintptr_t>(first & ~uint64_t{1});
  bool pi = (first & 1) != 0;
  const uintptr_t pending = static_cast<uintptr_t>(pending_raw & ~uint64_t{1});
  const bool pending_pi = (pending_raw & 1) != 0;
  for (unsigned limit = ROBUST_LIST_LIMIT; entry != head;) {
    // Read the next entry before the word changes hands.
    uint64_t next = 0;
    const bool more = ReadWord(entry, &next);
    // A pending operation can already be on the list: handle it once.
    if (entry != pending) gesher::futex::HandleDeath(word(entry), tid, pi, false);
    if (!more) return;
    entry = static_cast<uintptr_t>(next & ~uint64_t{1});
    pi = (next & 1) != 0;
    if (--limit == 0) break;  // a circular or excessive list
  }
  if (pending != 0) gesher::futex::HandleDeath(word(pending), tid, pending_pi, true);
}

size_t Registered() { return __atomic_load_n(&g_count, __ATOMIC_ACQUIRE); }

void WalkAll() {
  AcquireSRWLockShared(&g_lock);
  for (size_t i = 0; i < g_count; ++i) Walk(g_threads[i].head, g_threads[i].tid);
  ReleaseSRWLockShared(&g_lock);
}

// Every thread of the process but this one, `spare` and the watchdog, for
// good: the process ends after the walk.
void SuspendOtherThreads(DWORD spare) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return;
  const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
    if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self ||
        entry.th32ThreadID == spare || entry.th32ThreadID == g_watchdog) continue;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
    if (thread == nullptr) continue;
    SuspendThread(thread);
    CloseHandle(thread);
  }
  CloseHandle(snapshot);
}

// A walk has handed on the locks of threads that will not run again: the
// process ends. The requester normally ends it first; if it is still alive
// after the bound, it ends here (its other threads, and a walk or an exit
// step blocked on a lock one of them holds, never go on).
DWORD WINAPI Watchdog(void* started) {
  if (WaitForSingleObject(started, INFINITE) != WAIT_OBJECT_0) return 0;
  if (g_walker_failed != 0) {
    // No walker: nothing will signal the event again.
    CloseHandle(started);
    return 0;
  }
  Sleep(kTerminateAfterMs);
  TerminateProcess(GetCurrentProcess(), g_end_status);
  return 0;
}

// The walker thread. Like the kernel, it walks only once the threads whose
// lists it walks cannot change them or keep using the locks: a lock handed
// to a waiter in another process is no longer in use here. A suspended
// thread can hold a lock the walk needs (the heap, a futex queue); the
// requester's bounded wait covers that, and the requester then terminates
// the process without walking itself (or the watchdog does). It walks once:
// a request during or after the walk (another exit path, a kill) finds the
// locks already handed on and is answered when the walk is done.
DWORD WINAPI Walker(void*) {
  if (WaitForSingleObject(g_request, INFINITE) != WAIT_OBJECT_0) return 0;
  const uint64_t requester = static_cast<uint64_t>(InterlockedCompareExchange64(&g_requester, 0, 0));
  const DWORD spare = static_cast<DWORD>(requester >> 32);
  // Taken while every thread still runs.
  g_end_status = spare != 0 ? static_cast<DWORD>(requester) : gesher::SignalExitCode(SIGKILL);
  SuspendOtherThreads(spare);
  SetEvent(g_started);
  WalkAll();
  InterlockedExchange(&g_process_walked, 1);
  for (;;) {
    SetEvent(g_done);
    if (WaitForSingleObject(g_request, INFINITE) != WAIT_OBJECT_0) return 0;
  }
}

// Events only this user can open, created new or not at all: a squatted name
// leaves the process without a walker rather than with someone else's.
HANDLE NewEvent(const wchar_t* name, BOOL manual, SECURITY_ATTRIBUTES* security) {
  HANDLE event = CreateEventW(security, manual, FALSE, name);
  if (event != nullptr && GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(event);
    return nullptr;
  }
  return event;
}

bool UserOnly(SECURITY_ATTRIBUTES* security) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  alignas(8) unsigned char buffer[256];
  DWORD size = 0;
  wchar_t* sid = nullptr;
  bool made = false;
  if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size) &&
      ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, &sid)) {
    wchar_t sddl[200];
    swprintf(sddl, 200, L"D:P(A;;GA;;;%ls)", sid);
    made = ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl, SDDL_REVISION_1, &security->lpSecurityDescriptor, nullptr) != FALSE;
    LocalFree(sid);
  }
  CloseHandle(token);
  security->nLength = sizeof(*security);
  security->bInheritHandle = FALSE;
  return made;
}

// Caller holds g_lock exclusively. Without a walker the lists are walked
// with the other threads running (see ProcessExit) and another process's
// kill cannot have them walked; the registration itself still holds.
void StartWalkerLocked() {
  const DWORD pid = GetCurrentProcessId();
  if (g_walker_pid == pid) return;
  g_walker_pid = pid;  // one attempt per process
  SECURITY_ATTRIBUTES security{};
  if (!UserOnly(&security)) return;
  const uint64_t created = CreationTime(GetCurrentProcess());
  wchar_t request_name[80], done_name[80];
  WalkerName(pid, created, L'r', request_name);
  WalkerName(pid, created, L'd', done_name);
  HANDLE request = NewEvent(request_name, FALSE, &security);
  HANDLE done = request != nullptr ? NewEvent(done_name, TRUE, &security) : nullptr;
  LocalFree(security.lpSecurityDescriptor);
  if (done == nullptr) {
    if (request != nullptr) CloseHandle(request);
    return;
  }
  HANDLE started = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (started == nullptr) {
    CloseHandle(request);
    CloseHandle(done);
    return;
  }
  g_started = started;
  DWORD watchdog_id = 0;
  HANDLE watchdog = CreateThread(nullptr, 64 * 1024, Watchdog, started,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, &watchdog_id);
  if (watchdog == nullptr) {
    g_started = nullptr;
    CloseHandle(started);
    CloseHandle(request);
    CloseHandle(done);
    return;
  }
  g_watchdog = watchdog_id;
  CloseHandle(watchdog);
  // The walk's deepest path (a shared PI hand-off) needs more than a little
  // stack.
  g_request = request;
  g_done = done;
  HANDLE thread = CreateThread(nullptr, 1024 * 1024, Walker, nullptr,
                               STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
  if (thread == nullptr) {
    g_request = g_done = g_started = nullptr;
    CloseHandle(request);
    CloseHandle(done);
    // The watchdog closes `started` and ends.
    InterlockedExchange(&g_walker_failed, 1);
    SetEvent(started);
    return;
  }
  CloseHandle(thread);
}

// This process ends now with `status` (the caller terminates it next): the
// walker stops every other thread and walks. If it does not finish in time, a
// suspended thread holds a lock the walk needs and the caller could block on
// it too: it ends the process with the rest unwalked. If the caller's own
// ending blocks after the walk, the watchdog ends the process with `status`.
// Without a walker the caller walks with the other threads running.
void ProcessExit(DWORD status) {
  if (Registered() == 0) return;
  if (g_request != nullptr && g_walker_pid == GetCurrentProcessId()) {
    InterlockedExchange64(&g_requester,
                          static_cast<LONG64>((static_cast<uint64_t>(GetCurrentThreadId()) << 32) | status));
    ResetEvent(g_done);
    SetEvent(g_request);
    WaitForSingleObject(g_done, kStoppedWalkMs);
    return;
  }
  WalkAll();
  InterlockedExchange(&g_process_walked, 1);
}

// exit(): later exit handlers and destructors may still need the other
// threads, so they keep running; a lock one of them takes after this walk
// is not released.
void AtExit() {
  if (g_process_walked == 0 && Registered() != 0) WalkAll();
}

long SetRobustList(uintptr_t head, size_t length) {
  if (length != sizeof(robust_list_head)) return errno = EINVAL, -1;
  const DWORD win_tid = GetCurrentThreadId();
  const int32_t tid = static_cast<int32_t>(gettid());
  AcquireSRWLockExclusive(&g_lock);
  size_t i = 0;
  while (i < g_count && g_threads[i].win_tid != win_tid) ++i;
  if (i == g_count) {
    if (g_count == g_capacity) {
      const size_t capacity = g_capacity != 0 ? g_capacity * 2 : 16;
      auto* grown = static_cast<RobustThread*>(
          g_threads == nullptr ? HeapAlloc(GetProcessHeap(), 0, capacity * sizeof(RobustThread))
                               : HeapReAlloc(GetProcessHeap(), 0, g_threads,
                                             capacity * sizeof(RobustThread)));
      if (grown == nullptr) {
        ReleaseSRWLockExclusive(&g_lock);
        return errno = ENOMEM, -1;
      }
      g_threads = grown;
      g_capacity = capacity;
    }
    g_threads[i] = {win_tid, tid, head};
    __atomic_store_n(&g_count, g_count + 1, __ATOMIC_RELEASE);
  } else {
    g_threads[i] = {win_tid, tid, head};
  }
  StartWalkerLocked();
  ReleaseSRWLockExclusive(&g_lock);
  if (InterlockedExchange(&g_atexit, 1) == 0) atexit(&AtExit);
  return 0;
}

bool WriteOut(uintptr_t address, const void* value, size_t size) {
  SIZE_T written = 0;
  return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(address), value, size,
                            &written) && written == size;
}

long GetRobustList(int pid, uintptr_t head_out, uintptr_t length_out) {
  const DWORD win_tid = pid == 0 ? GetCurrentThreadId() : gesher::WinTidFromLinuxTid(pid);
  if (pid < 0 || win_tid == 0) return errno = ESRCH, -1;
  uint64_t head = 0;
  bool found = false;
  AcquireSRWLockShared(&g_lock);
  for (size_t i = 0; i < g_count; ++i) {
    if (g_threads[i].win_tid == win_tid) {
      head = g_threads[i].head;
      found = true;
      break;
    }
  }
  ReleaseSRWLockShared(&g_lock);
  if (!found && pid != 0) {
    // A thread of this process with no list reports none. Another process's
    // thread exists but its list is not readable here (Linux: EPERM without
    // ptrace access).
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, win_tid);
    if (thread != nullptr) {
      const DWORD owner = GetProcessIdOfThread(thread);
      CloseHandle(thread);
      if (owner != GetCurrentProcessId()) return errno = EPERM, -1;
    } else {
      HANDLE process = win_tid == static_cast<DWORD>(pid)
                           ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win_tid)
                           : nullptr;
      if (process == nullptr) return errno = ESRCH, -1;
      const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
      CloseHandle(process);
      return errno = alive ? EPERM : ESRCH, -1;
    }
  }
  const uint64_t length = sizeof(robust_list_head);
  if (!WriteOut(head_out, &head, sizeof(head)) || !WriteOut(length_out, &length, sizeof(length)))
    return errno = EFAULT, -1;
  return 0;
}

bool RobustTryLock(void*) { return TryAcquireSRWLockExclusive(&g_lock) != FALSE; }
void RobustUnlock(void*) { ReleaseSRWLockExclusive(&g_lock); }
// A forked child has no robust list (Linux's copy_process): its parent's
// threads are not its own. It publishes its own marker when it registers.
void RobustChild(void*) {
  g_count = 0;
  for (HANDLE event : {g_request, g_done, g_started}) {
    if (event != nullptr && gesher::InheritedAtFork(event)) CloseHandle(event);
  }
  // The parent's walker and watchdog threads are not the child's.
  g_request = g_done = g_started = nullptr;
  g_watchdog = 0;
  g_walker_pid = 0;
  g_requester = 0;
  g_walker_failed = 0;
  g_process_walked = 0;
  InitializeSRWLock(&g_lock);
}
const gesher::ForkLockOps kRobustOps = {&RobustTryLock, &RobustUnlock, &RobustChild};
const gesher::ForkLockRegistration g_fork_robust_lists(
    gesher::kForkOrderLeaf, "robust futex lists", []() -> void* { return &g_lock; }, &kRobustOps);

}  // namespace

// syscall.cc's anchor links this file wherever it links the futex owner.
extern "C" void gesher_robust_list_anchor_v1() {}

extern "C" __declspec(dllexport) long gesher_robust_list_syscall_v1(long number, intptr_t first,
                                                                    intptr_t second, intptr_t third) {
  if (number == SYS_set_robust_list) {
    return SetRobustList(static_cast<uintptr_t>(first), static_cast<size_t>(second));
  }
  if (number == SYS_get_robust_list) {
    return GetRobustList(static_cast<int>(first), static_cast<uintptr_t>(second),
                         static_cast<uintptr_t>(third));
  }
  return errno = ENOSYS, -1;
}

extern "C" __declspec(dllexport) void gesher_robust_thread_exit_v1() {
  // Only the calling thread registers its own list: none registered, none here.
  if (Registered() == 0) return;
  const DWORD win_tid = GetCurrentThreadId();
  RobustThread self{};
  bool found = false;
  AcquireSRWLockExclusive(&g_lock);
  for (size_t i = 0; i < g_count; ++i) {
    if (g_threads[i].win_tid == win_tid) {
      self = g_threads[i];
      g_threads[i] = g_threads[g_count - 1];
      __atomic_store_n(&g_count, g_count - 1, __ATOMIC_RELEASE);
      found = true;
      break;
    }
  }
  ReleaseSRWLockExclusive(&g_lock);
  if (found) Walk(self.head, self.tid);
}

extern "C" __declspec(dllexport) void gesher_robust_process_exit_v1() {
  ProcessExit(gesher::SignalExitCode(SIGKILL));
}
extern "C" __declspec(dllexport) void gesher_robust_process_exit_v2(DWORD status) { ProcessExit(status); }

// exec: the program's other threads go on (Gesher's exec forwards signals
// with them), so the lists are walked with them running.
extern "C" __declspec(dllexport) void gesher_robust_exec_v1() {
  if (Registered() == 0) return;
  WalkAll();
}

extern "C" __declspec(dllexport) void gesher_robust_before_kill_v1(DWORD pid) {
  if (pid == GetCurrentProcessId()) {
    ProcessExit(gesher::SignalExitCode(SIGKILL));
    return;
  }
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  if (process == nullptr) return;
  const uint64_t created = CreationTime(process);
  CloseHandle(process);
  if (created == 0) return;
  wchar_t request_name[80], done_name[80];
  WalkerName(pid, created, L'r', request_name);
  WalkerName(pid, created, L'd', done_name);
  // No walker: it registered no robust list, or its names are out of reach
  // (an AppContainer process's objects are in its own namespace).
  HANDLE request = OpenEventW(EVENT_MODIFY_STATE, FALSE, request_name);
  if (request == nullptr) return;
  HANDLE done = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, done_name);
  if (done != nullptr) {
    ResetEvent(done);
    SetEvent(request);
    WaitForSingleObject(done, kStoppedWalkMs);
    CloseHandle(done);
  }
  CloseHandle(request);
}
