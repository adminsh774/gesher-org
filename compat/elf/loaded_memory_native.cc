// gesher: memory calls of loaded code, native arm64 (macOS).
//
// On Windows the loader rewrites x86-64 code (%fs accesses, raw `syscall`
// instructions) the first time a page runs, so the bionic shim's
// mmap/mprotect/munmap/msync go through the loader (fs_rewrite.cc), which also
// keeps its bookkeeping of such pages and of file mappings gesher-base cannot
// place. On macOS arm64 the guest architecture is the host's: no code is
// rewritten, nothing waits for a first execution, and every file mapping is
// placed by gesher-base's own mmap (mman_darwin.cc). These entry points keep
// the contract of elf_loader.h and so reduce to gesher-base's calls, plus the
// two things the contract still promises on every platform:
//
//   * WatchCodeWrites: `watch` runs, on the caller's thread and before the
//     change, when loaded code is about to make memory in the watched range
//     writable (mprotect with PROT_WRITE, or MAP_FIXED over it): the ART symbol
//     layer's inline-hook patching (compat/bionic/art_shim.cc).
//   * SetRawSyscallHandler: kept for the shim to install. An arm64 `svc` is not
//     trapped by the loader, so the handler is never called here;
//     ProtectLoadedMemory and MapLoadedMemory take `raw_syscall` only to
//     mirror the Windows signature.
//     A Darwin reader of the installed handler must read g_raw_syscall below;
//     nothing on this platform calls it.
#include <gesher/elf_loader.h>

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>

#include <atomic>

namespace gesher::elf {
namespace {

std::atomic<RawSyscallHandler> g_raw_syscall{nullptr};

std::atomic<CodeWriteWatch> g_code_write_watch{nullptr};
std::atomic<uintptr_t> g_code_write_lo{0}, g_code_write_hi{0};

// The watch, if [start, start + len) overlaps the watched range.
void NotifyCodeWrite(uintptr_t start, size_t len) {
  const CodeWriteWatch watch = g_code_write_watch.load(std::memory_order_acquire);
  if (watch == nullptr || len == 0) return;
  const uintptr_t lo = g_code_write_lo.load(std::memory_order_relaxed);
  const uintptr_t hi = g_code_write_hi.load(std::memory_order_relaxed);
  const uintptr_t end = len > UINTPTR_MAX - start ? UINTPTR_MAX : start + len;
  if (start < hi && end > lo) watch();
}

}  // namespace

void SetRawSyscallHandler(RawSyscallHandler handler) {
  g_raw_syscall.store(handler, std::memory_order_release);
}

void WatchCodeWrites(uintptr_t lo, uintptr_t hi, CodeWriteWatch watch) {
  g_code_write_watch.store(nullptr, std::memory_order_release);
  g_code_write_lo.store(lo, std::memory_order_relaxed);
  g_code_write_hi.store(hi, std::memory_order_relaxed);
  g_code_write_watch.store(watch, std::memory_order_release);
}

int ProtectLoadedMemory(void* addr, size_t len, int prot, bool /*raw_syscall*/) {
  if ((prot & PROT_WRITE) != 0) NotifyCodeWrite(reinterpret_cast<uintptr_t>(addr), len);
  return mprotect(addr, len, prot);
}

void* MapLoadedMemory(void* addr, size_t len, int prot, int flags, int fd, int64_t offset,
                      bool /*raw_syscall*/) {
  // MAP_FIXED over the range replaces its pages: a write to them as far as an
  // inline hook is concerned (MAP_FIXED_NOREPLACE never replaces).
  if ((flags & MAP_FIXED) != 0 && (flags & MAP_FIXED_NOREPLACE) == 0) {
    NotifyCodeWrite(reinterpret_cast<uintptr_t>(addr), len);
  }
  return mmap(addr, len, prot, flags, fd, static_cast<off_t>(offset));
}

int UnmapLoadedMemory(void* addr, size_t len) { return munmap(addr, len); }

int SyncLoadedMemory(void* addr, size_t len, int flags) { return msync(addr, len, flags); }

}  // namespace gesher::elf
