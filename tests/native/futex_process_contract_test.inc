// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Process-shared futex contract (issue #56 row N29): separate processes map
// one file MAP_SHARED and use the Linux futex system call on words in it.
// Requeue between processes, timed waits on both clocks, a directed signal
// interrupting a wait, priority-inheritance lock hand-off with the owner's
// TID, a PI owner that dies, and robust lists (set_robust_list) whose owner
// exits or is killed: the next locker sees FUTEX_OWNER_DIED.
//
// The same source runs on the Linux kernel (futex_process_linux_reference.cc)
// and on Gesher's Windows implementation (futex_process_test.cc). The
// includer provides:
//   fp_child FP_SPAWN(const char* role, const char* path)
//   int FP_REAP(fp_child)        exit status, 128 + signal for a signal death
//   void FP_KILL(fp_child)       SIGKILL through the platform's kill(2)
//   void FP_INTERRUPTIBLE(void)  the calling thread's waits may be interrupted
//   void FP_INTERRUPT(pthread_t) a directed signal for that thread's wait
//   FP_CLOCK_GETTIME             the clock_gettime the futex deadlines use
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef FP_CLOCK_GETTIME
#define FP_CLOCK_GETTIME clock_gettime
#endif

namespace {

struct fp_entry {
  struct robust_list node;
  volatile int word;
};

struct fp_shared {
  volatile int stage;
  volatile int child_tid;
  volatile int a;
  volatile int b;
  volatile int pi;
  volatile int timed;
  volatile int interrupted;
  fp_entry robust;
  fp_entry robust_pi;
  fp_entry pending;
};

int fp_checks, fp_failures;
fp_shared* fp_view;

void fp_check(const char* label, bool ok, long actual = 0) {
  ++fp_checks;
  if (!ok) {
    ++fp_failures;
    printf("FAIL futex_process: %s (actual=%ld errno=%d)\n", label, actual, errno);
    fflush(stdout);
  }
}

long fp_futex(volatile int* word, int op, int value, const struct timespec* time = nullptr,
              volatile int* other = nullptr, int value3 = 0) {
  return syscall(SYS_futex, word, op, value, time, other, value3);
}

int fp_tid() { return static_cast<int>(syscall(SYS_gettid)); }

int64_t fp_now(clockid_t clock) {
  struct timespec now;
  FP_CLOCK_GETTIME(clock, &now);
  return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

struct timespec fp_at(clockid_t clock, int64_t from_now_ns) {
  const int64_t at = fp_now(clock) + from_now_ns;
  struct timespec result;
  result.tv_sec = static_cast<time_t>(at / 1000000000);
  result.tv_nsec = static_cast<long>(at % 1000000000);
  return result;
}

void fp_pause_ms(int ms) {
  struct timespec pause = {0, ms * 1000000L};
  nanosleep(&pause, nullptr);
}

bool fp_until(bool (*done)(void*), void* argument, int ms = 5000) {
  for (int waited = 0; waited < ms; ++waited) {
    if (done(argument)) return true;
    fp_pause_ms(1);
  }
  return done(argument);
}

bool fp_cas(volatile int* word, int expected, int desired) {
  return __atomic_compare_exchange_n(word, &expected, desired, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST);
}

int fp_load(volatile int* word) { return __atomic_load_n(word, __ATOMIC_SEQ_CST); }

// A requeue of a word onto itself counts its FUTEX_WAIT waiters and keeps them.
long fp_waiters(volatile int* word, int value) {
  return fp_futex(word, FUTEX_CMP_REQUEUE, 0, reinterpret_cast<const struct timespec*>(INT_MAX),
                  word, value);
}

struct fp_count {
  volatile int* word;
  int value;
  long expected;
};
bool fp_counted(void* raw) {
  auto* count = static_cast<fp_count*>(raw);
  return fp_waiters(count->word, count->value) == count->expected;
}
bool fp_announced(void* raw) { return (fp_load(static_cast<volatile int*>(raw)) & FUTEX_WAITERS) != 0; }
bool fp_staged(void* raw) { return fp_load(&fp_view->stage) >= *static_cast<int*>(raw); }

void fp_wait_stage(int stage) {
  fp_check("child reached its stage", fp_until(fp_staged, &stage, 10000), fp_view->stage);
}

fp_shared* fp_map(const char* path) {
  const int fd = open(path, O_RDWR);
  if (fd < 0) return nullptr;
  void* view = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  return view == MAP_FAILED ? nullptr : static_cast<fp_shared*>(view);
}

// --- threads that block while the main thread drives the scenario ---------

struct fp_call {
  volatile int* word;
  int op;
  int value;
  clockid_t clock;      // absolute deadline clock, or -1 for a relative one
  int64_t timeout_ns;   // 0: no timeout
  bool interruptible;
  bool unlock_after;    // FUTEX_UNLOCK_PI after a successful lock
  long result;
  int error;
  int tid;
  int observed;         // the word after the call
  int unlock_result;
  int64_t elapsed_ns;
  pthread_t thread;
};

void* fp_call_thread(void* raw) {
  auto* call = static_cast<fp_call*>(raw);
  call->tid = fp_tid();
  if (call->interruptible) FP_INTERRUPTIBLE();
  struct timespec time;
  const struct timespec* timeout = nullptr;
  if (call->timeout_ns != 0) {
    if (call->clock == static_cast<clockid_t>(-1)) {
      time.tv_sec = static_cast<time_t>(call->timeout_ns / 1000000000);
      time.tv_nsec = static_cast<long>(call->timeout_ns % 1000000000);
    } else {
      time = fp_at(call->clock, call->timeout_ns);
    }
    timeout = &time;
  }
  const int64_t start = fp_now(CLOCK_MONOTONIC);
  call->result = fp_futex(call->word, call->op, call->value, timeout, nullptr,
                          static_cast<int>(FUTEX_BITSET_MATCH_ANY));
  call->error = errno;
  call->elapsed_ns = fp_now(CLOCK_MONOTONIC) - start;
  call->observed = fp_load(call->word);
  if (call->unlock_after && call->result == 0) {
    call->unlock_result = static_cast<int>(fp_futex(call->word, FUTEX_UNLOCK_PI, 0));
  }
  return nullptr;
}

bool fp_start(fp_call* call) {
  call->result = -99;
  call->error = 0;
  const bool started = pthread_create(&call->thread, nullptr, fp_call_thread, call) == 0;
  fp_check("start blocking thread", started);
  return started;
}

void fp_join(fp_call* call, bool started) {
  if (started) fp_check("join blocking thread", pthread_join(call->thread, nullptr) == 0);
}

fp_call fp_make(volatile int* word, int op, int value, clockid_t clock, int64_t timeout_ns) {
  fp_call call;
  memset(&call, 0, sizeof(call));
  call.word = word;
  call.op = op;
  call.value = value;
  call.clock = clock;
  call.timeout_ns = timeout_ns;
  return call;
}

// --- child roles ----------------------------------------------------------

int fp_child_wait_a(int64_t timeout_ns, int expected_error) {
  const struct timespec relative = {static_cast<time_t>(timeout_ns / 1000000000),
                                    static_cast<long>(timeout_ns % 1000000000)};
  const long result = fp_futex(&fp_view->a, FUTEX_WAIT, 0, &relative);
  if (expected_error == 0) return result == 0 ? 0 : 10;
  return result == -1 && errno == expected_error ? 0 : 11;
}

int fp_child_pi_waiter() {
  const struct timespec deadline = fp_at(CLOCK_MONOTONIC, 10000000000LL);
  if (fp_futex(&fp_view->pi, FUTEX_LOCK_PI2, 0, &deadline) != 0) return 20;
  const int self = fp_tid();
  // Linux hands the lock on as the new owner's TID with FUTEX_WAITERS.
  if (fp_load(&fp_view->pi) != (self | static_cast<int>(FUTEX_WAITERS))) return 21;
  fp_view->child_tid = self;
  if (fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0) != 0) return 22;
  return fp_load(&fp_view->pi) == 0 ? 0 : 23;
}

int fp_child_pi_owner(bool exit_holding) {
  if (fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) != 0) return 30;
  fp_view->child_tid = fp_tid();
  __atomic_store_n(&fp_view->stage, 1, __ATOMIC_SEQ_CST);
  if (exit_holding) exit(0);
  for (;;) fp_pause_ms(1000);  // until killed
}

