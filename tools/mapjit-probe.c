// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Probe (F28 v2): may one arm64 macOS process hold TWO MAP_JIT regions?
//
// Gesher needs two JIT regions in one process: ART's code cache (via the
// mman shim, which turns a PROT_WRITE|PROT_EXEC anonymous request into a
// MAP_JIT region) and the ELF loader's stub arena (L10). Apple's porting
// guide says one MAP_JIT region per process, but the evidence gathered
// 2026-12-02 (Outflank's macOS 26.2 test with two 16 KiB regions,
// Chromium treating the rule as pre-10.14) suggests the one-region rule
// is unenforced on current macOS. L10's merge is gated on this probe.
//
// v2 (after the 2026-12-02 review): the verdict is gated on the negative
// control and on a toggle-enforcement check, not just on the two creation
// orders; each order runs in a fresh process; a second-region refusal is
// bisected (8/4/1 MiB, 64 KiB) and reported as SIZE-LIMITED with the
// sizes, never as count enforcement; fault-prone steps run in forked
// children so a fault is a STEP failure, not a missing verdict; a
// cross-thread test and a real 32-byte stub execution cover what L10
// actually does; --expect-mmap-fail mode serves the unentitled control
// binary (the workflow signs one binary with Hardened Runtime +
// allow-jit and one with Hardened Runtime only; the latter's first
// MAP_JIT mmap must fail, proving the entitlement is load-bearing).
//
// Verdict lines (greppable, mirrored into the workflow summary):
//   F28-VERDICT: L10-UNBLOCKED          all gates pass (see below)
//   F28-VERDICT: SIZE-LIMITED ...       second region refused at full
//                                       size; bisection sizes follow
//   F28-VERDICT: ENFORCEMENT-SUSPECTED  second region refused at every
//                                       size including 64 KiB
//   F28-VERDICT: ENV-UNENFORCED ...     W^X not enforced in this
//                                       environment; PASS would not
//                                       transfer to the shipping build
//   F28-VERDICT: ENV-BROKEN ...         a first region was refused in a
//                                       fresh process; nothing measured
// Exit code: 0 when the probe ran to completion (the verdict is data,
// carried in the log), 1 when even a first region could not be made.
// In --expect-mmap-fail mode: 0 when the mmap is refused (expected),
// 2 when it succeeds.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(__aarch64__)
#define F28_REAL 1
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <sys/sysctl.h>
extern void pthread_jit_write_protect_np(int enabled);
#else
#define F28_REAL 0
#endif

#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

#define MIB(x) ((size_t)(x) * 1024u * 1024u)

static void PrintEnv(void) {
  struct utsname u;
  if (uname(&u) == 0) {
    printf("mapjit-probe (F28 v2): %s %s %s, page size %ld\n", u.sysname,
           u.release, u.machine, sysconf(_SC_PAGESIZE));
  }
#if F28_REAL
  char ver[64];
  size_t len = sizeof(ver);
  if (sysctlbyname("kern.osproductversion", ver, &len, NULL, 0) == 0) {
    printf("STEP environment: macOS %s\n", ver);
  }
#endif
  fflush(stdout);
}

static void* MakeJit(size_t size, const char* what) {
  errno = 0;
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (p == MAP_FAILED) {
    printf("STEP %s: FAILED errno=%d (%s)\n", what, errno, strerror(errno));
    fflush(stdout);
    return NULL;
  }
  printf("STEP %s: ok at %p (%zu bytes)\n", what, p, size);
  fflush(stdout);
  return p;
}

static int DropRegion(void* p, size_t size, const char* what) {
  errno = 0;
  if (munmap(p, size) != 0) {
    printf("STEP %s: FAILED errno=%d (%s)\n", what, errno, strerror(errno));
    fflush(stdout);
    return 0;
  }
  printf("STEP %s: ok\n", what);
  fflush(stdout);
  return 1;
}

#if F28_REAL
// Best-effort region info (informational; the toggle-enforcement check
// below is the behavioural gate).
static void PrintRegionInfo(void* p, const char* what) {
  mach_vm_address_t addr = (mach_vm_address_t)p;
  mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t info;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object = MACH_PORT_NULL;
  kern_return_t kr = mach_vm_region(mach_task_self(), &addr, &size,
                                    VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&info, &count,
                                    &object);
  if (kr == KERN_SUCCESS) {
    printf("STEP %s region info: protection=%d max_protection=%d "
           "shared=%d reserved=%d\n",
           what, info.protection, info.max_protection, info.shared,
           info.reserved);
  } else {
    printf("STEP %s region info: mach_vm_region kr=%d\n", what, kr);
  }
  fflush(stdout);
}
#endif

