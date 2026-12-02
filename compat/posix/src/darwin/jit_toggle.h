// gesher-base: the one owner of the MAP_JIT write-protect toggle (F32).
//
// pthread_jit_write_protect_np flips EVERY MAP_JIT region for the calling
// thread. Independent togglers (ART's code-cache writes, the L10 stub
// arena, the mman shim's mprotect) therefore cannot each restore EXECUTE
// when they finish: an inner restore inside an outer write section makes
// the outer section's next store fault. This service counts write
// sections per thread; only the 0->1 enter makes the thread writable and
// only the 1->0 exit makes it executable again.
//
// Everything here is host-independent logic (the one host call goes
// through a replaceable backend) so tests/mac/jit_toggle_test.cc can run
// it on any machine.
#ifndef GESHER_COMPAT_POSIX_DARWIN_JIT_TOGGLE_H_
#define GESHER_COMPAT_POSIX_DARWIN_JIT_TOGGLE_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// C entry points for ART's runtime code (ScopedCodeCacheWrite). Enter
// returns 0. Exit returns 0, or -1 when this thread has no open write
// section (unbalanced; the violation is counted, nothing is toggled).
int gesher_jit_write_enter(void);
int gesher_jit_write_exit(void);
// Open write sections on the calling thread.
uint32_t gesher_jit_write_depth(void);

// Registers an externally created MAP_JIT region (the L10 stub arena)
// with the mman layer's mapping registry, so the live-region count and
// mprotect range classification include it. The count syncs from that
// registry on every registry change, so a bare count bump here would
// be overwritten by the next sync and the region would drop out of
// the count (the service goes inert at zero and writes fault).
// Idempotent for a region the shim's mmap already registered (it
// registers RWX anonymous mappings as JIT regions). Returns 0, or -1
// with errno EINVAL for a null, misaligned or overlapping range.
// Implemented by the mman layer (mman_darwin.cc), which owns the
// registry; declared here with the rest of the toggle service's C API.
int gesher_register_jit_region(void* base, size_t length);

#ifdef __cplusplus
}  // extern "C"

#include <vector>

namespace gesher {

// Host toggle: enabled=1 -> EXECUTE (not writable), 0 -> WRITE (not
// executable), for the calling thread. Production: pthread_jit_write_protect_np.
using JitProtectFn = void (*)(int enabled);
void JitSetBackend(JitProtectFn fn);  // nullptr restores the host default

// Number of live MAP_JIT regions (the registry keeps it current). While
// it is zero the service is inert: depth is still counted but the host
// is never called (probe and P1 configs run with -Xusejit:false).
void JitSetRegionCount(size_t regions);
size_t JitRegionCount();

// Unbalanced exits seen since start (detectable misuse).
uint64_t JitViolationCount();

// Brings a newly created MAP_JIT region to EXECUTE without clobbering an
// open write section of this thread.
void JitRegionCreated();

class ScopedJitWrite {
 public:
  ScopedJitWrite() { gesher_jit_write_enter(); }
  ~ScopedJitWrite() { gesher_jit_write_exit(); }
  ScopedJitWrite(const ScopedJitWrite&) = delete;
  ScopedJitWrite& operator=(const ScopedJitWrite&) = delete;
};

// mprotect on a JIT region: WRITE (RWX, or W without X) enters write
// mode; no WRITE (RX / EXEC / R) leaves it. PROT_NONE is rejected.
enum class JitProt { kEnterWrite, kLeaveWrite, kInvalid };
JitProt JitClassifyProt(int prot);  // Linux PROT_* values

// Range validation against a registry snapshot.
struct JitRange {
  uintptr_t base;
  size_t length;
  bool jit;
};
enum class JitRangeKind {
  kNotJit,       // touches no JIT region: host mprotect path, unchanged
  kWholeInJit,   // wholly inside exactly one JIT region
  kPartialJit,   // overlaps a JIT region without lying wholly inside it
  kUnknown,      // addr..+len is not mapped at all (ENOMEM on Linux)
};
// `regions` is sorted by base and non-overlapping. Range must be non-empty.
JitRangeKind JitClassifyRange(const std::vector<JitRange>& regions, uintptr_t addr, size_t length);

// Placement check for one code-cache allocation attempt: the data
// mapping must end at or below the code mapping and the distance from
// the data begin to the code END must be under `margin` (ART's margin is
// below 1 GiB, far inside the uint32 CodeInfo offset). Also rejects
// address overflow and zero sizes.
bool JitPlacementFits(uintptr_t data_begin, size_t data_capacity, uintptr_t code_begin,
                      size_t code_capacity, uint64_t margin);

}  // namespace gesher
#endif  // __cplusplus
#endif  // GESHER_COMPAT_POSIX_DARWIN_JIT_TOGGLE_H_
