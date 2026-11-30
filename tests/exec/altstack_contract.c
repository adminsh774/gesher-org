// SPDX-License-Identifier: Apache-2.0
// Alternate signal stacks (sigaltstack, SA_ONSTACK): one public-API contract
// for Linux, the actual Windows POSIX layer, and NDK ELF programs (x86-64 and
// ARM64, the latter run by the translator). Every check that a handler ran on
// the supplied stack reads the address of a local in that handler.
//
// Cases: contract, deliver, nested, longjmp, autodisarm, load, overflow,
// refault. `overflow` and `refault` need fault delivery to the program's
// handler (a real stack overflow or access raising SIGSEGV): Linux and the
// Windows POSIX layer only.
// Not _GNU_SOURCE: glibc then makes MINSIGSTKSZ a sysconf value above the
// kernel's own minimum, which this contract checks.
#define _DEFAULT_SOURCE 1
// glibc's fortified longjmp (__longjmp_chk, with the _FORTIFY_SOURCE that
// distribution compilers enable at -O2) aborts a jump to a frame below the
// current stack pointer unless sigaltstack reports SS_ONSTACK. `refault` makes
// such a valid jump from a handler on an SS_AUTODISARM stack, which reports
// SS_DISABLE inside the handler: "longjmp causes uninitialized stack frame".
#undef _FORTIFY_SOURCE
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef SS_AUTODISARM
#define SS_AUTODISARM (1U << 31)
#endif

enum { kAltSize = 64 * 1024 };

static atomic_int failures;
static void check(int okay, const char* label) {
  printf("%s %s\n", okay ? "PASS" : "FAIL", label);
  if (!okay) atomic_fetch_add(&failures, 1);
}

static sigset_t one(int sig) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, sig);
  return set;
}

// Leaving a handler by a jump, as siglongjmp does. mingw's setjmp records a
// frame for longjmp to unwind with SEH, which cannot walk frames on a stack
// outside the thread's own; with no frame recorded, the CRT's longjmp only
// restores registers. That plus the saved mask is what siglongjmp is.
#if defined(_WIN32)
typedef struct { jmp_buf env; sigset_t mask; } Jump;
#define JUMP_SAVE(j) ((void)pthread_sigmask(SIG_BLOCK, NULL, &(j)->mask))
#define JUMP_SET(j) _setjmp((j)->env, NULL)
#define JUMP_TO(j) (pthread_sigmask(SIG_SETMASK, &(j)->mask, NULL), longjmp((j)->env, 1))
#else
typedef struct { sigjmp_buf env; } Jump;
#define JUMP_SAVE(j) ((void)0)
#define JUMP_SET(j) sigsetjmp((j)->env, 1)
#define JUMP_TO(j) siglongjmp((j)->env, 1)
#endif

// One thread's view of its alternate stack and what its handlers saw.
typedef struct {
  uintptr_t lo, hi;      // the registered stack
  int calls;
  int on;                // the last handler's local was on [lo, hi)
  int near_top;          // ... within 16 KiB of the top: the frame started there
  int reported;          // sigaltstack reported SS_ONSTACK and the stack
  int eperm;             // changing it then failed with EPERM (both ways)
  uintptr_t local;
  uintptr_t nested_local;
  int nested_on;
  Jump* jump;            // leave by a jump when set
} Record;
static _Thread_local Record rec;

static int within(uintptr_t at) { return at > rec.lo && at <= rec.hi; }

static char alt[kAltSize] __attribute__((aligned(16)));
static int in_alt(uintptr_t at) { return at > (uintptr_t)alt && at <= (uintptr_t)alt + sizeof(alt); }

static int set_stack(void* base, size_t size, int flags) {
  stack_t ss;
  memset(&ss, 0, sizeof(ss));
  ss.ss_sp = base;
  ss.ss_size = size;
  ss.ss_flags = flags;
  if (sigaltstack(&ss, NULL) != 0) return -1;
  if ((flags & SS_DISABLE) == 0) {
    rec.lo = (uintptr_t)base;
    rec.hi = rec.lo + size;
  } else {
    rec.lo = rec.hi = 0;
  }
  return 0;
}

