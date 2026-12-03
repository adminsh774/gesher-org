// Signed-build enforcement test, integration level: the F32 MAP_JIT toggle
// reached THROUGH THE SHIM ROUTE the way ART uses it.
//
// tests/mac/signed_enforcement_test.cc (PR #49) is the service-level control:
// it makes its region with a direct mmap(MAP_JIT) and arms F32 itself with
// JitSetRegionCount(1). This test closes that gap. It links the real
// compat/posix/src/darwin/mman_darwin.cc over the real jit_toggle.cc, creates
// the region with the shim's mmap (an anonymous PROT_READ|WRITE|EXEC request,
// which the shim turns into MAP_JIT and registers), and drives write/execute
// only with the shim's mprotect. It never calls JitSetRegionCount: the
// registration must come from the shim's mmap. So the region registration, the
// shim's mprotect validation and the toggle service are exercised together,
// against real per-thread MAP_JIT enforcement.
//
// This TU is compiled WITHOUT the posix shadow headers (it needs the Darwin
// headers for pthread / sysctl), so it passes the shim's mmap the Linux flag
// values the shim speaks (MAP_PRIVATE 0x2, MAP_ANONYMOUS 0x20). mman_darwin.cc
// and the stubs (signed_shim_stubs.cc) are compiled with the production flags.
//
// Same verdict signatures as the control test, greppable:
//   SH-CHECK <name>: PASS|FAIL (detail)
//   SE-VERDICT: ENFORCED | NOT-ENFORCED ... | F32-DEFECT ... | ENV-BROKEN ...
//   SE-VERDICT: SKIP not Apple arm64
// Exit: 0 ENFORCED/SKIP, 1 F32-DEFECT, 2 NOT-ENFORCED, 3 ENV-BROKEN.
// --expect-mmap-fail (unentitled control binary): 0 when the shim's first
// MAP_JIT mmap is refused, 4 when it succeeds.
// Every must-fault check runs in a forked child; the parent requires death by
// SIGBUS/SIGSEGV.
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
#define SH_REAL 1
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/sysctl.h>
#else
#define SH_REAL 0
#endif

#if SH_REAL
namespace {
constexpr size_t kSize = 16384;
constexpr uint32_t kRet = 0xD65F03C0u;
constexpr int kRWX = 7, kRX = 5, kRW = 3, kNone = 0;       // Linux PROT_* (as Darwin's)
constexpr int kLinuxPrivateAnon = 0x2 | 0x20;               // MAP_PRIVATE | MAP_ANONYMOUS
inline uint32_t MovW0(int v) { return 0x52800000u | (uint32_t(v & 0xFFFF) << 5); }

int g_checks = 0, g_enforce_fail = 0, g_logic_fail = 0;

void Report(const char* name, bool ok, bool enforcement, const char* detail) {
  ++g_checks;
  if (!ok) (enforcement ? g_enforce_fail : g_logic_fail)++;
  printf("SH-CHECK %s: %s (%s)\n", name, ok ? "PASS" : "FAIL", detail);
  fflush(stdout);
}

template <typename F>
int FaultsInChild(F fn, int* sig_out) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) { if (sig_out) *sig_out = 0; return 0; }  // no child: never a pass
  if (pid == 0) { fn(); _exit(77); }  // 77 = survived
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) { if (sig_out) *sig_out = 0; return 0; } }
  if (sig_out) *sig_out = WIFSIGNALED(st) ? WTERMSIG(st) : 0;
  return WIFSIGNALED(st) && (WTERMSIG(st) == SIGBUS || WTERMSIG(st) == SIGSEGV);
}
template <typename F>
int SucceedsInChild(F fn) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) return 0;  // fork failure must not read as WIFEXITED(0) success
  if (pid == 0) { fn(); _exit(0); }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) return 0; }
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}
// Same, but reports the child's exit code (or -signal) so a logic
// failure names the step that fired instead of a bare FAIL.
template <typename F>
int SucceedsInChildStatus(F fn, int* status_out) {
  fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) { if (status_out) *status_out = -998; return 0; }  // fork failed
  if (pid == 0) { fn(); _exit(0); }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0) { if (errno != EINTR) { if (status_out) *status_out = -997; return 0; } }  // wait failed
  if (status_out) *status_out = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? -WTERMSIG(st) : -999);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void WriteRet(void* r, int v) {
  ((uint32_t*)r)[0] = MovW0(v);
  ((uint32_t*)r)[1] = kRet;
}
int CallRet(void* r) { return ((int (*)(void))r)(); }

void* ShimRegion() { return mmap(nullptr, kSize, kRWX, kLinuxPrivateAnon, -1, 0); }