struct robust_list_head fp_head;

int fp_child_robust(bool exit_mode) {
  const int self = fp_tid();
  fp_head.list.next = &fp_head.list;
  fp_head.futex_offset = static_cast<long>(offsetof(fp_entry, word) - offsetof(fp_entry, node));
  fp_head.list_op_pending = nullptr;
  if (syscall(SYS_set_robust_list, &fp_head, sizeof(fp_head)) != 0) return 40;
  struct robust_list_head* registered = nullptr;
  size_t length = 0;
  if (syscall(SYS_get_robust_list, 0, &registered, &length) != 0) return 41;
  if (registered != &fp_head || length != sizeof(fp_head)) return 42;
  if (syscall(SYS_set_robust_list, &fp_head, sizeof(fp_head) + 1) != -1 || errno != EINVAL) return 43;
  // A robust lock held by this thread, and a PI one.
  if (!fp_cas(&fp_view->robust.word, 0, self)) return 44;
  if (fp_futex(&fp_view->robust_pi.word, FUTEX_LOCK_PI, 0) != 0) return 45;
  // head -> robust -> robust_pi (PI: the low bit of the pointer to it) -> head
  fp_view->robust_pi.node.next = &fp_head.list;
  fp_view->robust.node.next =
      reinterpret_cast<struct robust_list*>(reinterpret_cast<uintptr_t>(&fp_view->robust_pi.node) | 1);
  fp_head.list.next = &fp_view->robust.node;
  // A lock operation in progress on a free word.
  fp_head.list_op_pending = &fp_view->pending.node;
  fp_view->child_tid = self;
  __atomic_store_n(&fp_view->stage, 1, __ATOMIC_SEQ_CST);
  if (exit_mode) {
    int stage = 2;
    while (!fp_staged(&stage)) fp_pause_ms(1);
    exit(0);  // exit_group with the locks held
  }
  for (;;) fp_pause_ms(1000);  // until killed
}

