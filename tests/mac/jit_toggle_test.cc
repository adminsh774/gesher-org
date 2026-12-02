// Unit test for the depth-counted MAP_JIT toggle service (F32). Host
// independent: a fake backend models the per-thread MAP_JIT protection
// and "faults" a write made in EXECUTE mode, exactly what the hardware
// does. Exit status 0 = every check passed.
#include <stdint.h>
#include <stdio.h>

#include <vector>

#include "../../compat/posix/src/darwin/jit_toggle.h"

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

// The PRE-FIX pattern: every owner restores EXECUTE unconditionally.
struct NaiveOwner {
  void Write() {
    FakeBackend(0);
    Store();
    FakeBackend(1);  // unconditional restore
  }
};

void Reset() {
  t_writable = 0;
  t_faults = 0;
  t_toggles = 0;
  while (gesher_jit_write_depth() > 0) gesher_jit_write_exit();
}

void TestInertWithoutRegion() {
  gesher::JitSetBackend(FakeBackend);
  gesher::JitSetRegionCount(0);
  Reset();
  gesher_jit_write_enter();
  gesher_jit_write_exit();
  CHECK(t_toggles == 0);
  CHECK(gesher_jit_write_depth() == 0);
}

// Two simulated owners (ART code-cache section, L10 stub arena) in every
// interleaving of enter/exit orders.
void TestNestedAndInterleaved() {
  gesher::JitSetRegionCount(1);
  Reset();
  // art encloses arena
  gesher_jit_write_enter();          // ART
  CHECK(t_writable == 1);
  { gesher::ScopedJitWrite arena; Store(); }  // arena stub write nested
  CHECK(t_writable == 1);            // still writable for ART
  Store();                           // ART's next store must not fault
  gesher_jit_write_exit();
  CHECK(t_writable == 0 && t_faults == 0);
  // arena encloses ART
  { gesher::ScopedJitWrite arena;
    gesher_jit_write_enter(); Store(); gesher_jit_write_exit();
    CHECK(t_writable == 1); Store(); }
  CHECK(t_writable == 0 && t_faults == 0);
  // interleaved (non-LIFO): A enter, B enter, A exit, B store, B exit
  gesher_jit_write_enter(); gesher_jit_write_enter();
  gesher_jit_write_exit(); Store(); CHECK(t_writable == 1);
  gesher_jit_write_exit();
  CHECK(t_writable == 0 && t_faults == 0 && gesher_jit_write_depth() == 0);
  // only 0->1 and 1->0 reach the host
  Reset();
  gesher_jit_write_enter(); gesher_jit_write_enter(); gesher_jit_write_enter();
  gesher_jit_write_exit(); gesher_jit_write_exit(); gesher_jit_write_exit();
  CHECK(t_toggles == 2);
  // a region created inside an open section must not drop write mode
  Reset();
  gesher_jit_write_enter();
  gesher::JitRegionCreated();
  CHECK(t_writable == 1);
  gesher_jit_write_exit();
  gesher::JitRegionCreated();
  CHECK(t_writable == 0);
}

void TestNegativeControl() {
  // The pre-fix unconditional-restore pattern must FAIL the same
  // interleaving: the inner owner restores EXECUTE inside the outer section.
  Reset();
  NaiveOwner arena;
  FakeBackend(0);   // ART opens its write section
  arena.Write();    // stub write restores EXECUTE unconditionally
  Store();          // ART's next store
  FakeBackend(1);
  CHECK(t_faults == 1);  // control: the old pattern faults (detected)
  Reset();
}

void TestUnbalanced() {
  Reset();
  uint64_t before = gesher::JitViolationCount();
  CHECK(gesher_jit_write_exit() == -1);
  CHECK(gesher::JitViolationCount() == before + 1);
  CHECK(gesher_jit_write_depth() == 0 && t_toggles == 0);
  gesher_jit_write_enter();
  CHECK(gesher_jit_write_exit() == 0);
  CHECK(gesher_jit_write_exit() == -1);
  CHECK(gesher::JitViolationCount() == before + 2);
}