// Writes `mov w0, #value; ret` at the region base under the toggle,
// invalidates the icache, calls it. Returns 1 when the call returns
// `value`.
static int WriteExec(void* region, int value, const char* what) {
#if F28_REAL
  pthread_jit_write_protect_np(0);
  uint32_t* code = (uint32_t*)region;
  code[0] = 0x52800000u | ((uint32_t)(value & 0xFFFF) << 5);  // mov w0,#v
  code[1] = 0xD65F03C0u;                                       // ret
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(region, 8);
  int got = ((int (*)(void))region)();
#else
  (void)region;
  int got = -1;
#endif
  printf("STEP %s: %s (returned %d, want %d)\n", what,
         got == value ? "ok" : "FAILED", got, value);
  fflush(stdout);
  return got == value;
}

// One creation order in THIS process (the parent runs each order in a
// fresh child). Prints ORDER-RESULT and returns an exit code:
//   0 = coexist+exec+retoggle all pass
//   3 = first region refused (environment broken)
//   4 = second region refused at every bisected size (count enforcement)
//   5 = second region refused at full size, allowed smaller (size limit)
//   6 = regions made but exec/re-toggle failed
static int RunOrder(size_t size_a, size_t size_b, const char* tag,
                    int slot_test) {
  char label[96];
  snprintf(label, sizeof(label), "%s create first (%zu bytes)", tag, size_a);
  void* a = MakeJit(size_a, label);
  if (a == NULL) {
    printf("ORDER-RESULT %s first=refused\n", tag);
    fflush(stdout);
    return 3;
  }
#if F28_REAL
  PrintRegionInfo(a, tag);
#endif

  snprintf(label, sizeof(label), "%s create second (%zu bytes)", tag, size_b);
  void* b = MakeJit(size_b, label);
  if (b == NULL) {
    // Bisect: separate a per-region cap from a total MAP_JIT budget.
    static const size_t kBisect[] = {MIB(8), MIB(4), MIB(1), 64u * 1024u};
    size_t allowed = 0;
    for (size_t i = 0; i < sizeof(kBisect) / sizeof(kBisect[0]); i++) {
      if (kBisect[i] >= size_b) continue;
      snprintf(label, sizeof(label), "%s bisect second (%zu bytes)", tag,
               kBisect[i]);
      void* t = MakeJit(kBisect[i], label);
      if (t != NULL) {
        allowed = kBisect[i];
        DropRegion(t, kBisect[i], "bisect cleanup");
        break;
      }
    }
    printf("ORDER-RESULT %s first=ok second=refused allowed=%zu\n", tag,
           allowed);
    fflush(stdout);
    DropRegion(a, size_a, "first cleanup after second refusal");
    return allowed ? 5 : 4;
  }

  snprintf(label, sizeof(label), "%s exec first", tag);
  int exec_a = WriteExec(a, 7, label);
  snprintf(label, sizeof(label), "%s exec second", tag);
  int exec_b = WriteExec(b, 42, label);

  int retoggle = 0;
#if F28_REAL
  pthread_jit_write_protect_np(0);
  ((uint32_t*)a)[0] = 0x52800000u | (9u << 5);
  ((uint32_t*)b)[0] = 0x52800000u | (11u << 5);
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(a, 8);
  sys_icache_invalidate(b, 8);
  int ra = ((int (*)(void))a)();
  int rb = ((int (*)(void))b)();
  printf("STEP %s re-toggle both: %s (first=%d want 9, second=%d want 11)\n",
         tag, (ra == 9 && rb == 11) ? "ok" : "FAILED", ra, rb);
  fflush(stdout);
  retoggle = (ra == 9 && rb == 11);
#endif

  int ok = exec_a && exec_b && retoggle;
  int slot_ok = 1;
  if (ok && slot_test) {
    void* dropped = b;
    if (DropRegion(b, size_b, "slot drop second")) {
      void* c = MakeJit(size_b, "slot create third");
      if (c != NULL) {
        printf("STEP slot addresses: dropped=%p third=%p (%s)\n", dropped, c,
               c == dropped ? "same address reused" : "different address");
        fflush(stdout);
        slot_ok = WriteExec(c, 13, "slot exec third");
        DropRegion(c, size_b, "slot third cleanup");
      } else {
        slot_ok = 0;
      }
    } else {
      slot_ok = 0;
    }
    b = NULL;
  }
  if (b != NULL) DropRegion(b, size_b, "second cleanup");
  DropRegion(a, size_a, "first cleanup");
  printf("ORDER-RESULT %s first=ok second=ok exec=%d retoggle=%d slot=%d\n",
         tag, exec_a && exec_b, retoggle, slot_ok);
  fflush(stdout);
  return (ok && slot_ok) ? 0 : 6;
}