void* fp_robust_holder(void* entry);

int fp_child_robust_thread(bool exit_mode) {
  pthread_t holder;
  if (pthread_create(&holder, nullptr, fp_robust_holder, &fp_view->robust) != 0) return 50;
  if (exit_mode) {
    int stage = 2;
    while (!fp_staged(&stage)) fp_pause_ms(1);
    exit(0);  // another thread still holds its robust lock
  }
  for (;;) fp_pause_ms(1000);  // until killed
}

int fp_run_child(const char* role, const char* path) {
  fp_view = fp_map(path);
  if (fp_view == nullptr) return 2;
  if (!strcmp(role, "wait-a")) return fp_child_wait_a(10000000000LL, 0);
  if (!strcmp(role, "wait-a-timeout")) return fp_child_wait_a(1500000000LL, ETIMEDOUT);
  if (!strcmp(role, "wait-b")) {
    const struct timespec deadline = fp_at(CLOCK_MONOTONIC, 10000000000LL);
    return fp_futex(&fp_view->b, FUTEX_WAIT_BITSET, 0, &deadline, nullptr, 1) == 0 ? 0 : 12;
  }
  if (!strcmp(role, "pi-waiter")) return fp_child_pi_waiter();
  if (!strcmp(role, "pi-owner")) return fp_child_pi_owner(false);
  if (!strcmp(role, "pi-exit")) return fp_child_pi_owner(true);
  if (!strcmp(role, "robust-exit")) return fp_child_robust(true);
  if (!strcmp(role, "robust-kill")) return fp_child_robust(false);
  if (!strcmp(role, "robust-thread-exit")) return fp_child_robust_thread(true);
  if (!strcmp(role, "robust-thread-kill")) return fp_child_robust_thread(false);
  return 3;
}

// --- scenarios ------------------------------------------------------------

void fp_requeue(const char* path) {
  fp_view->a = 0;
  fp_view->b = 0;
  fp_child first = FP_SPAWN("wait-a", path), second = FP_SPAWN("wait-a", path);
  long moved = 0;
  for (int attempt = 0; attempt < 5000 && moved < 2; ++attempt) {
    const long n = fp_futex(&fp_view->a, FUTEX_CMP_REQUEUE, 0,
                            reinterpret_cast<const struct timespec*>(INT_MAX), &fp_view->b, 0);
    fp_check("cross-process requeue succeeds", n >= 0, n);
    if (n > 0) moved += n;
    else fp_pause_ms(1);
  }
  fp_check("both waiters in other processes were requeued", moved == 2, moved);
  errno = 0;
  fp_check("compare-requeue value mismatch", fp_futex(&fp_view->a, FUTEX_CMP_REQUEUE, 0,
           reinterpret_cast<const struct timespec*>(1), &fp_view->b, 1) == -1 && errno == EAGAIN);
  fp_check("requeued waiters left the first word", fp_futex(&fp_view->a, FUTEX_WAKE, INT_MAX) == 0);
  fp_check("requeued waiters stayed asleep", fp_waiters(&fp_view->b, 0) == 2);
  fp_check("a wake on the target selects one requeued waiter", fp_futex(&fp_view->b, FUTEX_WAKE, 1) == 1);
  fp_check("the other requeued waiter remains", fp_futex(&fp_view->b, FUTEX_WAKE, INT_MAX) == 1);
  fp_check("first requeued waiter returns success", FP_REAP(first) == 0);
  fp_check("second requeued waiter returns success", FP_REAP(second) == 0);

  // A requeued waiter that times out leaves no slot behind on the target.
  fp_child late = FP_SPAWN("wait-a-timeout", path);
  moved = 0;
  for (int attempt = 0; attempt < 1000 && moved == 0; ++attempt) {
    moved = fp_futex(&fp_view->a, FUTEX_REQUEUE, 0, reinterpret_cast<const struct timespec*>(1),
                     &fp_view->b);
    if (moved == 0) fp_pause_ms(1);
  }
  fp_check("timed waiter requeued", moved == 1, moved);
  fp_check("requeued waiter keeps its own deadline", FP_REAP(late) == 0);
  fp_check("timed-out requeued waiter retired", fp_futex(&fp_view->b, FUTEX_WAKE, INT_MAX) == 0);
}