// Makes `sig` pending for this thread and takes it in sigsuspend: the
// delivery point every layer has, nested inside a handler too.
static int deliver(int sig) {
  sigset_t block = one(sig), old, wait;
  pthread_sigmask(SIG_BLOCK, &block, &old);
  if (pthread_kill(pthread_self(), sig) != 0) {
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return 0;
  }
  pthread_sigmask(SIG_BLOCK, NULL, &wait);
  sigdelset(&wait, sig);
  errno = 0;
  const int result = sigsuspend(&wait);
  const int error = errno;
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  return result == -1 && error == EINTR;
}

static void observe(uintptr_t at) {
  rec.calls += 1;
  rec.local = at;
  rec.on = within(at);
  rec.near_top = rec.on && rec.hi - at < 16 * 1024;
  stack_t current;
  rec.reported = sigaltstack(NULL, &current) == 0 && (current.ss_flags & SS_ONSTACK) != 0 &&
                 (uintptr_t)current.ss_sp == rec.lo && current.ss_size == rec.hi - rec.lo;
  static char other[kAltSize];
  stack_t change;
  memset(&change, 0, sizeof(change));
  change.ss_sp = other;
  change.ss_size = sizeof(other);
  errno = 0;
  int eperm = sigaltstack(&change, NULL) == -1 && errno == EPERM;
  change.ss_flags = SS_DISABLE;
  errno = 0;
  eperm = eperm && sigaltstack(&change, NULL) == -1 && errno == EPERM;
  rec.eperm = eperm;
}

static void plain_handler(int sig) {
  (void)sig;
  volatile char local = 0;
  observe((uintptr_t)&local);
  if (rec.jump != NULL) JUMP_TO(rec.jump);
}

static void nested_inner(int sig) {
  (void)sig;
  volatile char local = 0;
  rec.nested_local = (uintptr_t)&local;
  rec.nested_on = within(rec.nested_local);
}
static int nested_inner_delivered;
static void nested_outer(int sig) {
  (void)sig;
  volatile char local = 0;
  observe((uintptr_t)&local);
  nested_inner_delivered = deliver(SIGUSR2);
}

static void install(int sig, void (*handler)(int), int flags, struct sigaction* old) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = handler;
  action.sa_flags = flags;
  sigemptyset(&action.sa_mask);
  if (sigaction(sig, &action, old) != 0) check(0, "install handler");
}


