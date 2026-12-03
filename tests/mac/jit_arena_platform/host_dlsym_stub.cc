// Host-test platform stub: mman_darwin.cc resolves host symbols
// through gesher::host::HostDlsym() (host_libc.h), whose production
// definition in dlfcn_darwin.cc bootstraps libSystem's dlsym by
// parsing dyld's export trie -- Darwin-only machinery that cannot
// compile on a Linux host (<mach-o/dyld.h>). On the Linux test host
// the real ::dlsym is the correct bootstrap: this exe does not
// define dlsym itself, so there is no self-binding to avoid, and
// Resolve's RTLD_NEXT lookups still find libhost_mmap_shim's mmap
// interposer first, exactly as the pre-F66 unqualified-dlsym path
// did. Test-only; the Darwin build never sees it.
#include <dlfcn.h>

namespace gesher {
namespace host {

using DlsymFn = void* (*)(void*, const char*);

DlsymFn HostDlsym() { return &::dlsym; }

}  // namespace host
}  // namespace gesher