void TestProtMatrix() {
  using gesher::JitProt;
  const int R = 1, W = 2, X = 4;
  CHECK(gesher::JitClassifyProt(R | W | X) == JitProt::kEnterWrite);
  CHECK(gesher::JitClassifyProt(R | W) == JitProt::kEnterWrite);
  CHECK(gesher::JitClassifyProt(W) == JitProt::kEnterWrite);
  CHECK(gesher::JitClassifyProt(W | X) == JitProt::kEnterWrite);
  CHECK(gesher::JitClassifyProt(R | X) == JitProt::kLeaveWrite);
  CHECK(gesher::JitClassifyProt(X) == JitProt::kLeaveWrite);
  CHECK(gesher::JitClassifyProt(R) == JitProt::kLeaveWrite);
  CHECK(gesher::JitClassifyProt(0) == JitProt::kInvalid);
}

void TestRanges() {
  using gesher::JitRangeKind;
  std::vector<gesher::JitRange> r = {
      {0x10000, 0x4000, false}, {0x20000, 0x8000, true}, {0x28000, 0x4000, false}};
  CHECK(gesher::JitClassifyRange(r, 0x20000, 0x8000) == JitRangeKind::kWholeInJit);
  CHECK(gesher::JitClassifyRange(r, 0x21000, 0x1000) == JitRangeKind::kWholeInJit);
  CHECK(gesher::JitClassifyRange(r, 0x27000, 0x2000) == JitRangeKind::kPartialJit);  // spills out
  CHECK(gesher::JitClassifyRange(r, 0x1f000, 0x2000) == JitRangeKind::kPartialJit);  // spills in
  CHECK(gesher::JitClassifyRange(r, 0x1f000, 0x20000) == JitRangeKind::kPartialJit);
  CHECK(gesher::JitClassifyRange(r, 0x14000, 0xC000) == JitRangeKind::kNotJit);  // the gap itself
  // A gap before a later non-JIT region must not hide the JIT region
  // behind it (F32-1: the scan used to stop at the first gap).
  std::vector<gesher::JitRange> g = {{0x10000, 0x4000, false},
                                     {0x18000, 0x4000, false},
                                     {0x20000, 0x8000, true}};
  CHECK(gesher::JitClassifyRange(g, 0x10000, 0x18000) == JitRangeKind::kPartialJit);
  CHECK(gesher::JitClassifyRange(g, 0x10000, 0xC000) == JitRangeKind::kNotJit);
  CHECK(gesher::JitClassifyRange(r, 0x10000, 0x4000) == JitRangeKind::kNotJit);
  CHECK(gesher::JitClassifyRange(r, 0x40000, 0x1000) == JitRangeKind::kNotJit);  // host reports
  CHECK(gesher::JitClassifyRange(r, 0x20000, 0) == JitRangeKind::kUnknown);
}

void TestPlacement() {
  const uint64_t kMargin = 1ull << 30;
  const uintptr_t code = 0x300000000ull;
  CHECK(gesher::JitPlacementFits(code - 0x4000000, 0x4000000, code, 0x4000000, kMargin));
  CHECK(!gesher::JitPlacementFits(code - 0x4000000, 0x4000000, code, 0x4000000, 0x7000000));
  // data above code
  CHECK(!gesher::JitPlacementFits(code + 0x1000, 0x1000, code, 0x4000000, kMargin));
  // data overlaps code start
  CHECK(!gesher::JitPlacementFits(code - 0x1000, 0x2000, code, 0x4000000, kMargin));
  // 4+ GiB apart: the silent-truncation case
  CHECK(!gesher::JitPlacementFits(code - (5ull << 30), 0x4000000, code, 0x4000000, kMargin));
  // distance counted to the code END
  CHECK(!gesher::JitPlacementFits(code - (1ull << 30) + 0x1000, 0x1000, code, 0x4000000, kMargin));
  // margin larger than uint32 is refused outright
  CHECK(!gesher::JitPlacementFits(code - 0x4000000, 0x4000000, code, 0x4000000, 1ull << 33));
  CHECK(!gesher::JitPlacementFits(0, 0, code, 0x1000, kMargin));
  CHECK(!gesher::JitPlacementFits(UINTPTR_MAX - 8, 0x1000, code, 0x1000, kMargin));
}
}  // namespace

int main() {
  TestInertWithoutRegion();
  TestNestedAndInterleaved();
  TestNegativeControl();
  TestUnbalanced();
  TestProtMatrix();
  TestRanges();
  TestPlacement();
  printf("jit_toggle_test: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
