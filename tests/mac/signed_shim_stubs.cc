// Stubs for mman_darwin.cc's gesher-internal dependencies (file, binder and
// revocable machinery) so the real mman TU links into the signed-shim test
// (tests/mac/signed_shim_test.cc). The anonymous MAP_JIT paths never reach them.
// Compiled with the production include flags (compat/posix/include first).
#include <dlfcn.h>
#include <errno.h>
#include <stddef.h>

#include <memory>

#include "../../compat/posix/src/revocable_internal.h"
#include "../../compat/posix/src/darwin/host_libc.h"

namespace gesher {
namespace host {
// mman_darwin.cc resolves its host entry points through HostDlsym()
// (host_libc.h), whose production definition lives in dlfcn_darwin.cc.
// This test binary defines no gesher dlsym of its own, so the platform
// dlsym is the host one; return it directly (the jit-arena stub's shape).
DlsymFn HostDlsym() { return &::dlsym; }
}  // namespace host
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