// A waiter of this process requeued to another word, woken there, and still
// alive: the target word's queue, which another process keeps open, stays
// usable by other threads.
volatile int fp_hold;

void* fp_requeued_thread(void* raw) {
  auto* result = static_cast<long*>(raw);
  const struct timespec deadline = fp_at(CLOCK_MONOTONIC, 10000000000LL);
  result[0] = fp_futex(&fp_view->a, FUTEX_WAIT_BITSET, 0, &deadline, nullptr, 2);
  const struct timespec relative = {10, 0};
  // Stay alive until the main thread has used the target word's queue.
  while (fp_load(&fp_hold) == 0) fp_futex(&fp_hold, FUTEX_WAIT_PRIVATE, 0, &relative);
  return nullptr;
}

void fp_requeue_same_process(const char* path) {
  fp_view->a = 0;
  fp_view->b = 0;
  fp_hold = 0;
  fp_child other = FP_SPAWN("wait-b", path);
  fp_count enrolled = {&fp_view->b, 0, 1};
  fp_check("a waiter in another process keeps the target queue open", fp_until(fp_counted, &enrolled));
  long result[1] = {-99};
  pthread_t thread;
  const bool started = pthread_create(&thread, nullptr, fp_requeued_thread, result) == 0;
  fp_check("start a waiter to requeue in this process", started);
  if (!started) return;
  long moved = 0;
  for (int attempt = 0; attempt < 5000 && moved == 0; ++attempt) {
    moved = fp_futex(&fp_view->a, FUTEX_CMP_REQUEUE, 0, reinterpret_cast<const struct timespec*>(1),
                     &fp_view->b, 0);
    if (moved == 0) fp_pause_ms(1);
  }
  fp_check("this process's waiter requeued", moved == 1, moved);
  fp_check("woken on the target word",
           fp_futex(&fp_view->b, FUTEX_WAKE_BITSET, 1, nullptr, nullptr, 2) == 1);
  for (int attempt = 0; attempt < 5000 && __atomic_load_n(&result[0], __ATOMIC_SEQ_CST) == -99; ++attempt)
    fp_pause_ms(1);
  fp_check("requeued waiter returned", __atomic_load_n(&result[0], __ATOMIC_SEQ_CST) == 0, result[0]);
  // The returned waiter is alive: its queue operations must have let go.
  fp_check("target queue usable after the waiter left it",
           fp_futex(&fp_view->b, FUTEX_WAKE_BITSET, 1, nullptr, nullptr, 1) == 1);
  fp_check("the other process's waiter returns", FP_REAP(other) == 0);
  __atomic_store_n(&fp_hold, 1, __ATOMIC_SEQ_CST);
  fp_futex(&fp_hold, FUTEX_WAKE_PRIVATE, 1);
  fp_check("join the requeued waiter", pthread_join(thread, nullptr) == 0);
}

void fp_timeouts() {
  fp_view->timed = 0;
  const int64_t ms50 = 50000000;
  struct timespec at = fp_at(CLOCK_MONOTONIC, ms50);
  int64_t start = fp_now(CLOCK_MONOTONIC);
  errno = 0;
  long result = fp_futex(&fp_view->timed, FUTEX_WAIT_BITSET, 0, &at, nullptr,
                         static_cast<int>(FUTEX_BITSET_MATCH_ANY));
  fp_check("shared absolute monotonic wait times out",
           result == -1 && errno == ETIMEDOUT && fp_now(CLOCK_MONOTONIC) - start >= ms50, result);
  at = fp_at(CLOCK_REALTIME, ms50);
  start = fp_now(CLOCK_MONOTONIC);
  errno = 0;
  result = fp_futex(&fp_view->timed, FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME, 0, &at, nullptr,
                    static_cast<int>(FUTEX_BITSET_MATCH_ANY));
  fp_check("shared absolute realtime wait times out",
           result == -1 && errno == ETIMEDOUT && fp_now(CLOCK_MONOTONIC) - start >= ms50 - 5000000,
           result);
  const struct timespec relative = {0, 50000000};
  start = fp_now(CLOCK_MONOTONIC);
  errno = 0;
  result = fp_futex(&fp_view->timed, FUTEX_WAIT, 0, &relative);
  fp_check("shared relative wait times out",
           result == -1 && errno == ETIMEDOUT && fp_now(CLOCK_MONOTONIC) - start >= ms50, result);
  errno = 0;
  fp_check("shared wait compares the value first",
           fp_futex(&fp_view->timed, FUTEX_WAIT, 1, &relative) == -1 && errno == EAGAIN);
  fp_check("timed-out shared waiters retired", fp_futex(&fp_view->timed, FUTEX_WAKE, INT_MAX) == 0);
}

