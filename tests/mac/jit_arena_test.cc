// Unit test for the L10 stub arena's registration with the F32 toggle
// service (F54 rewire). Links the real mman_darwin.cc registry and
// jit_toggle.cc service; a fake backend models the per-thread MAP_JIT
// protection and "faults" a write made in EXECUTE mode. The shim's
// mmap/munmap/mprotect in this binary are the production definitions,
// so the arena paths below are the production ones. Exit status 0 =
// every check passed.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>

#include <memory>

#include "../../compat/posix/src/darwin/jit_toggle.h"
#include "../../compat/posix/src/revocable_internal.h"

// --- stubs for mman_darwin.cc's gesher-internal dependencies ---------
// The arena paths never reach the file/binder/revocable machinery;
// these keep the real registry TU linkable on a host.
namespace gesher {
int ErrnoFromHost(unsigned long host_error) { return static_cast<int>(host_error); }
int GetFileStatusFlags(int) { return 0; }
bool IsBinderFd(int) { return false; }
bool BinderFdOwnedHere(int) { return false; }
void SetBinderMapping(int, void*, size_t) {}
bool FdIsRevocable(int) { return false; }
FileOperationLease::FileOperationLease(int) {}
FileOperationLease::~FileOperationLease() {}
int MemfdSharedMapError(int, bool, bool* deny_write, std::shared_ptr<void>*) {
  *deny_write = false;
  return 0;
}
}  // namespace gesher
extern "C" int gesher_errno_from_crt(int crt_errno) { return crt_errno; }
extern "C" void sys_icache_invalidate(void*, size_t) {}

namespace {
int g_failures = 0;
int g_checks = 0;
#define CHECK(cond)                                                      \
  do {                                                                   \
    ++g_checks;                                                          \
    if (!(cond)) {                                                       \
      ++g_failures;                                                      \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond);            \
    }                                                                    \
  } while (0)

// Fake hardware: thread-local protection state and a fault counter.
thread_local int t_writable = 0;  // 1 = WRITE mode (not executable)
thread_local int t_toggles = 0;
void FakeBackend(int enabled) {
  t_writable = enabled ? 0 : 1;
  ++t_toggles;
}
thread_local int t_faults = 0;
void Store() {  // a store into a MAP_JIT region
  if (!t_writable) ++t_faults;
}

constexpr size_t kArenaLen = 0x10000;

void ResetThread() {
  t_writable = 0;
  t_faults = 0;
  t_toggles = 0;
  while (gesher_jit_write_depth() > 0) gesher_jit_write_exit();
  t_toggles = 0;
}

