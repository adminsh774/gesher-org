#!/usr/bin/env python3
"""Builds and runs tests/mac/tls_register_test.cc against the real
native TLS wrapper (arm64_runtime_native.cc) and TLS allocator
(tls.cc), with the fork-set stub under tests/mac/tls_register_platform."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    cxx = os.environ.get("CXX", "c++").split()
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "tls_register_test"
        subprocess.run(cxx + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                              "-I", str(ROOT / "tests/mac/tls_register_platform"),
                              "-I", str(ROOT / "compat/arm64/include"),
                              "-I", str(ROOT / "compat/elf"),
                              str(ROOT / "tests/mac/tls_register_test.cc"),
                              str(ROOT / "compat/arm64/arm64_runtime_native.cc"),
                              str(ROOT / "compat/elf/tls.cc"),
                              "-pthread", "-o", str(exe)], check=True, timeout=300)
        result = subprocess.run([str(exe)], timeout=60)
        print("tls_register_test exit code:", result.returncode)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
