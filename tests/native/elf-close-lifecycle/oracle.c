/* Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0 */

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GESHER_N06_CALL
#define GESHER_N06_CALL
#define GESHER_N06_SYMBOL(handle, name) dlsym(handle, name)
#endif

typedef int (GESHER_N06_CALL *ReadCount)(void);
typedef int (GESHER_N06_CALL *ReadEvent)(int);

static int checks;
static int failures;

static void check(int passes, const char* label) {
  ++checks;
  if (!passes) ++failures;
  printf("%s %s\n", passes ? "PASS" : "FAIL", label);
}

static void* open_library(const char* directory, const char* name, int flags) {
  char path[4096];
  int length = snprintf(path, sizeof(path), "%s/%s", directory, name);
  if (length < 0 || (size_t)length >= sizeof(path)) return NULL;
  return dlopen(path, RTLD_NOW | flags);
}

static void check_unloaded(const char* directory, const char* name, const char* label) {
  void* handle = open_library(directory, name, RTLD_NOLOAD);
  check(handle == NULL, label);
  if (handle != NULL) dlclose(handle);
}

static void check_events(ReadCount count, ReadEvent event, const int* expected,
                         int expected_count, const char* label) {
  int actual_count = count();
  int matches = actual_count == expected_count;
  printf("  %s:", label);
  for (int i = 0; i < actual_count; ++i) {
    int actual = event(i);
    printf(" %d", actual);
    if (i < expected_count && actual != expected[i]) matches = 0;
  }
  puts("");
  check(matches, label);
}

