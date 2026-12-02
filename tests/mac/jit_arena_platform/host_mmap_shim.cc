// Host-test platform shim: mman_darwin.cc passes Darwin host flag
// values to host::mmap (MAP_ANON 0x1000, MAP_JIT 0x0800). On a Linux
// host those bits mean MAP_GROWSDOWN/MAP_32BIT, so this interposer -
// found first by the TU's dlsym(RTLD_NEXT, "mmap") - translates them
// to the Linux equivalents and forwards. Test-only; the Darwin build
// never sees it.
#include <dlfcn.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/types.h>

extern "C" void* mmap(void* addr, size_t length, int prot, int flags, int fd, off_t offset) {
  using Fn = void* (*)(void*, size_t, int, int, int, off_t);
  static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "mmap"));
  constexpr int kDarwinMapAnon = 0x1000;
  constexpr int kDarwinMapJit = 0x0800;
  int host_flags = flags & ~(kDarwinMapAnon | kDarwinMapJit);
  if (flags & kDarwinMapAnon) host_flags |= MAP_ANONYMOUS;
  return real(addr, length, prot, host_flags, fd, offset);
}