// The arena as EmitStubLocked creates it: an RWX anonymous mapping
// through the shim's mmap (which registers it as a JIT region), then
// the explicit registration. The service must count it and toggle.
void TestArenaRegistration() {
  ResetThread();
  CHECK(gesher::JitRegionCount() == 0);
  void* arena = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(arena != MAP_FAILED);
  CHECK(gesher::JitRegionCount() == 1);  // shim mmap registered it
  CHECK(gesher_register_jit_region(arena, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 1);  // idempotent, no double count
  int before = t_toggles;
  { gesher::ScopedJitWrite write; Store(); }
  CHECK(t_toggles == before + 2);  // WRITE on enter, EXECUTE on exit
  CHECK(t_writable == 0 && t_faults == 0);
  CHECK(munmap(arena, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 0);
}

// The SyncJitRegionCount trap: the count syncs from the registry on
// every registry change. A bare count bump is overwritten by the
// next sync (negative control); a registered arena survives syncs
// and keeps the service live in an arena-only process.
void TestRegistrationSurvivesSync() {
  ResetThread();
  // Negative control: the pre-rewire shape (bare JitSetRegionCount+1).
  gesher::JitSetRegionCount(1);
  void* plain = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(plain != MAP_FAILED);
  CHECK(gesher::JitRegionCount() == 0);  // sync overwrote the bump
  { gesher::ScopedJitWrite write; Store(); }
  CHECK(t_faults == 1);  // inert service: the store faults
  CHECK(munmap(plain, kArenaLen) == 0);
  ResetThread();

  // Registered arena: created outside the shim's JIT path (a plain RW
  // mapping here stands in for any non-shim creation), then registered.
  void* arena = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(arena != MAP_FAILED);
  CHECK(gesher::JitRegionCount() == 0);
  CHECK(gesher_register_jit_region(arena, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 1);
  // A shim JIT region comes and goes; each change syncs the count.
  void* shim_jit = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(shim_jit != MAP_FAILED);
  CHECK(gesher::JitRegionCount() == 2);
  CHECK(munmap(shim_jit, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 1);  // arena survives the sync
  { gesher::ScopedJitWrite write; Store(); }
  CHECK(t_faults == 0);  // arena-only process still toggles
  CHECK(munmap(arena, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 0);
}

// Stub emission nested inside ART's open code-cache write section:
// the rewired emit (ScopedJitWrite) leaves the outer section
// writable; the pre-rewire raw toggle restores EXECUTE and faults
// the outer store (negative control).
void TestNestedEmit() {
  ResetThread();
  void* arena = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(arena != MAP_FAILED);
  CHECK(gesher_register_jit_region(arena, kArenaLen) == 0);

  // Pre-rewire pattern: unconditional restore inside the outer section.
  gesher_jit_write_enter();  // ART opens its section
  FakeBackend(0); Store(); FakeBackend(1);  // raw stub emit
  Store();  // ART's next store
  CHECK(t_faults == 1);  // control: the old pattern faults (detected)
  gesher_jit_write_exit();
  ResetThread();

  // Rewired emit.
  gesher_jit_write_enter();
  { gesher::ScopedJitWrite write; Store(); }  // stub emit
  CHECK(t_writable == 1);  // outer section still writable
  Store();
  CHECK(t_faults == 0);
  gesher_jit_write_exit();
  CHECK(t_writable == 0);
  CHECK(munmap(arena, kArenaLen) == 0);
}

// Registration makes mprotect over the arena route through the
// service (range classification sees the region).
void TestMprotectRouting() {
  ResetThread();
  void* arena = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(arena != MAP_FAILED);
  CHECK(gesher_register_jit_region(arena, kArenaLen) == 0);
  // Leaving write mode with no open section is an imbalance: rejected.
  CHECK(mprotect(arena, kArenaLen, PROT_READ | PROT_EXEC) == -1 && errno == EINVAL);
  CHECK(mprotect(arena, kArenaLen, PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
  CHECK(t_writable == 1);
  CHECK(mprotect(arena, kArenaLen, PROT_READ | PROT_EXEC) == 0);
  CHECK(t_writable == 0);
  // A range spilling past the arena is partial JIT: rejected loudly.
  CHECK(mprotect(arena, kArenaLen + 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) == -1 &&
        errno == EINVAL);
  CHECK(munmap(arena, kArenaLen) == 0);
}

void TestRegisterValidation() {
  ResetThread();
  void* arena = mmap(nullptr, kArenaLen, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(arena != MAP_FAILED);
  CHECK(gesher_register_jit_region(nullptr, kArenaLen) == -1 && errno == EINVAL);
  CHECK(gesher_register_jit_region(arena, 0) == -1 && errno == EINVAL);
  CHECK(gesher_register_jit_region(static_cast<char*>(arena) + 1, kArenaLen) == -1 &&
        errno == EINVAL);
  CHECK(gesher::JitRegionCount() == 0);
  CHECK(gesher_register_jit_region(arena, kArenaLen) == 0);
  // Overlapping a different range of the registered arena: rejected.
  CHECK(gesher_register_jit_region(arena, 0x1000) == -1 && errno == EINVAL);
  CHECK(gesher::JitRegionCount() == 1);
  CHECK(munmap(arena, kArenaLen) == 0);
  CHECK(gesher::JitRegionCount() == 0);
}
}  // namespace

int main() {
  gesher::JitSetBackend(FakeBackend);
  TestArenaRegistration();
  TestRegistrationSurvivesSync();
  TestNestedEmit();
  TestMprotectRouting();
  TestRegisterValidation();
  printf("jit_arena_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