// Forks; the child exits with how many times its child handlers ran there.
// -2 when this process cannot fork (Gesher forks translated arm64-v8a code).
static int fork_child_handlers(ReadEvent atfork_count) {
  const int before = atfork_count(2);
  pid_t pid = fork();
  if (pid < 0 && (errno == ENOSYS || errno == EPERM)) {
    printf("SKIP fork is not available here: %s\n", strerror(errno));
    return -2;
  }
  if (pid == 0) _exit(atfork_count(2) - before);
  int status = 0;
  if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
  return WEXITSTATUS(status);
}

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  const char* directory = argv[1];
  const char* root_name = "libn06_root.so";
  const char* dep_name = "libn06_dep.so";
  void* trace = open_library(directory, "libn06_trace.so", RTLD_LOCAL);
  if (trace == NULL) {
    fprintf(stderr, "trace library: %s\n", dlerror());
    return 2;
  }
  ReadCount count = (ReadCount)GESHER_N06_SYMBOL(trace, "gesher_n06_event_count");
  ReadEvent event = (ReadEvent)GESHER_N06_SYMBOL(trace, "gesher_n06_event_at");
  if (count == NULL || event == NULL) return 2;
  check(count() == 0, "trace owner starts independently");

  void* first = open_library(directory, root_name, RTLD_LOCAL);
  void* second = open_library(directory, root_name, RTLD_LOCAL);
  if (first == NULL || second == NULL) return 2;
  ReadCount advance = (ReadCount)GESHER_N06_SYMBOL(second, "gesher_n06_root_advance");
  if (advance == NULL) return 2;
  const int started[] = {101, 201};
  check_events(count, event, started, 2, "two opens initialize dependency then root once");
  check(advance() == 1, "initial dependency state");
  check(dlclose(first) == 0, "close first root reference");
  check_events(count, event, started, 2, "second root reference keeps both libraries live");
  check(advance() == 2, "second root reference still accesses dependency state");
  check(dlclose(second) == 0, "close last root reference");

  const int retired[] = {101, 201, 202, 102};
  check_events(count, event, retired, 4, "last close finalizes root before dependency");
  check_unloaded(directory, root_name, "RTLD_NOLOAD finds no root after last close");
  check_unloaded(directory, dep_name, "RTLD_NOLOAD finds no dependency after last close");

  void* dependency = open_library(directory, dep_name, RTLD_LOCAL);
  void* root = open_library(directory, root_name, RTLD_LOCAL);
  if (dependency == NULL || root == NULL) return 2;
  advance = (ReadCount)GESHER_N06_SYMBOL(root, "gesher_n06_root_advance");
  if (advance == NULL) return 2;
  const int reloaded[] = {101, 201, 202, 102, 101, 201};
  check_events(count, event, reloaded, 6, "reopen initializes both libraries again");
  check(advance() == 1, "reopen resets dependency data");
  check(dlclose(root) == 0, "close root while dependency has its own reference");
  const int root_retired[] = {101, 201, 202, 102, 101, 201, 202};
  check_events(count, event, root_retired, 7, "root finalizes while independent dependency remains");
  check_unloaded(directory, root_name, "root disappears while dependency remains");
  advance = (ReadCount)GESHER_N06_SYMBOL(dependency, "gesher_n06_dependency_advance");
  check(advance != NULL && advance() == 2, "independent dependency remains callable");
  check(dlclose(dependency) == 0, "close independent dependency reference");
  const int both_retired[] = {101, 201, 202, 102, 101, 201, 202, 102};
  check_events(count, event, both_retired, 8, "dependency finalizes after its own last close");
  check_unloaded(directory, dep_name, "dependency disappears after its own last close");
  root = open_library(directory, root_name, RTLD_LOCAL | RTLD_NODELETE);
  if (root == NULL) return 2;
  advance = (ReadCount)GESHER_N06_SYMBOL(root, "gesher_n06_root_advance");
  check(advance != NULL && advance() == 1, "NODELETE opens a new instance after the last ordinary close");
  check(dlclose(root) == 0, "close balances the NODELETE reference");
  const int resident[] = {101, 201, 202, 102, 101, 201, 202, 102, 101, 201};
  check_events(count, event, resident, 10, "NODELETE holds the graph without finalizing it");
  root = open_library(directory, root_name, RTLD_NOLOAD);
  check(root != NULL, "NOLOAD still finds the NODELETE object");
  if (root == NULL) return 2;
  advance = (ReadCount)GESHER_N06_SYMBOL(root, "gesher_n06_root_advance");
  check(advance != NULL && advance() == 2, "NODELETE preserves the existing mapping and data");
  check(dlclose(root) == 0, "close balances the NODELETE NOLOAD reference");
  // pthread_atfork handlers registered with the library's __dso_handle are
  // unregistered by its __cxa_finalize: they do not keep it loaded, and a
  // fork after its unload runs none of them.
  ReadEvent atfork_count = (ReadEvent)GESHER_N06_SYMBOL(trace, "gesher_n06_atfork_count");
  void* atfork = open_library(directory, "libn06_atfork.so", RTLD_LOCAL);
  if (atfork_count == NULL || atfork == NULL) return 2;
  ReadCount instance = (ReadCount)GESHER_N06_SYMBOL(atfork, "gesher_n06_atfork_instance");
  check(instance != NULL && instance() == 1 && atfork_count(3) == 1,
        "the atfork library is constructed once");
  int child_calls = fork_child_handlers(atfork_count);
  const int forks = child_calls != -2;
  if (forks) {
    check(child_calls == 1 && atfork_count(0) == 1 && atfork_count(1) == 1,
          "a fork runs its prepare, parent and child handlers");
  }
  check(dlclose(atfork) == 0 && atfork_count(4) == 1,
        "its last close runs its finalizer despite the atfork handlers");
  check_unloaded(directory, "libn06_atfork.so", "the atfork library disappears after its last close");
  if (forks) {
    child_calls = fork_child_handlers(atfork_count);
    check(child_calls == 0 && atfork_count(0) == 1 && atfork_count(1) == 1,
          "a fork after its unload runs none of its handlers");
  }
  atfork = open_library(directory, "libn06_atfork.so", RTLD_LOCAL);
  instance = atfork == NULL ? NULL
                            : (ReadCount)GESHER_N06_SYMBOL(atfork, "gesher_n06_atfork_instance");
  check(instance != NULL && instance() == 1 && atfork_count(3) == 2,
        "reopening constructs a fresh copy");
  check(atfork != NULL && dlclose(atfork) == 0 && atfork_count(4) == 2,
        "close the reopened atfork library");
  check(dlclose(trace) == 0, "close independent trace reference");
  printf("ELF ordinary close lifecycle: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
