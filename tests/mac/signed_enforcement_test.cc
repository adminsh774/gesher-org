// Signed-build enforcement test for the F32 MAP_JIT toggle service.
//
// Question answered: on a SIGNED, ENTITLED (Hardened Runtime + allow-jit)
// arm64 macOS binary on real hardware, does the per-thread write/execute
// toggle that F32 (compat/posix/src/darwin/jit_toggle.cc) drives actually
// get enforced by the CPU/kernel? Hosted CI binaries are unentitled and a
// write simply succeeds, so they cannot answer it.
//
// Scope: tests what F32 built, adds no toggle behaviour. Only F32's public
// surface is used (gesher_jit_write_enter/exit/depth, JitSetRegionCount,
// JitRegionCreated, JitViolationCount, JitSetBackend). Regions are made by
// a direct mmap(MAP_JIT) here, NOT through the mman shim (see hook gaps in
// the runbook).
//
// Every check that is expected to fault runs in a forked child; the parent
// requires death by SIGBUS/SIGSEGV. Output lines are greppable:
//   SE-CHECK <name>: PASS|FAIL (detail)
//   SE-VERDICT: ENFORCED          all checks passed on real enforcement
//   SE-VERDICT: NOT-ENFORCED ...  a must-fault check survived (toggle is
//                                 not enforced: result does not transfer)
//   SE-VERDICT: F32-DEFECT ...    enforcement holds but F32 logic failed
//   SE-VERDICT: ENV-BROKEN ...    no MAP_JIT region could be created
//   SE-VERDICT: SKIP not Apple arm64
// Exit: 0 ENFORCED/SKIP, 1 F32-DEFECT, 2 NOT-ENFORCED, 3 ENV-BROKEN.
// --expect-mmap-fail (unentitled control binary): 0 when the first MAP_JIT
// mmap is refused (expected), 4 when it succeeds.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../compat/posix/src/darwin/jit_toggle.h"

#if defined(__APPLE__) && defined(__aarch64__)
#define SE_REAL 1
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/sysctl.h>
#else
#define SE_REAL 0
#endif

#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

#if SE_REAL
namespace {
constexpr size_t kSize = 16384;
constexpr uint32_t kRet = 0xD65F03C0u;
inline uint32_t MovW0(int v) { return 0x52800000u | (uint32_t(v & 0xFFFF) << 5); }

int g_checks = 0, g_enforce_fail = 0, g_logic_fail = 0;

void Report(const char* name, bool ok, bool enforcement, const char* detail) {
  ++g_checks;
  if (!ok) (enforcement ? g_enforce_fail : g_logic_fail)++;
  printf("SE-CHECK %s: %s (%s)\n", name, ok ? "PASS" : "FAIL", detail);
  fflush(stdout);
}

void* MakeRegion() {
  void* p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  gesher::JitSetRegionCount(1);   // arm F32 (inert at zero regions)
  gesher::JitRegionCreated();     // new region -> EXECUTE
  return p;
}

// Runs fn in a child; returns 1 when the child died by signal.
template <typename F>
int FaultsInChild(F fn, int* sig_out) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) { fn(); _exit(77); }  // 77 = survived
  int st = 0;
  waitpid(pid, &st, 0);
  if (sig_out) *sig_out = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
  return WIFSIGNALED(st) && (WTERMSIG(st) == SIGBUS || WTERMSIG(st) == SIGSEGV);
}
template <typename F>
int SucceedsInChild(F fn) {  // child must exit 0
  fflush(stdout);
  pid_t pid = fork();
  if (pid == 0) { fn(); _exit(0); }
  int st = 0;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void WriteRet(void* r, int v) {
  ((uint32_t*)r)[0] = MovW0(v);
  ((uint32_t*)r)[1] = kRet;
}
int CallRet(void* r) { return ((int (*)(void))r)(); }

// Backend wrapper counting host toggles through F32's own replaceable
// backend hook (JitSetBackend); it still performs the real toggle.
thread_local int t_to_write = 0, t_to_exec = 0;
void CountingBackend(int enabled) {
  (enabled ? t_to_exec : t_to_write)++;
  pthread_jit_write_protect_np(enabled);
}

void* g_shared_region;
volatile int g_worker_ok = 0;
void* Worker(void*) {
  // New thread: MAP_JIT starts per-thread; F32 depth is thread-local.
  gesher_jit_write_enter();
  ((uint32_t*)g_shared_region)[8] = MovW0(21);  // writable on this thread
  ((uint32_t*)g_shared_region)[9] = kRet;
  gesher_jit_write_exit();
  sys_icache_invalidate((char*)g_shared_region + 32, 8);
  g_worker_ok = (CallRet((char*)g_shared_region + 32) == 21);
  return nullptr;
}
}  // namespace
#endif