__attribute__((noinline)) static void contract(void) {
  stack_t current, sentinel;
  memset(&current, 0x5a, sizeof(current));
  check(sigaltstack(NULL, &current) == 0 && (current.ss_flags & SS_DISABLE) != 0 &&
            (current.ss_flags & SS_ONSTACK) == 0,
        "a thread starts with SS_DISABLE");
  stack_t ss;
  memset(&ss, 0, sizeof(ss));
  ss.ss_sp = alt;
  ss.ss_size = MINSIGSTKSZ - 1;
  memset(&sentinel, 0x5a, sizeof(sentinel));
  stack_t out = sentinel;
  errno = 0;
  check(sigaltstack(&ss, &out) == -1 && errno == ENOMEM, "a stack below MINSIGSTKSZ fails with ENOMEM");
  check(memcmp(&out, &sentinel, sizeof(out)) == 0, "a failed call leaves the old value unwritten");
  ss.ss_size = sizeof(alt);
  ss.ss_flags = 4;
  errno = 0;
  check(sigaltstack(&ss, NULL) == -1 && errno == EINVAL, "unknown ss_flags fail with EINVAL");
  ss.ss_flags = 0;
  check(sigaltstack(&ss, &out) == 0 && (out.ss_flags & SS_DISABLE) != 0,
        "register a stack, reporting the disabled one before it");
  check(sigaltstack(NULL, &current) == 0 && current.ss_sp == alt &&
            current.ss_size == sizeof(alt) && current.ss_flags == 0,
        "the registered stack reads back with flags 0 off it");
  ss.ss_size = MINSIGSTKSZ;
  check(sigaltstack(&ss, NULL) == 0, "exactly MINSIGSTKSZ is accepted");
  ss.ss_size = sizeof(alt);
  ss.ss_flags = SS_ONSTACK;
  check(sigaltstack(&ss, NULL) == 0 && sigaltstack(NULL, &current) == 0 && current.ss_flags == 0,
        "the legacy SS_ONSTACK request enables the stack");
  ss.ss_sp = (void*)(uintptr_t)16;
  ss.ss_size = 1;
  ss.ss_flags = SS_DISABLE;
  check(sigaltstack(&ss, NULL) == 0, "SS_DISABLE ignores the size and address");
  check(sigaltstack(NULL, &current) == 0 && current.ss_flags == SS_DISABLE &&
            current.ss_sp == NULL && current.ss_size == 0,
        "a disabled stack reads back as SS_DISABLE, no address, no size");

  struct sigaction saved;
  install(SIGUSR1, plain_handler, SA_ONSTACK, &saved);
  memset(&rec, 0, sizeof(rec));
  check(deliver(SIGUSR1) && rec.calls == 1, "SA_ONSTACK handler with no alternate stack runs");
  check(!in_alt(rec.local), "... on the ordinary stack");
  check(set_stack(alt, sizeof(alt), 0) == 0, "register the stack again");
  install(SIGUSR1, plain_handler, 0, NULL);
  rec.calls = 0;
  check(deliver(SIGUSR1) && rec.calls == 1 && !rec.on && !rec.reported,
        "a handler without SA_ONSTACK stays on the ordinary stack, not SS_ONSTACK");
  // That handler, off the stack, could change it; sigreturn puts back the
  // stack its frame saved (uc_stack).
  check(sigaltstack(NULL, &current) == 0 && current.ss_sp == alt &&
            current.ss_size == sizeof(alt) && current.ss_flags == 0,
        "returning from the handler restores the stack it changed");
  sigaction(SIGUSR1, &saved, NULL);
  set_stack(NULL, 0, SS_DISABLE);
}

__attribute__((noinline)) static void deliver_case(void) {
  struct sigaction saved;
  install(SIGUSR1, plain_handler, SA_ONSTACK, &saved);
  memset(&rec, 0, sizeof(rec));
  check(set_stack(alt, sizeof(alt), 0) == 0, "register the alternate stack");
  check(deliver(SIGUSR1) && rec.calls == 1, "SA_ONSTACK handler runs");
  check(rec.on, "the handler's local is on the supplied stack");
  check(rec.near_top, "the handler's frame starts at the top of the supplied stack");
  check(rec.reported, "sigaltstack reports SS_ONSTACK and the stack inside the handler");
  check(rec.eperm, "changing or disabling the stack in use fails with EPERM");
  stack_t current;
  check(sigaltstack(NULL, &current) == 0 && current.ss_flags == 0 && current.ss_sp == alt,
        "after the handler returns the stack is registered and not in use");
  for (int i = 0; i < 100; ++i) {
    rec.on = 0;
    if (!deliver(SIGUSR1) || !rec.on || !rec.near_top) {
      check(0, "repeated deliveries each start at the top of the supplied stack");
      break;
    }
  }
  check(rec.calls == 101, "every repeated delivery ran its handler");
  check(set_stack(NULL, 0, SS_DISABLE) == 0, "disable the stack once it is not in use");
  rec.calls = 0;
  check(deliver(SIGUSR1) && rec.calls == 1 && !in_alt(rec.local) &&
            rec.local != 0 && !rec.reported,
        "after SS_DISABLE the SA_ONSTACK handler runs on the ordinary stack");
  sigaction(SIGUSR1, &saved, NULL);
}

