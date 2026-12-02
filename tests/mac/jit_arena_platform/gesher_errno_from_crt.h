// Host-test platform stub: mman_darwin.cc's internal.h calls
// gesher_errno_from_crt, declared by the shim's <errno.h> in the
// Darwin build. The host test compiles against the host <errno.h>
// (the shim include dir rides as -idirafter), so the declaration is
// force-included from here; the identity definition lives in
// jit_arena_test.cc.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif
int gesher_errno_from_crt(int crt_errno);
#ifdef __cplusplus
}
#endif