void fp_interrupt() {
  fp_view->interrupted = 0;
  fp_call call = fp_make(&fp_view->interrupted, FUTEX_WAIT_BITSET, 0, CLOCK_MONOTONIC, 5000000000LL);
  call.interruptible = true;
  const bool started = fp_start(&call);
  fp_count count = {&fp_view->interrupted, 0, 1};
  fp_check("interruptible shared waiter enrolled", fp_until(fp_counted, &count));
  FP_INTERRUPT(call.thread);
  fp_join(&call, started);
  fp_check("directed signal interrupts a shared wait",
           call.result == -1 && call.error == EINTR && call.elapsed_ns < 4000000000LL, call.error);
  fp_check("interrupted shared waiter retired",
           fp_futex(&fp_view->interrupted, FUTEX_WAKE, INT_MAX) == 0);
}

void fp_pi(const char* path) {
  fp_view->pi = 0;
  const int self = fp_tid();
  fp_check("PI lock of a free word", fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) == 0);
  fp_check("PI owner word is the TID", fp_load(&fp_view->pi) == self, fp_view->pi);
  errno = 0;
  fp_check("PI trylock by the owner", fp_futex(&fp_view->pi, FUTEX_TRYLOCK_PI, 0) == -1 && errno == EDEADLK);
  errno = 0;
  fp_check("PI relock by the owner", fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) == -1 && errno == EDEADLK);

  fp_child waiter = FP_SPAWN("pi-waiter", path);
  fp_check("waiter in another process announced itself",
           fp_until(fp_announced, const_cast<int*>(&fp_view->pi)), fp_view->pi);
  fp_check("announced word keeps the owner",
           (fp_load(&fp_view->pi) & FUTEX_TID_MASK) == self, fp_view->pi);
  errno = 0;
  fp_check("FUTEX_WAKE refuses a word PI waiters wait on",
           fp_futex(&fp_view->pi, FUTEX_WAKE, 1) == -1 && errno == EINVAL);
  fp_call trylock = fp_make(&fp_view->pi, FUTEX_TRYLOCK_PI, 0, CLOCK_MONOTONIC, 0);
  bool started = fp_start(&trylock);
  fp_join(&trylock, started);
  fp_check("PI trylock of a held word", trylock.result == -1 && trylock.error == EAGAIN, trylock.error);
  fp_call unlock = fp_make(&fp_view->pi, FUTEX_UNLOCK_PI, 0, CLOCK_MONOTONIC, 0);
  started = fp_start(&unlock);
  fp_join(&unlock, started);
  fp_check("PI unlock by another thread", unlock.result == -1 && unlock.error == EPERM, unlock.error);
  fp_check("PI unlock hands the lock to the other process", fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0) == 0);
  fp_check("PI waiter received the word as its TID and unlocked it", FP_REAP(waiter) == 0);
  fp_check("PI word free after the last unlock", fp_load(&fp_view->pi) == 0, fp_view->pi);
  errno = 0;
  fp_check("PI unlock of a free word", fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0) == -1 && errno == EPERM);

  // Deadlines on both clocks while this thread owns the word.
  fp_check("PI relock", fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) == 0);
  struct {
    int op;
    clockid_t clock;
    const char* label;
  } timed[] = {
      {FUTEX_LOCK_PI, CLOCK_REALTIME, "FUTEX_LOCK_PI realtime deadline"},
      {FUTEX_LOCK_PI2, CLOCK_MONOTONIC, "FUTEX_LOCK_PI2 monotonic deadline"},
      {FUTEX_LOCK_PI2 | FUTEX_CLOCK_REALTIME, CLOCK_REALTIME, "FUTEX_LOCK_PI2 realtime deadline"},
  };
  for (const auto& each : timed) {
    fp_call call = fp_make(&fp_view->pi, each.op, 0, each.clock, 100000000);
    started = fp_start(&call);
    fp_join(&call, started);
    fp_check(each.label, call.result == -1 && call.error == ETIMEDOUT &&
             call.elapsed_ns >= 90000000, call.error);
  }
  errno = 0;
  const struct timespec zero = {0, 0};
  fp_check("FUTEX_LOCK_PI takes no clock option",
           fp_futex(&fp_view->pi, FUTEX_LOCK_PI | FUTEX_CLOCK_REALTIME, 0, &zero) == -1 && errno == ENOSYS);
  fp_check("unlock after timed-out waiters", fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0) == 0);
  fp_check("no waiter is left on the word", fp_load(&fp_view->pi) == 0, fp_view->pi);

  // A PI owner killed while another thread waits: the waiter gets the lock.
  fp_view->stage = 0;
  fp_child owner = FP_SPAWN("pi-owner", path);
  fp_wait_stage(1);
  fp_call inherit = fp_make(&fp_view->pi, FUTEX_LOCK_PI, 0, CLOCK_REALTIME, 10000000000LL);
  inherit.unlock_after = true;
  started = fp_start(&inherit);
  fp_check("waiter announced on the dying owner's word",
           fp_until(fp_announced, const_cast<int*>(&fp_view->pi)), fp_view->pi);
  FP_KILL(owner);
  fp_check("PI owner killed", FP_REAP(owner) == 137);
  fp_join(&inherit, started);
  fp_check("waiter of a dead PI owner gets the lock", inherit.result == 0, inherit.error);
  fp_check("the word names the new owner with waiters and the owner's death",
           inherit.observed == (inherit.tid | static_cast<int>(FUTEX_WAITERS | FUTEX_OWNER_DIED)),
           inherit.observed);
  fp_check("the new owner unlocks it", inherit.unlock_result == 0, inherit.unlock_result);
  fp_check("PI word free", fp_load(&fp_view->pi) == 0, fp_view->pi);

  // A PI owner that exited holding the word, with nobody waiting: ESRCH.
  fp_view->stage = 0;
  fp_child gone = FP_SPAWN("pi-exit", path);
  fp_wait_stage(1);
  fp_check("PI owner exits holding the word", FP_REAP(gone) == 0);
  fp_check("the dead owner's TID stays in the word",
           fp_load(&fp_view->pi) == fp_view->child_tid, fp_view->pi);
  errno = 0;
  fp_check("PI lock of a dead owner's word", fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) == -1 && errno == ESRCH);
  errno = 0;
  fp_check("PI trylock of a dead owner's word",
           fp_futex(&fp_view->pi, FUTEX_TRYLOCK_PI, 0) == -1 && errno == ESRCH);
  fp_view->pi = 0;
}