__attribute__((noinline)) static void nested_case(void) {
  struct sigaction saved1, saved2;
  install(SIGUSR1, nested_outer, SA_ONSTACK, &saved1);
  for (int inner_flags = SA_ONSTACK; inner_flags >= 0; inner_flags -= SA_ONSTACK) {
    install(SIGUSR2, nested_inner, inner_flags, &saved2);
    memset(&rec, 0, sizeof(rec));
    nested_inner_delivered = 0;
    set_stack(alt, sizeof(alt), 0);
    const char* what = inner_flags ? "nested SA_ONSTACK signal" : "nested signal without SA_ONSTACK";
    char label[160];
    snprintf(label, sizeof(label), "%s: the outer handler runs on the supplied stack", what);
    check(deliver(SIGUSR1) && rec.on, label);
    snprintf(label, sizeof(label), "%s is delivered inside the handler", what);
    check(nested_inner_delivered, label);
    snprintf(label, sizeof(label), "%s stays on the supplied stack", what);
    check(rec.nested_on, label);
    snprintf(label, sizeof(label), "%s runs below the outer frame, not again at the top", what);
    check(rec.nested_local < rec.local, label);
    sigaction(SIGUSR2, &saved2, NULL);
    set_stack(NULL, 0, SS_DISABLE);
  }
  sigaction(SIGUSR1, &saved1, NULL);
}

__attribute__((noinline)) static void longjmp_case(void) {
  struct sigaction saved;
  install(SIGUSR1, plain_handler, SA_ONSTACK, &saved);
  memset(&rec, 0, sizeof(rec));
  set_stack(alt, sizeof(alt), 0);
  static Jump jump;
  rec.jump = &jump;
  sigset_t before;
  pthread_sigmask(SIG_BLOCK, NULL, &before);
  volatile int landed = 0;
  JUMP_SAVE(&jump);
  if (JUMP_SET(&jump) == 0) {
    deliver(SIGUSR1);
  } else {
    landed = 1;
  }
  rec.jump = NULL;
  check(landed && rec.calls == 1 && rec.on, "a handler on the supplied stack leaves by siglongjmp");
  const uintptr_t first = rec.local;
  stack_t current;
  check(sigaltstack(NULL, &current) == 0 && current.ss_flags == 0,
        "after the jump the stack is no longer reported in use");
  sigset_t after;
  pthread_sigmask(SIG_BLOCK, NULL, &after);
  check(sigismember(&after, SIGUSR1) == sigismember(&before, SIGUSR1),
        "the jump restores the signal mask");
  check(set_stack(alt, sizeof(alt), 0) == 0, "the stack can be changed again after the jump");
  check(deliver(SIGUSR1) && rec.calls == 2 && rec.on && rec.near_top,
        "the next delivery starts at the top of the supplied stack again");
  const uintptr_t second = rec.local;
  check((first > second ? first - second : second - first) < 4096,
        "it runs at the same depth as the delivery that jumped out");
  set_stack(NULL, 0, SS_DISABLE);
  sigaction(SIGUSR1, &saved, NULL);
}

static int disarm_reported, disarm_changed;
static void disarm_handler(int sig) {
  (void)sig;
  volatile char local = 0;
  rec.calls += 1;
  rec.local = (uintptr_t)&local;
  rec.on = within(rec.local);
  stack_t current;
  disarm_reported = sigaltstack(NULL, &current) == 0 && current.ss_flags == SS_DISABLE;
  // Disarmed, the stack may be changed; returning puts the saved one back.
  stack_t ss;
  memset(&ss, 0, sizeof(ss));
  ss.ss_flags = SS_DISABLE;
  disarm_changed = sigaltstack(&ss, NULL) == 0;
}

__attribute__((noinline)) static void autodisarm_case(void) {
  struct sigaction saved;
  install(SIGUSR1, disarm_handler, SA_ONSTACK, &saved);
  memset(&rec, 0, sizeof(rec));
  check(set_stack(alt, sizeof(alt), (int)SS_AUTODISARM) == 0, "register with SS_AUTODISARM");
  stack_t current;
  check(sigaltstack(NULL, &current) == 0 && current.ss_flags == (int)SS_AUTODISARM,
        "SS_AUTODISARM reads back");
  check(deliver(SIGUSR1) && rec.calls == 1 && rec.on, "the handler runs on the supplied stack");
  check(disarm_reported, "inside it the stack is disarmed (SS_DISABLE)");
  check(disarm_changed, "a disarmed stack may be changed inside the handler");
  check(sigaltstack(NULL, &current) == 0 && current.ss_flags == (int)SS_AUTODISARM &&
            current.ss_sp == alt && current.ss_size == sizeof(alt),
        "returning from the handler arms the saved stack again");
  set_stack(NULL, 0, SS_DISABLE);
  sigaction(SIGUSR1, &saved, NULL);
}