#if F28_REAL
// Toggle-enforcement children: each must FAULT. The parent checks the
// child died by signal. mode 0: write while in EXEC mode.
// mode 1: execute while in WRITE mode.
static void EnforcementChild(int mode) {
  void* r = MakeJit(16384, "enforcement region");
  if (r == NULL) _exit(10);
  if (mode == 0) {
    pthread_jit_write_protect_np(1);  // EXEC mode
    ((volatile uint32_t*)r)[0] = 0xD65F03C0u;  // must fault
    _exit(11);  // survived: not enforced
  } else {
    pthread_jit_write_protect_np(0);  // WRITE mode
    ((uint32_t*)r)[0] = 0x52800000u | (5u << 5);
    ((uint32_t*)r)[1] = 0xD65F03C0u;
    sys_icache_invalidate(r, 8);
    (void)((int (*)(void))r)();  // must fault
    _exit(12);  // survived: not enforced
  }
}

static int RunEnforcement(int mode, const char* what) {
  pid_t pid = fork();
  if (pid == 0) {
    EnforcementChild(mode);
    _exit(13);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  int faulted = WIFSIGNALED(status);
  printf("STEP %s: %s (child %s)\n", what,
         faulted ? "faulted as required" : "DID NOT FAULT",
         faulted ? "killed by signal" : "exited normally");
  fflush(stdout);
  return faulted;
}

// Cross-thread test under per-thread depth-counted toggles (the F32
// discipline): pthread_jit_write_protect_np flips the CALLING thread
// only, so the depth counter is thread-local — each thread counts its
// own toggles. A worker thread executes region A's function in a loop
// (staying in EXEC mode on its own thread) while the main thread
// rewrites region B under its own toggle, and vice versa. Returns 1
// on success.
static _Thread_local int g_toggle_depth = 0;
static void ToggleAcquire(void) {
  if (g_toggle_depth++ == 0) pthread_jit_write_protect_np(0);
}
static void ToggleRelease(void) {
  if (--g_toggle_depth == 0) pthread_jit_write_protect_np(1);
}

static volatile int g_stop = 0;
static volatile int g_worker_bad = 0;
static void* WorkerLoop(void* arg) {
  int (*fn)(void) = (int (*)(void))arg;
  while (!g_stop) {
    int v = fn();
    if (v != 7 && v != 9) g_worker_bad = 1;
  }
  return NULL;
}

static int CrossThread(void) {
  void* a = MakeJit(MIB(16), "xthread create A (16 MiB)");
  void* b = MakeJit(MIB(16), "xthread create B (16 MiB)");
  if (a == NULL || b == NULL) return 0;
  if (!WriteExec(a, 7, "xthread seed A")) return 0;
  if (!WriteExec(b, 7, "xthread seed B")) return 0;

  int ok = 1;
  for (int round = 0; round < 2 && ok; round++) {
    void* exec_region = round == 0 ? a : b;
    void* write_region = round == 0 ? b : a;
    g_stop = 0;
    g_worker_bad = 0;
    pthread_t th;
    if (pthread_create(&th, NULL, WorkerLoop, exec_region) != 0) {
      printf("STEP xthread round %d: pthread_create FAILED\n", round);
      fflush(stdout);
      ok = 0;
      break;
    }
    for (int i = 0; i < 200; i++) {
      ToggleAcquire();
      ((uint32_t*)write_region)[0] =
          0x52800000u | ((uint32_t)((i % 2) ? 9 : 7) << 5);
      ToggleRelease();
      sys_icache_invalidate(write_region, 8);
    }
    g_stop = 1;
    pthread_join(th, NULL);
    printf("STEP xthread round %d (exec %c, write %c): %s\n", round,
           round == 0 ? 'A' : 'B', round == 0 ? 'B' : 'A',
           g_worker_bad ? "FAILED (worker saw bad value)" : "ok");
    fflush(stdout);
    if (g_worker_bad) ok = 0;
  }
  DropRegion(b, MIB(16), "xthread B cleanup");
  DropRegion(a, MIB(16), "xthread A cleanup");
  return ok;
}

// Real-stub test: a 32-byte L10-shaped stub at a bump offset —
//   ldr x16, [pc, #16]   ; ctx
//   ldr x17, [pc, #20]   ; entry
//   br  x17
//   nop
//   .quad ctx
//   .quad entry
// The entry reads ctx from x16 (as L10's bridge entries do) and returns
// ctx + 100 in w0. Two stubs are written (the second while the first is
// live) and both called.
static int StubHelper(void) {
  long ctx;
  __asm__ volatile("mov %0, x16" : "=r"(ctx));
  return (int)(ctx + 100);
}

static int WriteStub(void* region, size_t off, long ctx, const char* what) {
  ToggleAcquire();
  uint32_t* code = (uint32_t*)((char*)region + off);
  code[0] = 0x58000090u;  // ldr x16, [pc, #16]
  code[1] = 0x580000B1u;  // ldr x17, [pc, #20]
  code[2] = 0xD61F0220u;  // br x17
  code[3] = 0xD503201Fu;  // nop
  uint64_t* pool = (uint64_t*)((char*)region + off + 16);
  pool[0] = (uint64_t)ctx;
  pool[1] = (uint64_t)(uintptr_t)&StubHelper;
  ToggleRelease();
  sys_icache_invalidate((char*)region + off, 32);
  int got = ((int (*)(void))((char*)region + off))();
  int want = (int)(ctx + 100);
  printf("STEP %s: %s (returned %d, want %d)\n", what,
         got == want ? "ok" : "FAILED", got, want);
  fflush(stdout);
  return got == want;
}

static int RealStub(void) {
  void* r = MakeJit(MIB(16), "stub create (16 MiB)");
  if (r == NULL) return 0;
  int ok = WriteStub(r, 4096, 7, "stub 1 at offset 4096");
  ok = WriteStub(r, 8192, 9, "stub 2 at offset 8192 (stub 1 live)") && ok;
  // Stub 1 must still work after stub 2 was written.
  int got = ((int (*)(void))((char*)r + 4096))();
  printf("STEP stub 1 after stub 2: %s (returned %d, want 107)\n",
         got == 107 ? "ok" : "FAILED", got);
  fflush(stdout);
  ok = ok && (got == 107);
  DropRegion(r, MIB(16), "stub cleanup");
  return ok;
}
#endif  // F28_REAL

static int NegativeControl(void) {
  int ok = 1;
  errno = 0;
  void* p = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) {
    printf("STEP control mmap RWX without MAP_JIT: refused errno=%d (%s)"
           " — expected\n",
           errno, strerror(errno));
  } else {
    printf("STEP control mmap RWX without MAP_JIT: SUCCEEDED at %p"
           " — unexpected; MAP_JIT is not load-bearing here\n",
           p);
    munmap(p, 16384);
    ok = 0;
  }
  fflush(stdout);

  errno = 0;
  void* q = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                 -1, 0);
  if (q == MAP_FAILED) {
    printf("STEP control plain RW region: FAILED errno=%d (%s)\n", errno,
           strerror(errno));
    fflush(stdout);
    return 0;
  }
  errno = 0;
  if (mprotect(q, 16384, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
    printf("STEP control mprotect RW->RWX: refused errno=%d (%s)"
           " — expected\n",
           errno, strerror(errno));
  } else {
    printf("STEP control mprotect RW->RWX: SUCCEEDED"
           " — unexpected; W+X is reachable without MAP_JIT\n");
    ok = 0;
  }
  fflush(stdout);
  munmap(q, 16384);
  return ok;
}

