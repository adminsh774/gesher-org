#!/usr/bin/env python3
"""Builds and runs tests/mac/jit_toggle_test.cc against the shim's real
jit_toggle.cc (host-independent logic; fake MAP_JIT backend)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    cxx = os.environ.get("CXX", "c++").split()
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "jit_toggle_test"
        subprocess.run(cxx + ["-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                              str(ROOT / "tests/mac/jit_toggle_test.cc"),
                              str(ROOT / "compat/posix/src/darwin/jit_toggle.cc"),
                              "-o", str(exe)], check=True, timeout=300)
        result = subprocess.run([str(exe)], timeout=60)
        print("jit_toggle_test exit code:", result.returncode)
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
