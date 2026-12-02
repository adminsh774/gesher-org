// gesher-base: depth-counted MAP_JIT toggle service (see jit_toggle.h).
#include "jit_toggle.h"

#include <atomic>

extern "C" void pthread_jit_write_protect_np(int enabled);

namespace gesher {
namespace {

void HostProtect(int enabled) {
#if defined(__APPLE__) && defined(__aarch64__)
  pthread_jit_write_protect_np(enabled);
#else
  (void)enabled;  // non-Apple-silicon builds (host tests) install a backend
#endif
}

std::atomic<JitProtectFn> g_backend{&HostProtect};
std::atomic<size_t> g_regions{0};
std::atomic<uint64_t> g_violations{0};
thread_local uint32_t t_depth = 0;

void Apply(int enabled) {
  if (g_regions.load(std::memory_order_acquire) == 0) return;  // inert without a region
  g_backend.load(std::memory_order_acquire)(enabled);
}

}  // namespace

void JitSetBackend(JitProtectFn fn) {
  g_backend.store(fn != nullptr ? fn : &HostProtect, std::memory_order_release);
}
void JitSetRegionCount(size_t regions) { g_regions.store(regions, std::memory_order_release); }
size_t JitRegionCount() { return g_regions.load(std::memory_order_acquire); }
uint64_t JitViolationCount() { return g_violations.load(std::memory_order_relaxed); }

void JitRegionCreated() {
  // A new region starts executable; inside an open write section the
  // thread is already in write mode and must stay there.
  if (t_depth == 0) Apply(1);
}

JitProt JitClassifyProt(int prot) {
  constexpr int kRead = 1, kWrite = 2, kExec = 4;
  if ((prot & (kRead | kWrite | kExec)) == 0) return JitProt::kInvalid;
  if (prot & kWrite) return JitProt::kEnterWrite;
  return JitProt::kLeaveWrite;
}

JitRangeKind JitClassifyRange(const std::vector<JitRange>& regions, uintptr_t addr, size_t length) {
  if (length == 0 || addr + length < addr) return JitRangeKind::kUnknown;
  const uintptr_t end = addr + length;
  bool touches_jit = false;
  bool whole_jit = false;
  uintptr_t covered = addr;
  for (const JitRange& region : regions) {
    const uintptr_t region_end = region.base + region.length;
    if (region_end <= addr || region.base >= end) continue;
    if (region.jit) {
      touches_jit = true;
      if (region.base <= addr && region_end >= end) whole_jit = true;
    }
    // No early exit at a gap: a JIT region past the gap still makes the
    // range touch JIT, and the shim must route it through the service.
    if (region_end > covered) covered = region_end;
  }
  if (touches_jit) return whole_jit ? JitRangeKind::kWholeInJit : JitRangeKind::kPartialJit;
  (void)covered;  // gaps in non-JIT ranges are the host mprotect's ENOMEM to report
  return JitRangeKind::kNotJit;
}

bool JitPlacementFits(uintptr_t data_begin, size_t data_capacity, uintptr_t code_begin,
                      size_t code_capacity, uint64_t margin) {
  if (data_capacity == 0 || code_capacity == 0) return false;
  if (data_begin + data_capacity < data_begin) return false;
  if (code_begin + code_capacity < code_begin) return false;
  if (data_begin + data_capacity > code_begin) return false;  // data must sit below code
  const uint64_t distance = (code_begin + code_capacity) - data_begin;
  if (distance >= margin) return false;
  return margin <= UINT32_MAX;  // the offset field is uint32
}

}  // namespace gesher

extern "C" {

int gesher_jit_write_enter(void) {
  using namespace gesher;
  if (t_depth++ == 0) Apply(0);
  return 0;
}

int gesher_jit_write_exit(void) {
  using namespace gesher;
  if (t_depth == 0) {
    g_violations.fetch_add(1, std::memory_order_relaxed);
    return -1;
  }
  if (--t_depth == 0) Apply(1);
  return 0;
}

uint32_t gesher_jit_write_depth(void) { return gesher::t_depth; }

}  // extern "C"