// --- load: many threads, each with its own stacks, nested deliveries --------
enum { kThreads = 8, kRounds = 1500 };
static atomic_int load_bad, load_calls;
static atomic_int load_stop;
static void load_inner(int sig) {
  (void)sig;
  volatile char local = 0;
  atomic_fetch_add(&load_calls, 1);
  if (!within((uintptr_t)&local)) atomic_fetch_add(&load_bad, 1);
}
static void load_outer(int sig) {
  (void)sig;
  volatile char local = 0;
  atomic_fetch_add(&load_calls, 1);
  stack_t current;
  if (!within((uintptr_t)&local) || sigaltstack(NULL, &current) != 0 ||
      (current.ss_flags & SS_ONSTACK) == 0 || (uintptr_t)current.ss_sp != rec.lo) {
    atomic_fetch_add(&load_bad, 1);
  }
  if ((rec.calls++ & 3) == 0 && !deliver(SIGUSR2)) atomic_fetch_add(&load_bad, 1);
}
static void* load_thread(void* arg) {
  (void)arg;
  char* stacks[2] = {malloc(kAltSize), malloc(kAltSize)};
  if (stacks[0] == NULL || stacks[1] == NULL) {
    atomic_fetch_add(&load_bad, 1);
    return NULL;
  }
  memset(&rec, 0, sizeof(rec));
  for (int round = 0; round < kRounds; ++round) {
    // A different stack every 100 rounds: the handler must follow it.
    if (round % 100 == 0 &&
        set_stack(stacks[(round / 100) & 1], kAltSize, 0) != 0) atomic_fetch_add(&load_bad, 1);
    if (!deliver(SIGUSR1)) atomic_fetch_add(&load_bad, 1);
  }
  set_stack(NULL, 0, SS_DISABLE);
  free(stacks[0]);
  free(stacks[1]);
  return NULL;
}
static void* spin_thread(void* arg) {
  (void)arg;
  volatile uint64_t x = 1;
  while (!atomic_load(&load_stop)) x = x * 6364136223846793005ull + 1;
  return NULL;
}
__attribute__((noinline)) static void load_case(void) {
  struct sigaction saved1, saved2;
  install(SIGUSR1, load_outer, SA_ONSTACK, &saved1);
  install(SIGUSR2, load_inner, SA_ONSTACK, &saved2);
  pthread_t threads[kThreads], spinners[2];
  int started = 0, spinning = 0;
  for (int i = 0; i < 2; ++i) spinning += pthread_create(&spinners[i], NULL, spin_thread, NULL) == 0;
  for (int i = 0; i < kThreads; ++i) started += pthread_create(&threads[i], NULL, load_thread, NULL) == 0;
  for (int i = 0; i < started; ++i) pthread_join(threads[i], NULL);
  atomic_store(&load_stop, 1);
  for (int i = 0; i < spinning; ++i) pthread_join(spinners[i], NULL);
  check(started == kThreads && spinning == 2, "start the delivering and the busy threads");
  const int expected = kThreads * (kRounds + (kRounds + 3) / 4);
  printf("load: %d handler calls (expected %d), %d off the supplied stack\n",
         atomic_load(&load_calls), expected, atomic_load(&load_bad));
  check(atomic_load(&load_calls) == expected, "every delivery and nested delivery ran under load");
  check(atomic_load(&load_bad) == 0,
        "under load every handler ran on its own thread's supplied stack, reported SS_ONSTACK");
  sigaction(SIGUSR1, &saved1, NULL);
  sigaction(SIGUSR2, &saved2, NULL);
}

