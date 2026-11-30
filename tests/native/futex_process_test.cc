// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The process-shared futex contract (futex_process_contract_test.inc) on
// Gesher's Windows implementation: the production gesher_posix futex,
// robust-list, mmap and kill(2) code, with each participant a separate
// Windows process started from this executable. A directed signal is the
// futex interrupt request the bionic shim makes for one (futex_interrupt.h).
#include <gesher/clocks.h>
#include <gesher/futex_interrupt.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <windows.h>

namespace {

struct fp_child {
  HANDLE process;
  DWORD pid;
};

fp_child FP_SPAWN(const char* role, const char* path) {
  wchar_t exe[MAX_PATH];
  wchar_t command[2 * MAX_PATH + 64];
  fp_child child{nullptr, 0};
  if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return child;
  swprintf(command, sizeof(command) / sizeof(*command), L"\"%ls\" %hs \"%hs\"", exe, role, path);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info{};
  if (!CreateProcessW(exe, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info)) {
    fprintf(stderr, "spawn %s failed: %lu\n", role, GetLastError());
    return child;
  }
  CloseHandle(info.hThread);
  child.process = info.hProcess;
  child.pid = info.dwProcessId;
  return child;
}

int FP_REAP(fp_child child) {
  if (child.process == nullptr) return -1;
  DWORD code = 255;
  if (WaitForSingleObject(child.process, 20000) != WAIT_OBJECT_0) {
    TerminateProcess(child.process, 254);
    WaitForSingleObject(child.process, INFINITE);
  }
  GetExitCodeProcess(child.process, &code);
  CloseHandle(child.process);
  return static_cast<int>(code);
}

void FP_KILL(fp_child child) { kill(static_cast<pid_t>(child.pid), SIGKILL); }

gesher_futex_interrupt g_cell = GESHER_FUTEX_INTERRUPT_INIT;

void FP_INTERRUPTIBLE() { gesher_futex_interrupt_attach(&g_cell); }
void FP_INTERRUPT(pthread_t) { gesher_futex_interrupt_request(&g_cell); }

void fp_rogue_request(const char* path);

}  // namespace

#define FP_CLOCK_GETTIME gesher::AndroidClockGettime
#define FP_EXTRA_PARENT fp_rogue_request
#include "futex_process_contract_test.inc"

namespace {

// A process with a robust list, whose main thread keeps counting.
int fp_spin_child(const char* path) {
  fp_view = fp_map(path);
  if (fp_view == nullptr) return 2;
  pthread_t holder;
  if (pthread_create(&holder, nullptr, fp_robust_holder, &fp_view->robust) != 0) return 3;
  for (;;) {
    __atomic_add_fetch(&fp_view->timed, 1, __ATOMIC_SEQ_CST);
    Sleep(1);
  }
}

// Gesher-specific: something other than an ending exit or a kill signals a
// process's robust walker. The walk happens (the request cannot be told
// apart), but the process is not frozen: its threads run again.
void fp_rogue_request(const char* path) {
  memset(&fp_view->robust, 0, sizeof(fp_view->robust));
  fp_view->stage = 0;
  fp_view->timed = 0;
  fp_child child = FP_SPAWN("robust-spin", path);
  fp_wait_stage(1);
  FILETIME created{}, exited{}, kernel{}, user{};
  GetProcessTimes(child.process, &created, &exited, &kernel, &user);
  wchar_t name[80];
  const auto event = [&](wchar_t kind) {
    swprintf(name, 80, L"Local\\Gesher.Robust.v2.%lu.%016llx.%lc",
             static_cast<unsigned long>(child.pid),
             (static_cast<unsigned long long>(created.dwHighDateTime) << 32) | created.dwLowDateTime,
             kind);
    return OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
  };
  HANDLE request = event(L'r'), done = event(L'd');
  fp_check("the robust walker's events exist", request != nullptr && done != nullptr);
  if (request != nullptr && done != nullptr) {
    SetEvent(request);
    fp_check("the walker answers", WaitForSingleObject(done, 5000) == WAIT_OBJECT_0);
    fp_check("the walk handed the robust lock on",
             fp_load(&fp_view->robust.word) == static_cast<int>(FUTEX_OWNER_DIED), fp_view->robust.word);
    const int during = fp_load(&fp_view->timed);
    Sleep(300);
    fp_check("its threads are stopped during the walk", fp_load(&fp_view->timed) == during);
    Sleep(11000);
    const int after = fp_load(&fp_view->timed);
    Sleep(300);
    fp_check("a process that is not ending runs again", fp_load(&fp_view->timed) > after);
    fp_check("and is still alive", WaitForSingleObject(child.process, 0) == WAIT_TIMEOUT);
  }
  if (request != nullptr) CloseHandle(request);
  if (done != nullptr) CloseHandle(done);
  TerminateProcess(child.process, 0);
  FP_REAP(child);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 3 && strcmp(argv[1], "robust-spin") == 0) return fp_spin_child(argv[2]);
  if (argc == 3) return fp_run_child(argv[1], argv[2]);
  if (argc != 1) return 2;
  char path[64];
  snprintf(path, sizeof(path), "futex-process-%lu.tmp", GetCurrentProcessId());
  return fp_parent(path);
}
