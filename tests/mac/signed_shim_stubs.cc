// Stubs for mman_darwin.cc's gesher-internal dependencies (file, binder and
// revocable machinery) so the real mman TU links into the signed-shim test
// (tests/mac/signed_shim_test.cc). The anonymous MAP_JIT paths never reach them.
// Compiled with the production include flags (compat/posix/include first).
#include <errno.h>
#include <stddef.h>

#include <memory>

#include "../../compat/posix/src/revocable_internal.h"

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