int main(int argc, char** argv) {
#if !SE_REAL
  (void)argc; (void)argv;
  printf("signed-enforcement-test: not Apple arm64\nSE-VERDICT: SKIP not Apple arm64\n");
  return 0;
#else
  char ver[64]; size_t len = sizeof(ver);
  if (sysctlbyname("kern.osproductversion", ver, &len, nullptr, 0) == 0)
    printf("SE-ENV macOS %s pid %d\n", ver, (int)getpid());

  if (argc >= 2 && strcmp(argv[1], "--expect-mmap-fail") == 0) {
    void* p = mmap(nullptr, kSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) {
      printf("UNENTITLED-RESULT: MAP_JIT mmap refused errno=%d (%s): entitlement is load-bearing\n", errno, strerror(errno));
      return 0;
    }
    printf("UNENTITLED-RESULT: MAP_JIT mmap SUCCEEDED: binary is effectively entitled or enforcement is off\n");
    return 4;
  }

  void* r = MakeRegion();
  if (!r) {
    printf("SE-VERDICT: ENV-BROKEN first MAP_JIT mmap refused errno=%d (%s): binary not signed with allow-jit?\n", errno, strerror(errno));
    return 3;
  }
  printf("SE-ENV region %p, F32 region count %zu\n", r, gesher::JitRegionCount());

  // --- Hardware/kernel enforcement (does NOT depend on F32 logic) ---
  // E1: a store while the thread is in EXECUTE mode must fault.
  {
    int sig = 0;
    int f = FaultsInChild([&] {
      pthread_jit_write_protect_np(1);
      *(volatile uint32_t*)r = kRet;
    }, &sig);
    char d[48]; snprintf(d, sizeof d, "child signal %d", sig);
    Report("E1 store-in-EXEC-mode faults", f, true, d);
  }
  // E2: executing while the thread is in WRITE mode must fault.
  {
    int sig = 0;
    int f = FaultsInChild([&] {
      pthread_jit_write_protect_np(0);
      WriteRet(r, 5);
      sys_icache_invalidate(r, 8);
      (void)CallRet(r);
    }, &sig);
    char d[48]; snprintf(d, sizeof d, "child signal %d", sig);
    Report("E2 exec-in-WRITE-mode faults", f, true, d);
  }
  // E3: positive control: write under toggle, flip back, execute works.
  {
    int ok = SucceedsInChild([&] {
      pthread_jit_write_protect_np(0);
      WriteRet(r, 7);
      pthread_jit_write_protect_np(1);
      sys_icache_invalidate(r, 8);
      if (CallRet(r) != 7) _exit(1);
    });
    Report("E3 raw toggle write-then-exec works", ok, false, "positive control");
  }

  // --- F32 logic on a real enforced region ---
  // F1: one write section makes the thread writable, exit restores EXEC.
  {
    int ok = SucceedsInChild([&] {
      gesher_jit_write_enter();
      WriteRet(r, 11);
      gesher_jit_write_exit();
      sys_icache_invalidate(r, 8);
      if (CallRet(r) != 11) _exit(1);
    });
    int f = FaultsInChild([&] {  // after exit a store must fault again
      gesher_jit_write_enter(); gesher_jit_write_exit();
      *(volatile uint32_t*)r = kRet;
    }, nullptr);
    Report("F1 enter/exit: writable inside, executable and read-only after", ok && f, false,
           ok ? (f ? "ok" : "store after exit did not fault") : "write/exec failed");
  }
  // F2: nested sections: the inner exit must NOT restore EXEC (the defect
  // F32 fixes): a store after the inner exit but inside the outer must work.
  {
    int ok = SucceedsInChild([&] {
      gesher_jit_write_enter();          // outer
      gesher_jit_write_enter();          // inner
      WriteRet(r, 13);
      gesher_jit_write_exit();           // inner exit
      if (gesher_jit_write_depth() != 1) _exit(2);
      ((uint32_t*)r)[2] = 0xD503201Fu;   // would fault if inner restored EXEC
      gesher_jit_write_exit();           // outer exit
      if (gesher_jit_write_depth() != 0) _exit(3);
      sys_icache_invalidate(r, 12);
      if (CallRet(r) != 13) _exit(1);
    });
    Report("F2 nested: inner exit keeps thread writable", ok, false, "depth 2->1->0");
  }
  // F3: after the outer exit a store faults again (EXEC really restored).
  {
    int f = FaultsInChild([&] {
      gesher_jit_write_enter(); gesher_jit_write_enter();
      gesher_jit_write_exit(); gesher_jit_write_exit();
      *(volatile uint32_t*)r = kRet;
    }, nullptr);
    Report("F3 nested: store after outermost exit faults", f, true, "EXEC restored");
  }
  // F4: host toggle call counts: exactly one write + one exec per outer section.
  {
    int ok = SucceedsInChild([&] {
      gesher::JitSetBackend(&CountingBackend);
      gesher_jit_write_enter(); gesher_jit_write_enter(); gesher_jit_write_enter();
      gesher_jit_write_exit(); gesher_jit_write_exit(); gesher_jit_write_exit();
      if (t_to_write != 1 || t_to_exec != 1) {
        fprintf(stderr, "toggles write=%d exec=%d\n", t_to_write, t_to_exec);
        _exit(1);
      }
    });
    Report("F4 depth 3 -> exactly 1 write toggle + 1 exec toggle", ok, false, "via JitSetBackend wrapper");
  }
  // F5: unbalanced exit is counted, nothing toggled, thread stays EXEC.
  {
    int f = FaultsInChild([&] {
      uint64_t before = gesher::JitViolationCount();
      if (gesher_jit_write_exit() != -1) _exit(1);
      if (gesher::JitViolationCount() != before + 1) _exit(2);
      if (gesher_jit_write_depth() != 0) _exit(3);
      *(volatile uint32_t*)r = kRet;  // still EXEC: must fault (else exit 77/1-3)
    }, nullptr);
    Report("F5 unbalanced exit: counted (-1), thread stays EXEC", f, false, "store still faults");
  }
  // F6: a region created inside an open write section does not end it.
  {
    int ok = SucceedsInChild([&] {
      gesher_jit_write_enter();
      void* r2 = MakeRegion();
      if (!r2) _exit(1);
      WriteRet(r, 17);                 // still writable after JitRegionCreated
      gesher_jit_write_exit();
      sys_icache_invalidate(r, 8);
      if (CallRet(r) != 17) _exit(2);
    });
    Report("F6 JitRegionCreated inside a write section keeps WRITE", ok, false, "second region");
  }
  // F7: per-thread: worker thread uses its own depth; main thread, in EXEC
  // mode, keeps executing region code at the same time.
  {
    int ok = SucceedsInChild([&] {
      g_shared_region = r;
      pthread_jit_write_protect_np(0); WriteRet(r, 3); pthread_jit_write_protect_np(1);
      sys_icache_invalidate(r, 8);
      pthread_t th;
      if (pthread_create(&th, nullptr, Worker, nullptr) != 0) _exit(1);
      for (int i = 0; i < 2000; i++) if (CallRet(r) != 3) _exit(2);
      pthread_join(th, nullptr);
      if (!g_worker_ok) _exit(3);
    });
    Report("F7 per-thread toggle: worker writes while main executes", ok, false, "2000 calls");
  }

  const char* verdict;
  int rc;
  if (g_enforce_fail) { verdict = "NOT-ENFORCED a must-fault check survived; result does not transfer to the shipping build"; rc = 2; }
  else if (g_logic_fail) { verdict = "F32-DEFECT enforcement holds but an F32 logic check failed"; rc = 1; }
  else { verdict = "ENFORCED"; rc = 0; }
  printf("SE-SUMMARY checks=%d enforcement_failures=%d logic_failures=%d\n", g_checks, g_enforce_fail, g_logic_fail);
  printf("SE-VERDICT: %s\n", verdict);
  return rc;
#endif
}