void* g_shared_region;
volatile int g_worker_ok = 0;
void* Worker(void*) {
  // Per-thread: this thread enters/leaves through the shim's mprotect.
  if (mprotect(g_shared_region, kSize, kRWX) != 0) return nullptr;
  ((uint32_t*)g_shared_region)[8] = MovW0(21);
  ((uint32_t*)g_shared_region)[9] = kRet;
  if (mprotect(g_shared_region, kSize, kRX) != 0) return nullptr;
  sys_icache_invalidate((char*)g_shared_region + 32, 8);
  g_worker_ok = (CallRet((char*)g_shared_region + 32) == 21);
  return nullptr;
}
}  // namespace
#endif

int main(int argc, char** argv) {
#if !SH_REAL
  (void)argc; (void)argv;
  printf("signed-shim-test: not Apple arm64\nSE-VERDICT: SKIP not Apple arm64\n");
  return 0;
#else
  char ver[64]; size_t len = sizeof(ver);
  if (sysctlbyname("kern.osproductversion", ver, &len, nullptr, 0) == 0)
    printf("SE-ENV macOS %s pid %d (shim route)\n", ver, (int)getpid());

  if (argc >= 2 && strcmp(argv[1], "--expect-mmap-fail") == 0) {
    void* p = ShimRegion();
    if (p == MAP_FAILED) {
      printf("UNENTITLED-RESULT: shim MAP_JIT mmap refused errno=%d (%s): entitlement is load-bearing\n", errno, strerror(errno));
      return 0;
    }
    printf("UNENTITLED-RESULT: shim MAP_JIT mmap SUCCEEDED: binary is effectively entitled or enforcement is off\n");
    return 4;
  }

  // The region comes from the shim's mmap; nothing here arms F32.
  void* r = ShimRegion();
  if (r == MAP_FAILED) {
    printf("SE-VERDICT: ENV-BROKEN first shim MAP_JIT mmap refused errno=%d (%s): binary not signed with allow-jit?\n", errno, strerror(errno));
    return 3;
  }
  printf("SE-ENV region %p, F32 region count %zu (set by the shim's registry)\n", r, gesher::JitRegionCount());

  // H1: registration came from the shim's mmap, with no JitSetRegionCount call here.
  Report("H1 shim mmap registers the JIT region (service armed)", gesher::JitRegionCount() == 1, false,
         "JitRegionCount()==1 without self-arming");
  // H2: the shim parks a new region in EXECUTE for this thread: a store must fault.
  {
    int sig = 0;
    int f = FaultsInChild([&] { *(volatile uint32_t*)r = kRet; }, &sig);
    char d[48]; snprintf(d, sizeof d, "child signal %d", sig);
    Report("H2 store into a fresh shim region faults (EXEC)", f, true, d);
  }
  // H3: mprotect RWX through the shim opens a write section; RX closes it; code runs.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);
      if (gesher_jit_write_depth() != 1) _exit(2);
      WriteRet(r, 11);
      if (mprotect(r, kSize, kRX) != 0) _exit(3);
      if (gesher_jit_write_depth() != 0) _exit(4);
      sys_icache_invalidate(r, 8);
      if (CallRet(r) != 11) _exit(5);
    }, &child_status);
    char d[64]; snprintf(d, sizeof d, "depth 0->1->0, child status %d", child_status);
    Report("H3 shim mprotect RWX writes, RX executes", ok, false, d);
  }
  // H4: after the shim's RX the store faults again (EXECUTE really restored).
  {
    int sig = 0;
    int f = FaultsInChild([&] {
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);
      if (mprotect(r, kSize, kRX) != 0) _exit(2);
      *(volatile uint32_t*)r = kRet;
    }, &sig);
    char d[48]; snprintf(d, sizeof d, "child signal %d", sig);
    Report("H4 store after shim RX faults", f, true, d);
  }
  // H5: executing while the shim holds the thread in WRITE mode must fault.
  {
    int sig = 0;
    int f = FaultsInChild([&] {
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);
      WriteRet(r, 5);
      sys_icache_invalidate(r, 8);
      (void)CallRet(r);
    }, &sig);
    char d[48]; snprintf(d, sizeof d, "child signal %d", sig);
    Report("H5 exec in shim WRITE mode faults", f, true, d);
  }
  // H6: nested shim sections: an inner RX keeps the thread writable.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);   // outer
      if (mprotect(r, kSize, kRW) != 0) _exit(7);    // inner (W without X also enters)
      WriteRet(r, 13);
      if (mprotect(r, kSize, kRX) != 0) _exit(2);    // inner exit
      if (gesher_jit_write_depth() != 1) _exit(3);
      ((uint32_t*)r)[2] = 0xD503201Fu;               // would fault if inner restored EXEC
      if (mprotect(r, kSize, kRX) != 0) _exit(4);    // outer exit
      if (gesher_jit_write_depth() != 0) _exit(5);
      sys_icache_invalidate(r, 12);
      if (CallRet(r) != 13) _exit(6);
    }, &child_status);
    char d[64]; snprintf(d, sizeof d, "depth 2->1->0, child status %d", child_status);
    Report("H6 nested shim sections: inner RX keeps WRITE", ok, false, d);
  }
  // H7: the shim's mprotect validation refuses what it must, toggling nothing.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      errno = 0;
      if (mprotect(r, kSize, kNone) != -1 || errno != EINVAL) _exit(1);        // PROT_NONE
      errno = 0;
      if (mprotect(r, kSize * 2, kRWX) != -1 || errno != EINVAL) _exit(2);     // overlaps the region's end
      if (gesher_jit_write_depth() != 0) _exit(3);
      const uint64_t before = gesher::JitViolationCount();
      errno = 0;
      if (mprotect(r, kSize, kRX) != -1 || errno != EINVAL) _exit(4);          // unbalanced leave
      if (gesher::JitViolationCount() != before + 1) _exit(5);
      if (gesher_jit_write_depth() != 0) _exit(6);
    }, &child_status);
    char d[80]; snprintf(d, sizeof d, "EINVAL, violation counted, child status %d", child_status);
    Report("H7 shim validation: PROT_NONE, partial range, unbalanced RX refused", ok, false, d);
  }
  // H8: a refused call leaves the thread in EXECUTE (a store still faults).
  {
    int f = FaultsInChild([&] {
      (void)mprotect(r, kSize, kNone);
      (void)mprotect(r, kSize * 2, kRWX);
      *(volatile uint32_t*)r = kRet;
    }, nullptr);
    Report("H8 refused shim mprotect toggles nothing: store still faults", f, true, "EXEC kept");
  }
  // H9: a second region created inside an open shim write section keeps WRITE.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);
      void* r2 = ShimRegion();
      if (r2 == MAP_FAILED) _exit(2);
      WriteRet(r, 17);                               // still writable after the shim created r2
      if (mprotect(r, kSize, kRX) != 0) _exit(3);
      sys_icache_invalidate(r, 8);
      if (CallRet(r) != 17) _exit(4);
      if (gesher::JitRegionCount() != 2) _exit(5);
    }, &child_status);
    char d[64]; snprintf(d, sizeof d, "region count 2, child status %d", child_status);
    Report("H9 second shim mmap inside a write section keeps WRITE", ok, false, d);
  }
  // H10: per-thread, through the shim.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      g_shared_region = r;
      if (mprotect(r, kSize, kRWX) != 0) _exit(1);
      WriteRet(r, 3);
      if (mprotect(r, kSize, kRX) != 0) _exit(4);
      sys_icache_invalidate(r, 8);
      pthread_t th;
      if (pthread_create(&th, nullptr, Worker, nullptr) != 0) _exit(5);
      for (int i = 0; i < 2000; i++) if (CallRet(r) != 3) _exit(2);
      pthread_join(th, nullptr);
      if (!g_worker_ok) _exit(3);
    }, &child_status);
    char d[64]; snprintf(d, sizeof d, "2000 calls, child status %d", child_status);
    Report("H10 per-thread via shim: worker writes while main executes", ok, false, d);
  }
  // H11: munmap through the shim drops the registration; the service goes inert.
  {
    int child_status = 0;
    int ok = SucceedsInChildStatus([&] {
      if (munmap(r, kSize) != 0) _exit(1);
      if (gesher::JitRegionCount() != 0) _exit(2);   // r2 was created in H9's child only
    }, &child_status);
    char d[64]; snprintf(d, sizeof d, "region count 0, child status %d", child_status);
    Report("H11 shim munmap unregisters the region", ok, false, d);
  }

  const char* verdict;
  int rc;
  if (g_enforce_fail) { verdict = "NOT-ENFORCED a must-fault check survived; result does not transfer to the shipping build"; rc = 2; }
  else if (g_logic_fail) { verdict = "F32-DEFECT enforcement holds but a shim-route or F32 logic check failed"; rc = 1; }
  else { verdict = "ENFORCED"; rc = 0; }
  printf("SE-SUMMARY checks=%d enforcement_failures=%d logic_failures=%d\n", g_checks, g_enforce_fail, g_logic_fail);
  printf("SE-VERDICT: %s\n", verdict);
  return rc;
#endif
}