// --- overflow: a real stack overflow, SIGSEGV on the alternate stack -------
// Each thread overflows more than twice: a handler left by siglongjmp never
// returns, and a layer that counted it as still running would stop
// delivering the thread's faults after the first few.
enum { kOverflowThreads = 4, kOverflowRounds = 4 };
static atomic_int overflow_taken, overflow_on, overflow_reported;
static _Thread_local Jump overflow_jump;
static void overflow_handler(int sig, siginfo_t* info, void* context) {
  (void)info;
  (void)context;
  volatile char local = 0;
  if (sig == SIGSEGV) atomic_fetch_add(&overflow_taken, 1);
  if (within((uintptr_t)&local)) atomic_fetch_add(&overflow_on, 1);
  stack_t current;
  if (sigaltstack(NULL, &current) == 0 && (current.ss_flags & SS_ONSTACK) != 0)
    atomic_fetch_add(&overflow_reported, 1);
  JUMP_TO(&overflow_jump);
}
__attribute__((noinline)) static int recurse(volatile char* previous, int depth) {
  volatile char frame[1024];
  frame[0] = (char)depth;
  frame[sizeof(frame) - 1] = previous != NULL ? previous[0] : 0;
  if (depth > (1 << 28)) return frame[0];
  return recurse(frame, depth + 1) + frame[sizeof(frame) - 1];
}
__attribute__((noinline)) static void* overflow_thread(void* arg) {
  (void)arg;
  char* stack = malloc(kAltSize);
  memset(&rec, 0, sizeof(rec));
  if (stack == NULL || set_stack(stack, kAltSize, 0) != 0) return NULL;
  // Again and again: after recovering, the thread's next overflow is
  // delivered too.
  volatile int landed = 0;
  for (volatile int round = 0; round < kOverflowRounds; ++round) {
    JUMP_SAVE(&overflow_jump);
    if (JUMP_SET(&overflow_jump) == 0) {
      recurse(NULL, 0);
    } else {
      landed = landed + 1;
    }
  }
  return (void*)(intptr_t)landed;
}
__attribute__((noinline)) static void overflow_case(void) {
  struct sigaction action, saved;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = overflow_handler;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&action.sa_mask);
  check(sigaction(SIGSEGV, &action, &saved) == 0, "install the SA_ONSTACK SIGSEGV handler");
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 256 * 1024);
  pthread_t threads[kOverflowThreads];
  int started = 0, landed = 0;
  for (int i = 0; i < kOverflowThreads; ++i)
    started += pthread_create(&threads[i], &attr, overflow_thread, NULL) == 0;
  for (int i = 0; i < started; ++i) {
    void* result = NULL;
    pthread_join(threads[i], &result);
    landed += (int)(intptr_t)result;
  }
  pthread_attr_destroy(&attr);
  check(started == kOverflowThreads, "start the overflowing threads");
  check(atomic_load(&overflow_taken) == kOverflowThreads * kOverflowRounds,
        "each thread's repeated stack overflows raised SIGSEGV for its handler");
  check(atomic_load(&overflow_on) == kOverflowThreads * kOverflowRounds,
        "each overflow handler ran on that thread's supplied stack");
  check(atomic_load(&overflow_reported) == kOverflowThreads * kOverflowRounds,
        "sigaltstack reported SS_ONSTACK in each overflow handler");
  check(landed == kOverflowThreads * kOverflowRounds,
        "each overflowing thread recovered by siglongjmp, every time");
  sigaction(SIGSEGV, &saved, NULL);
}