void fp_robust(const char* path, bool kill) {
  memset(&fp_view->robust, 0, sizeof(fp_view->robust));
  memset(&fp_view->robust_pi, 0, sizeof(fp_view->robust_pi));
  memset(&fp_view->pending, 0, sizeof(fp_view->pending));
  fp_view->stage = 0;
  fp_child child = FP_SPAWN(kill ? "robust-kill" : "robust-exit", path);
  fp_wait_stage(1);
  const int owner = fp_view->child_tid;
  fp_check("robust lock held by the child", fp_load(&fp_view->robust.word) == owner, fp_view->robust.word);
  fp_check("robust PI lock held by the child", fp_load(&fp_view->robust_pi.word) == owner,
           fp_view->robust_pi.word);
  // Waiters as glibc's robust mutexes wait: announce, then wait (non-private).
  const int announced = owner | static_cast<int>(FUTEX_WAITERS);
  fp_check("announce a waiter on the robust word", fp_cas(&fp_view->robust.word, owner, announced));
  fp_call robust = fp_make(&fp_view->robust.word, FUTEX_WAIT, announced, static_cast<clockid_t>(-1),
                           10000000000LL);
  fp_call robust_pi = fp_make(&fp_view->robust_pi.word, FUTEX_LOCK_PI, 0, CLOCK_REALTIME, 10000000000LL);
  robust_pi.unlock_after = true;
  fp_call pending = fp_make(&fp_view->pending.word, FUTEX_WAIT, 0, static_cast<clockid_t>(-1),
                            10000000000LL);
  const bool started[3] = {fp_start(&robust), fp_start(&robust_pi), fp_start(&pending)};
  fp_count robust_count = {&fp_view->robust.word, announced, 1};
  fp_count pending_count = {&fp_view->pending.word, 0, 1};
  fp_check("robust waiter enrolled", fp_until(fp_counted, &robust_count));
  fp_check("robust PI waiter announced", fp_until(fp_announced, const_cast<int*>(&fp_view->robust_pi.word)));
  fp_check("pending-operation waiter enrolled", fp_until(fp_counted, &pending_count));
  if (kill) {
    FP_KILL(child);
    fp_check("robust owner killed", FP_REAP(child) == 137);
  } else {
    __atomic_store_n(&fp_view->stage, 2, __ATOMIC_SEQ_CST);
    fp_check("robust owner exits holding its locks", FP_REAP(child) == 0);
  }
  fp_join(&robust, started[0]);
  fp_join(&robust_pi, started[1]);
  fp_join(&pending, started[2]);
  const char* const how = kill ? " (owner killed)" : " (owner exited)";
  char label[160];
  snprintf(label, sizeof(label), "robust waiter woken by the owner's death%s", how);
  fp_check(label, robust.result == 0, robust.error);
  snprintf(label, sizeof(label), "robust word marked FUTEX_OWNER_DIED, no owner%s", how);
  fp_check(label, robust.observed == static_cast<int>(FUTEX_WAITERS | FUTEX_OWNER_DIED), robust.observed);
  // The next locker takes the word and learns that the owner died (EOWNERDEAD).
  const int self = fp_tid();
  const int died = static_cast<int>(FUTEX_WAITERS | FUTEX_OWNER_DIED);
  snprintf(label, sizeof(label), "next locker takes the dead owner's word%s", how);
  fp_check(label, fp_cas(&fp_view->robust.word, died, self | died));
  snprintf(label, sizeof(label), "robust PI waiter gets the dead owner's lock%s", how);
  fp_check(label, robust_pi.result == 0, robust_pi.error);
  snprintf(label, sizeof(label), "robust PI word: new owner, waiters, FUTEX_OWNER_DIED%s", how);
  fp_check(label, robust_pi.observed ==
           (robust_pi.tid | static_cast<int>(FUTEX_WAITERS | FUTEX_OWNER_DIED)), robust_pi.observed);
  fp_check("robust PI new owner unlocks", robust_pi.unlock_result == 0, robust_pi.unlock_result);
  snprintf(label, sizeof(label), "pending operation's waiter woken%s", how);
  fp_check(label, pending.result == 0, pending.error);
}