static int RunChildOrder(const char* self, const char* order) {
  pid_t pid = fork();
  if (pid == 0) {
    execl(self, self, "--order", order, (char*)NULL);
    _exit(20);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFSIGNALED(status)) {
    printf("STEP order %s child: killed by signal %d\n", order,
           WTERMSIG(status));
    fflush(stdout);
    return 7;
  }
  return WEXITSTATUS(status);
}

int main(int argc, char** argv) {
  PrintEnv();
#if !F28_REAL
  (void)argc;
  (void)argv;
  printf("mapjit-probe: not Apple arm64 — SKIP (CI macos legs decide)\n");
  printf("F28-VERDICT: SKIP not Apple arm64\n");
  return 0;
#else
  if (argc >= 2 && strcmp(argv[1], "--expect-mmap-fail") == 0) {
    void* p = MakeJit(16384, "unentitled first MAP_JIT mmap");
    if (p == NULL) {
      printf("UNENTITLED-RESULT: mmap refused — entitlement is "
             "load-bearing\n");
      return 0;
    }
    printf("UNENTITLED-RESULT: mmap SUCCEEDED at %p — entitlement not "
           "required in this environment\n",
           p);
    munmap(p, 16384);
    return 2;
  }
  if (argc >= 3 && strcmp(argv[1], "--order") == 0) {
    if (strcmp(argv[2], "A") == 0) return RunOrder(MIB(64), MIB(16), "orderA(64+16)", 1);
    if (strcmp(argv[2], "B") == 0) return RunOrder(MIB(16), MIB(64), "orderB(16+64)", 0);
    return 20;
  }

  const char* self = argv[0];
  int order_a = RunChildOrder(self, "A");
  int order_b = RunChildOrder(self, "B");
  int control = NegativeControl();
  int enforce_w = RunEnforcement(0, "enforcement write-in-EXEC");
  int enforce_x = RunEnforcement(1, "enforcement exec-in-WRITE");

  // Cross-thread + real-stub in a forked child so a fault there is a
  // recorded failure, not a missing verdict.
  int xthread = 0, stub = 0;
  pid_t pid = fork();
  if (pid == 0) {
    int x = CrossThread();
    int s = RealStub();
    printf("CHILD-RESULT xthread=%d stub=%d\n", x, s);
    fflush(stdout);
    _exit(x && s ? 0 : 8);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    xthread = 1;
    stub = 1;
  } else {
    printf("STEP xthread/stub child: %s\n",
           WIFSIGNALED(status) ? "killed by signal" : "reported failure");
    fflush(stdout);
    // The child's CHILD-RESULT line (if printed) distinguishes the two;
    // treat both as failed for the verdict.
  }

  printf("VERDICT orderA 64+16 coexist+exec+slot: %s (code %d)\n",
         order_a == 0 ? "PASS" : "FAIL", order_a);
  printf("VERDICT orderB 16+64 coexist+exec: %s (code %d)\n",
         order_b == 0 ? "PASS" : "FAIL", order_b);
  printf("VERDICT negative control (no MAP_JIT, no RWX): %s\n",
         control ? "PASS" : "FAIL");
  printf("VERDICT toggle enforcement (write/exec faults): %s\n",
         (enforce_w && enforce_x) ? "PASS" : "FAIL");
  printf("VERDICT cross-thread (per-thread toggles): %s\n",
         xthread ? "PASS" : "FAIL");
  printf("VERDICT real stub (32-byte, literal pool, branch-out): %s\n",
         stub ? "PASS" : "FAIL");
  fflush(stdout);

  int first_refused = (order_a == 3 || order_b == 3);
  int size_limited = (order_a == 5 || order_b == 5);
  int count_enforced = (order_a == 4 || order_b == 4);
  if (first_refused) {
    printf("F28-VERDICT: ENV-BROKEN first region refused\n");
    return 1;
  }
  if (!control || !enforce_w || !enforce_x) {
    printf("F28-VERDICT: ENV-UNENFORCED W^X not enforced here; a PASS "
           "would not transfer to the shipping build\n");
    return 0;
  }
  if (count_enforced) {
    printf("F28-VERDICT: ENFORCEMENT-SUSPECTED shared-arena-required\n");
    return 0;
  }
  if (size_limited) {
    printf("F28-VERDICT: SIZE-LIMITED second region refused at full "
           "size; see ORDER-RESULT allowed= sizes (per-region cap vs "
           "total budget is decided by which order limited)\n");
    return 0;
  }
  if (order_a == 0 && order_b == 0 && xthread && stub) {
    printf("F28-VERDICT: L10-UNBLOCKED\n");
  } else {
    printf("F28-VERDICT: INCOMPLETE exec/cross-thread/stub failure; see "
           "STEP lines\n");
  }
  return 0;
#endif
}
