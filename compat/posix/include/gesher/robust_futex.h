// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Robust futex lists (set_robust_list(2)) at thread and process exit.
//
// Linux walks a thread's robust list when the thread exits, when its process
// exits (exit_group, a fatal signal, SIGKILL) and when it execs: every lock
// word the thread still owns becomes FUTEX_OWNER_DIED and a waiter is woken,
// so the next locker of a robust mutex learns that its owner died
// (EOWNERDEAD). Windows ends threads and processes without such a step, so
// Gesher's exit paths call these first. The registry belongs to the
// executable (compat/posix/src/robust_list.cc), whichever module calls.
//
// Another process ended with TerminateProcess by something other than
// Gesher's kill(2) runs none of this: its robust lists stay unprocessed. So
// does one whose named objects another process cannot reach (an
// AppContainer process's), when Gesher's kill(2) ends it. A PI lock either
// held still passes to a waiter (syscall.cc), as on Linux.
#pragma once

#if defined(__APPLE__)
#include <stdint.h>

namespace gesher {
// Implemented in futex_darwin.cc over its robust-list registry.
void RobustListThreadExit();
void RobustListProcessExit(uint32_t status);
void RobustListExecRelease();
void RobustListBeforeKill(uint32_t pid);
}  // namespace gesher
#else
#include <windows.h>

namespace gesher {
namespace robust_detail {
template <typename Fn>
Fn Export(const char* name) {
  return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), name)));
}
}  // namespace robust_detail

// The calling thread is ending: walk its robust list.
inline void RobustListThreadExit() {
  using Fn = void (*)();
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_thread_exit_v1");
  if (fn != nullptr) fn();
}

// This process ends now with Windows exit code `status` (the caller
// terminates it next): every other thread is suspended for good, then every
// thread's robust list is walked (bounded wait). A walk implies the process's
// death: if the caller's own ending then blocks (on a lock a suspended thread
// holds), the process is terminated with `status` a few seconds later.
// Flush what the ending flushes before this call, not after.
inline void RobustListProcessExit(DWORD status) {
  using Fn = void (*)(DWORD);
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_process_exit_v2");
  if (fn != nullptr) fn(status);
}

// exec replaces the program: every thread's robust list is walked, with the
// other threads still running.
inline void RobustListExecRelease() {
  using Fn = void (*)();
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_exec_v1");
  if (fn != nullptr) fn();
}

// Before Gesher's kill(2) terminates process `pid` with SIGKILL: if that
// process registered robust lists, it suspends its threads and walks them
// first (bounded wait).
inline void RobustListBeforeKill(DWORD pid) {
  using Fn = void (*)(DWORD);
  static const Fn fn = robust_detail::Export<Fn>("gesher_robust_before_kill_v1");
  if (fn != nullptr) fn(pid);
}

}  // namespace gesher
#endif