// The same PI contract on a private word between threads of one process.
volatile int fp_private_pi;

void fp_pi_private() {
  volatile int* word = &fp_private_pi;
  *word = 0;
  const int self = fp_tid();
  fp_check("private PI lock", fp_futex(word, FUTEX_LOCK_PI_PRIVATE, 0) == 0 && fp_load(word) == self);
  fp_call waiter = fp_make(word, FUTEX_LOCK_PI_PRIVATE, 0, CLOCK_REALTIME, 10000000000LL);
  waiter.unlock_after = true;
  bool started = fp_start(&waiter);
  fp_check("private PI waiter announced", fp_until(fp_announced, const_cast<int*>(word)));
  errno = 0;
  fp_check("private FUTEX_WAKE refuses the PI word",
           fp_futex(word, FUTEX_WAKE_PRIVATE, 1) == -1 && errno == EINVAL);
  fp_check("private PI unlock hands over", fp_futex(word, FUTEX_UNLOCK_PI_PRIVATE, 0) == 0);
  fp_join(&waiter, started);
  fp_check("private PI waiter owns the word", waiter.result == 0 &&
           waiter.observed == (waiter.tid | static_cast<int>(FUTEX_WAITERS)), waiter.observed);
  fp_check("private PI new owner unlocks", waiter.unlock_result == 0 && fp_load(word) == 0);
  // A thread that ends holding the word with nobody waiting: ESRCH.
  fp_call holder = fp_make(word, FUTEX_LOCK_PI_PRIVATE, 0, CLOCK_REALTIME, 0);
  started = fp_start(&holder);
  fp_join(&holder, started);
  fp_check("thread exits holding the private PI word",
           holder.result == 0 && fp_load(word) == holder.tid, holder.observed);
  errno = 0;
  fp_check("private PI lock of an ended thread's word",
           fp_futex(word, FUTEX_LOCK_PI_PRIVATE, 0) == -1 && errno == ESRCH);
  *word = 0;
}

// A thread that ends holding a robust lock: its exit walks its list.
struct robust_list_head fp_thread_head;

void* fp_robust_thread(void* raw) {
  auto* entry = static_cast<fp_entry*>(raw);
  const int self = fp_tid();
  fp_thread_head.list.next = &fp_thread_head.list;
  fp_thread_head.futex_offset = static_cast<long>(offsetof(fp_entry, word) - offsetof(fp_entry, node));
  fp_thread_head.list_op_pending = nullptr;
  if (syscall(SYS_set_robust_list, &fp_thread_head, sizeof(fp_thread_head)) != 0) return entry;
  if (!fp_cas(&entry->word, 0, self)) return entry;
  entry->node.next = &fp_thread_head.list;
  fp_thread_head.list.next = &entry->node;
  __atomic_store_n(&fp_view->child_tid, self, __ATOMIC_SEQ_CST);
  return nullptr;
}

// Registers its list, takes the robust lock and keeps running.
void* fp_robust_holder(void* entry) {
  if (fp_robust_thread(entry) != nullptr) return entry;
  __atomic_store_n(&fp_view->stage, 1, __ATOMIC_SEQ_CST);
  for (;;) fp_pause_ms(1000);
}