// --- refault: faults recovered by siglongjmp, again and again -------------
// The supplied stack is an array in the frame the handler jumps back to, so
// the code that faults next runs below the frame the jump left, on the same
// thread stack. With `nest` the handler faults once more inside itself
// (SA_NODEFER) and the nested handler jumps out of both; with SS_AUTODISARM
// that nested handler runs on the disarmed stack, unswitched. A layer that
// counted a handler left by a jump as still running would stop delivering
// the thread's faults after the first few.
enum { kRefaultRounds = 6 };
static _Thread_local Jump refault_jump;
static _Thread_local int refault_nest;
static int refault_taken, refault_on;
static volatile int* volatile refault_null;
static volatile int refault_sink;
static void refault_handler(int sig, siginfo_t* info, void* context) {
  (void)info;
  (void)context;
  volatile char local = 0;
  if (sig == SIGSEGV) refault_taken += 1;
  if (within((uintptr_t)&local)) refault_on += 1;
  if (refault_nest) {
    refault_nest = 0;
    refault_sink = *refault_null;
  }
  JUMP_TO(&refault_jump);
}
// The rounds, in the frame that holds the stack and takes the jumps: only
// volatile locals are read after a jump. Returns how many rounds landed.
static int refault_armed;
__attribute__((noinline)) static int refault_loop(int flags, int nest) {
  char stack[kAltSize] __attribute__((aligned(16)));
  volatile int stack_flags = flags, nested = nest, landed = 0, armed = 1;
  for (volatile int round = 0; round < kRefaultRounds; ++round) {
    // A jump out of an SS_AUTODISARM handler leaves the stack disarmed.
    armed = armed && set_stack(stack, sizeof(stack), stack_flags) == 0;
    refault_nest = nested;
    JUMP_SAVE(&refault_jump);
    if (JUMP_SET(&refault_jump) == 0) {
      refault_sink = *refault_null;
    } else {
      landed = landed + 1;
    }
  }
  set_stack(NULL, 0, SS_DISABLE);
  refault_armed = armed;
  return landed;
}
__attribute__((noinline)) static void refault_rounds(int flags, int nest, const char* what) {
  refault_taken = refault_on = 0;
  const int landed = refault_loop(flags, nest);
  char label[160];
  snprintf(label, sizeof(label), "%s: register the stack in the jumping frame each round", what);
  check(refault_armed, label);
  snprintf(label, sizeof(label), "%s: every fault raised SIGSEGV for the handler", what);
  check(refault_taken == kRefaultRounds * (1 + nest), label);
  snprintf(label, sizeof(label), "%s: every handler ran on the supplied stack", what);
  check(refault_on == kRefaultRounds * (1 + nest), label);
  snprintf(label, sizeof(label), "%s: every round recovered by siglongjmp", what);
  check(landed == kRefaultRounds, label);
}
__attribute__((noinline)) static void refault_case(void) {
  struct sigaction action, saved;
  memset(&action, 0, sizeof(action));
  action.sa_sigaction = refault_handler;
  action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&action.sa_mask);
  check(sigaction(SIGSEGV, &action, &saved) == 0, "install the SA_ONSTACK SIGSEGV handler");
  memset(&rec, 0, sizeof(rec));
  refault_rounds(0, 0, "a fault per round");
  refault_rounds(0, 1, "a nested fault per round");
  refault_rounds((int)SS_AUTODISARM, 1, "a nested fault per round with SS_AUTODISARM");
  sigaction(SIGSEGV, &saved, NULL);
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("altstack contract: %s\n", argv[1]);
  if (strcmp(argv[1], "contract") == 0) contract();
  else if (strcmp(argv[1], "deliver") == 0) deliver_case();
  else if (strcmp(argv[1], "nested") == 0) nested_case();
  else if (strcmp(argv[1], "longjmp") == 0) longjmp_case();
  else if (strcmp(argv[1], "autodisarm") == 0) autodisarm_case();
  else if (strcmp(argv[1], "load") == 0) load_case();
  else if (strcmp(argv[1], "overflow") == 0) overflow_case();
  else if (strcmp(argv[1], "refault") == 0) refault_case();
  else return 2;
  printf("altstack contract: %d failures\n", atomic_load(&failures));
  fflush(stdout);
  // _exit, not a return: a translated ARM64 program that left a handler by
  // siglongjmp still has that handler's host frames below it (the
  // translator's entry from the host), and returning from main would resume
  // them. That is a translator limit for any callback left by a jump, not
  // part of this contract.
  _exit(atomic_load(&failures) ? 1 : 0);
}
