#!/usr/bin/env python3
"""Builds and runs tests/mac/jit_arena_test.cc against the real
mman_darwin.cc registry and jit_toggle.cc service (F54 arena rewire).

The Darwin mman TU compiles on a Linux host with __APPLE__ defined
(its Apple branches are the production ones) and the shim include
dir riding as -idirafter, so host headers win and only <gesher/...>
headers come from the shim; the one shim-errno declaration that
loses to the host <errno.h> is force-included from
tests/mac/jit_arena_platform. The mman TU compiles without -Werror:
its warnings on a Linux host are shim/glibc header artefacts, not
Darwin-build diagnostics (the Darwin build keeps its own flags).
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    cxx = os.environ.get("CXX", "c++").split()
    common = ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra",
              "-D__APPLE__", "-D_GNU_SOURCE",
              "-include", str(ROOT / "tests/mac/jit_arena_platform/gesher_errno_from_crt.h"),
              "-idirafter", str(ROOT / "compat/posix/include"),
              "-I", str(ROOT / "compat/posix/src")]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        mman_obj = tmp / "mman_darwin.o"
        subprocess.run(cxx + common + ["-c",
                                       str(ROOT / "compat/posix/src/darwin/mman_darwin.cc"),
                                       "-o", str(mman_obj)], check=True, timeout=300)
        # mman_darwin resolves host symbols through host::HostDlsym
        # (host_libc.h), defined in dlfcn_darwin.cc since the F66
        # bootstrap. That TU is Darwin-only (<mach-o/dyld.h>), so
        # the Linux test host links a stub returning the real
        # ::dlsym instead (see host_dlsym_stub.cc).
        dlfcn_obj = tmp / "host_dlsym_stub.o"
        subprocess.run(cxx + common + ["-Werror", "-c",
                                       str(ROOT / "tests/mac/jit_arena_platform/host_dlsym_stub.cc"),
                                       "-o", str(dlfcn_obj)], check=True, timeout=300)
        # Interposer translating Darwin host mmap flags for a Linux
        # host (see host_mmap_shim.cc); RTLD_NEXT finds it before libc.
        subprocess.run(cxx + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                              "-shared", "-fPIC",
                              str(ROOT / "tests/mac/jit_arena_platform/host_mmap_shim.cc"),
                              "-ldl", "-o", str(tmp / "libhost_mmap_shim.so")],
                       check=True, timeout=300)
        exe = tmp / "jit_arena_test"
        subprocess.run(cxx + common + ["-Werror",
                                       str(ROOT / "tests/mac/jit_arena_test.cc"),
                                       str(ROOT / "compat/posix/src/darwin/jit_toggle.cc"),
                                       str(mman_obj), str(dlfcn_obj), "-ldl", "-pthread",
                                       # --no-as-needed: the exe defines mmap
                                       # itself, so the linker would drop
                                       # the interposer as unneeded.
                                       "-Wl,--no-as-needed",
                                       "-L", str(tmp), "-lhost_mmap_shim",
                                       "-Wl,--as-needed",
                                       "-Wl,-rpath,$ORIGIN",
                                       "-o", str(exe)], check=True, timeout=300)
        result = subprocess.run([str(exe)], timeout=60)
        print("jit_arena_test exit code:", result.returncode)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
