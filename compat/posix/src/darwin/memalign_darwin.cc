// gesher-base: aligned allocation on Darwin. The host allocator's
// aligned memory is freeable by the host free, so these forward.
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include "../internal.h"
#include "host_libc.h"

extern "C" {

int posix_memalign(void** memptr, size_t alignment, size_t size) {
  if (memptr == nullptr) return EINVAL;
  if (alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0) return EINVAL;
  using Fn = int (*)(void**, size_t, size_t);
  static Fn fn = gesher::host::Resolve<Fn>("posix_memalign");
  int result = fn(memptr, alignment, size);
  return result == 0 ? 0 : gesher::ErrnoFromHost(result);
}

void* aligned_alloc(size_t alignment, size_t size) {
  void* ptr = nullptr;
  if (posix_memalign(&ptr, alignment, size) != 0) return nullptr;
  return ptr;
}

void* memalign(size_t alignment, size_t size) {
  void* ptr = nullptr;
  if (posix_memalign(&ptr, alignment, size) != 0) return nullptr;
  return ptr;
}

void* valloc(size_t size) {
  void* ptr = nullptr;
  if (posix_memalign(&ptr, static_cast<size_t>(getpagesize()), size) != 0) return nullptr;
  return ptr;
}

void* pvalloc(size_t size) {
  size_t page = static_cast<size_t>(getpagesize());
  size_t rounded = (size + page - 1) & ~(page - 1);
  return valloc(rounded);
}

}  // extern "C"
