// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Priority-inheritance futexes and robust lists between the threads of one
// process (issue #56 row N29), through the same futex entry point as
// futex_contract_test.inc, which must be included first. The Android guest
// libraries (futex_contract.c) run it on both guest ABIs, so loaded code's
// FUTEX_LOCK_PI and set_robust_list/get_robust_list reach Gesher's system
// call paths as an app's do; the Linux reference runs it on the kernel.
// Cross-process cases are futex_process_contract_test.inc's.
#include <stddef.h>
#include <string.h>

#ifndef FUTEX_LOCK_PI2
#define FUTEX_LOCK_PI2 13
#endif

static int futex_pi_tid(void) { return (int)syscall(SYS_gettid); }
static int futex_pi_load(volatile int* word) { return __atomic_load_n(word, __ATOMIC_SEQ_CST); }

struct futex_pi_call {
  volatile int* word;
  int op;
  int64_t timeout_ns;  // 0: none; else an absolute deadline this far ahead
  clockid_t clock;
  int unlock_after;
  long result;
  int error;
  int tid;
  int observed;
  long unlock_result;
  pthread_t thread;
};

static void* futex_pi_thread(void* opaque) {
  struct futex_pi_call* call = (struct futex_pi_call*)opaque;
  struct timespec deadline;
  const struct timespec* timeout = NULL;
  call->tid = futex_pi_tid();
  if (call->timeout_ns != 0) {
    FUTEX_TEST_CLOCK_GETTIME(call->clock, &deadline);
    int64_t at = (int64_t)deadline.tv_sec * 1000000000 + deadline.tv_nsec + call->timeout_ns;
    deadline.tv_sec = (time_t)(at / 1000000000);
    deadline.tv_nsec = (long)(at % 1000000000);
    timeout = &deadline;
  }
  call->result = futex_call(call->word, call->op, 0, timeout, NULL, 0);
  call->error = errno;
  call->observed = futex_pi_load(call->word);
  if (call->unlock_after && call->result == 0) {
    call->unlock_result = futex_call(call->word, FUTEX_UNLOCK_PI_PRIVATE, 0, NULL, NULL, 0);
  }
  return NULL;
}

static int futex_pi_start(struct futex_pi_call* call) {
  call->result = -99;
  int started = pthread_create(&call->thread, NULL, futex_pi_thread, call) == 0;
  futex_check("start a PI thread", started);
  return started;
}

static void futex_pi_join(struct futex_pi_call* call, int started) {
  if (started) futex_check("join a PI thread", pthread_join(call->thread, NULL) == 0);
}

static void futex_pi_announced(volatile int* word) {
  int announced = 0;
  for (int i = 0; i < 5000 && !announced; ++i) {
    announced = (futex_pi_load(word) & (int)FUTEX_WAITERS) != 0;
    if (!announced) {
      struct timespec pause = {0, 1000000};
      nanosleep(&pause, NULL);
    }
  }
  futex_check("PI waiter announced itself (FUTEX_WAITERS)", announced);
}