// The process ends while another of its threads holds a robust lock.
void fp_robust_other_thread(const char* path, bool kill) {
  memset(&fp_view->robust, 0, sizeof(fp_view->robust));
  fp_view->stage = 0;
  fp_child child = FP_SPAWN(kill ? "robust-thread-kill" : "robust-thread-exit", path);
  fp_wait_stage(1);
  fp_check("a thread of the other process holds the robust lock",
           fp_load(&fp_view->robust.word) == fp_view->child_tid, fp_view->robust.word);
  if (kill) {
    FP_KILL(child);
    fp_check("process with a robust lock holder killed", FP_REAP(child) == 137);
  } else {
    __atomic_store_n(&fp_view->stage, 2, __ATOMIC_SEQ_CST);
    fp_check("process exits while a thread holds a robust lock", FP_REAP(child) == 0);
  }
  fp_check(kill ? "kill walks another thread's robust list" : "exit walks another thread's robust list",
           fp_load(&fp_view->robust.word) == static_cast<int>(FUTEX_OWNER_DIED), fp_view->robust.word);
}

// More PI waiters on one file-backed word than a queue has slots (256).
constexpr int kFpCrowd = 300;
volatile int fp_crowd_started, fp_crowd_locked;

void* fp_crowd_thread(void*) {
  __atomic_add_fetch(&fp_crowd_started, 1, __ATOMIC_SEQ_CST);
  const struct timespec deadline = fp_at(CLOCK_REALTIME, 60000000000LL);
  if (fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0, &deadline) == 0) {
    __atomic_add_fetch(&fp_crowd_locked, 1, __ATOMIC_SEQ_CST);
    fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0);
  }
  return nullptr;
}

void fp_pi_crowd() {
  fp_view->pi = 0;
  fp_crowd_started = 0;
  fp_crowd_locked = 0;
  fp_check("crowd owner locks", fp_futex(&fp_view->pi, FUTEX_LOCK_PI, 0) == 0);
  static pthread_t threads[kFpCrowd];
  int started = 0;
  while (started < kFpCrowd && pthread_create(&threads[started], nullptr, fp_crowd_thread, nullptr) == 0)
    ++started;
  fp_check("start every PI contender", started == kFpCrowd, started);
  for (int waited = 0; waited < 10000 && fp_load(&fp_crowd_started) < started; ++waited) fp_pause_ms(1);
  fp_pause_ms(500);  // let them reach the queue, and its slots run out
  fp_check("unlock to the crowd", fp_futex(&fp_view->pi, FUTEX_UNLOCK_PI, 0) == 0);
  for (int i = 0; i < started; ++i) pthread_join(threads[i], nullptr);
  fp_check("every PI contender got the lock", fp_load(&fp_crowd_locked) == started, fp_crowd_locked);
  fp_check("PI word free after the crowd", fp_load(&fp_view->pi) == 0, fp_view->pi);
}

void fp_robust_thread_exit() {
  memset(&fp_view->robust, 0, sizeof(fp_view->robust));
  pthread_t thread;
  void* result = &thread;
  const bool started = pthread_create(&thread, nullptr, fp_robust_thread, &fp_view->robust) == 0;
  fp_check("start a robust lock owner thread", started);
  if (started) fp_check("join the robust lock owner", pthread_join(thread, &result) == 0);
  fp_check("the thread registered its list and took the lock", result == nullptr);
  fp_check("a thread's exit marks its robust lock FUTEX_OWNER_DIED",
           fp_load(&fp_view->robust.word) == static_cast<int>(FUTEX_OWNER_DIED), fp_view->robust.word);
}

int fp_parent(const char* path) {
  const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  fp_check("create shared file", fd >= 0);
  if (fd < 0) return 1;
  fp_check("size shared file", ftruncate(fd, 4096) == 0);
  close(fd);
  fp_view = fp_map(path);
  fp_check("map shared file", fp_view != nullptr);
  if (fp_view == nullptr) return 1;
  fp_requeue(path);
  fp_requeue_same_process(path);
  fp_timeouts();
  fp_interrupt();
  fp_pi(path);
  fp_pi_private();
  fp_robust(path, false);
  fp_robust(path, true);
  fp_robust_thread_exit();
  fp_robust_other_thread(path, false);
  fp_robust_other_thread(path, true);
  fp_pi_crowd();
#ifdef FP_EXTRA_PARENT
  FP_EXTRA_PARENT(path);
#endif
  munmap(const_cast<fp_shared*>(fp_view), 4096);
  unlink(path);
  printf("futex_process: %d checks, %d failures\n", fp_checks, fp_failures);
  if (fp_failures == 0) puts("futex_process: all passed");
  return fp_failures != 0;
}

}  // namespace
