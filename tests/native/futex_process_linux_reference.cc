// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// The process-shared futex contract (futex_process_contract_test.inc) on the
// Linux kernel: the reference Gesher's Windows implementation is held to.
// Each participant is a separate process (fork + exec of this program); a
// directed signal is SIGUSR1 to the waiting thread, with no SA_RESTART.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

typedef pid_t fp_child;
char g_self[4096];

fp_child FP_SPAWN(const char* role, const char* path) {
  const pid_t pid = fork();
  if (pid == 0) {
    execl(g_self, g_self, role, path, static_cast<char*>(nullptr));
    _exit(127);
  }
  return pid;
}

int FP_REAP(fp_child child) {
  int status = 0;
  if (waitpid(child, &status, 0) != child) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

void FP_KILL(fp_child child) { kill(child, SIGKILL); }

void OnSignal(int) {}
void FP_INTERRUPTIBLE() {}
void FP_INTERRUPT(pthread_t thread) { pthread_kill(thread, SIGUSR1); }

}  // namespace

#include "futex_process_contract_test.inc"

int main(int argc, char** argv) {
  const ssize_t length = readlink("/proc/self/exe", g_self, sizeof(g_self) - 1);
  if (length <= 0) return 2;
  g_self[length] = '\0';
  if (argc == 3) return fp_run_child(argv[1], argv[2]);
  if (argc != 1) return 2;
  struct sigaction action = {};
  action.sa_handler = OnSignal;  // no SA_RESTART: an interrupted wait fails with EINTR
  sigemptyset(&action.sa_mask);
  sigaction(SIGUSR1, &action, nullptr);
  char path[64];
  snprintf(path, sizeof(path), "futex-process-%d.tmp", static_cast<int>(getpid()));
  return fp_parent(path);
}