static void futex_pi_lock_contract(void) {
  static volatile int word;
  const int self = futex_pi_tid();
  word = 0;
  futex_check("PI lock of a free word", futex_call(&word, FUTEX_LOCK_PI_PRIVATE, 0, NULL, NULL, 0) == 0);
  futex_check("PI word holds the owner's TID", futex_pi_load(&word) == self);
  errno = 0;
  futex_check("PI relock by the owner", futex_call(&word, FUTEX_LOCK_PI_PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EDEADLK);
  errno = 0;
  futex_check("PI trylock by the owner", futex_call(&word, FUTEX_TRYLOCK_PI_PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EDEADLK);

  struct futex_pi_call waiter;
  memset(&waiter, 0, sizeof(waiter));
  waiter.word = &word;
  waiter.op = FUTEX_LOCK_PI_PRIVATE;
  waiter.unlock_after = 1;
  int started = futex_pi_start(&waiter);
  futex_pi_announced(&word);

  struct futex_pi_call other;
  memset(&other, 0, sizeof(other));
  other.word = &word;
  other.op = FUTEX_TRYLOCK_PI_PRIVATE;
  int other_started = futex_pi_start(&other);
  futex_pi_join(&other, other_started);
  futex_check("PI trylock of a held word", other.result == -1 && other.error == EAGAIN);
  other.op = FUTEX_UNLOCK_PI_PRIVATE;
  other_started = futex_pi_start(&other);
  futex_pi_join(&other, other_started);
  futex_check("PI unlock by a thread that does not own it", other.result == -1 && other.error == EPERM);
  errno = 0;
  futex_check("FUTEX_WAKE refuses a word PI waiters wait on",
              futex_call(&word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) == -1 && errno == EINVAL);

  futex_check("PI unlock hands the lock over", futex_call(&word, FUTEX_UNLOCK_PI_PRIVATE, 0, NULL, NULL, 0) == 0);
  futex_pi_join(&waiter, started);
  futex_check("PI waiter owns the word as TID | FUTEX_WAITERS",
              waiter.result == 0 && waiter.observed == (waiter.tid | (int)FUTEX_WAITERS));
  futex_check("PI new owner unlocks", waiter.unlock_result == 0 && futex_pi_load(&word) == 0);

  // Deadlines on both clocks while this thread holds the word.
  futex_check("PI relock", futex_call(&word, FUTEX_LOCK_PI_PRIVATE, 0, NULL, NULL, 0) == 0);
  const struct { int op; clockid_t clock; const char* label; } timed[] = {
    {FUTEX_LOCK_PI_PRIVATE, CLOCK_REALTIME, "FUTEX_LOCK_PI times out on CLOCK_REALTIME"},
    {FUTEX_LOCK_PI2 | FUTEX_PRIVATE_FLAG, CLOCK_MONOTONIC, "FUTEX_LOCK_PI2 times out on CLOCK_MONOTONIC"},
    {FUTEX_LOCK_PI2 | FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME, CLOCK_REALTIME,
     "FUTEX_LOCK_PI2 times out on CLOCK_REALTIME"},
  };
  for (unsigned i = 0; i < sizeof(timed) / sizeof(timed[0]); ++i) {
    struct futex_pi_call call;
    memset(&call, 0, sizeof(call));
    call.word = &word;
    call.op = timed[i].op;
    call.clock = timed[i].clock;
    call.timeout_ns = 20000000;
    int call_started = futex_pi_start(&call);
    futex_pi_join(&call, call_started);
    futex_check(timed[i].label, call.result == -1 && call.error == ETIMEDOUT);
  }
  struct timespec zero = {0, 0};
  errno = 0;
  futex_check("FUTEX_LOCK_PI takes no clock option",
              futex_call(&word, FUTEX_LOCK_PI_PRIVATE | FUTEX_CLOCK_REALTIME, 0, &zero, NULL, 0) == -1 && errno == ENOSYS);
  futex_check("unlock after timed-out waiters", futex_call(&word, FUTEX_UNLOCK_PI_PRIVATE, 0, NULL, NULL, 0) == 0 &&
              futex_pi_load(&word) == 0);
  errno = 0;
  futex_check("PI unlock of a free word", futex_call(&word, FUTEX_UNLOCK_PI_PRIVATE, 0, NULL, NULL, 0) == -1 && errno == EPERM);

  // A thread that ended holding the word, with nobody waiting.
  struct futex_pi_call holder;
  memset(&holder, 0, sizeof(holder));
  holder.word = &word;
  holder.op = FUTEX_LOCK_PI_PRIVATE;
  int holder_started = futex_pi_start(&holder);
  futex_pi_join(&holder, holder_started);
  futex_check("a thread ends holding the PI word", holder.result == 0 && futex_pi_load(&word) == holder.tid);
  errno = 0;
  futex_check("PI lock of an ended owner's word", futex_call(&word, FUTEX_LOCK_PI_PRIVATE, 0, NULL, NULL, 0) == -1 && errno == ESRCH);
  word = 0;
}

struct futex_robust_entry {
  struct robust_list node;
  volatile int word;
};
static struct futex_robust_entry futex_robust_owned;
static struct robust_list_head futex_robust_head;

// Registers a list holding one robust lock and ends holding it.
static void* futex_robust_thread(void* unused) {
  (void)unused;
  const int self = futex_pi_tid();
  futex_robust_head.list.next = &futex_robust_head.list;
  futex_robust_head.futex_offset = (long)(offsetof(struct futex_robust_entry, word) -
                                          offsetof(struct futex_robust_entry, node));
  futex_robust_head.list_op_pending = NULL;
  if (syscall(SYS_set_robust_list, &futex_robust_head, sizeof(futex_robust_head)) != 0) return (void*)1;
  struct robust_list_head* head = NULL;
  size_t length = 0;
  if (syscall(SYS_get_robust_list, 0, &head, &length) != 0 || head != &futex_robust_head ||
      length != sizeof(futex_robust_head)) return (void*)2;
  errno = 0;
  if (syscall(SYS_set_robust_list, &futex_robust_head, sizeof(futex_robust_head) - 1) != -1 ||
      errno != EINVAL) return (void*)3;
  int expected = 0;
  if (!__atomic_compare_exchange_n(&futex_robust_owned.word, &expected, self, 0, __ATOMIC_SEQ_CST,
                                   __ATOMIC_SEQ_CST)) return (void*)4;
  futex_robust_owned.node.next = &futex_robust_head.list;
  futex_robust_head.list.next = &futex_robust_owned.node;
  return NULL;
}

static void futex_robust_contract(void) {
  memset(&futex_robust_owned, 0, sizeof(futex_robust_owned));
  pthread_t thread;
  void* result = (void*)-1;
  int started = pthread_create(&thread, NULL, futex_robust_thread, NULL) == 0;
  futex_check("start a robust lock owner", started);
  if (started) futex_check("join the robust lock owner", pthread_join(thread, &result) == 0);
  futex_check("set_robust_list/get_robust_list round trip and its length check", result == NULL);
  futex_check("a thread's exit marks its robust lock FUTEX_OWNER_DIED",
              futex_pi_load(&futex_robust_owned.word) == (int)FUTEX_OWNER_DIED);
}

static void futex_pi_robust_run(void) {
  futex_pi_lock_contract();
  futex_robust_contract();
}
