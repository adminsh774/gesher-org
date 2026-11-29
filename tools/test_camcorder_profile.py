#!/usr/bin/env python3
"""Build and run the CamcorderProfile resolution unit test on the host.

Compiles the production compat/media/camcorder_profile.cc with
tests/media/camcorder_profile_test.cc (#647) and requires its PASS line.
--sanitize adds UBSan/ASan.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    flags = ["-std=c++23", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT)]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    with tempfile.TemporaryDirectory(prefix="gesher-camcorder-profile-") as tmp:
        executable = Path(tmp) / "camcorder_profile_test"
        subprocess.run(shlex.split(args.cxx) + flags + [
            str(ROOT / "tests/media/camcorder_profile_test.cc"),
            str(ROOT / "compat/media/camcorder_profile.cc"),
            "-o", str(executable)], check=True, timeout=180)
        result = subprocess.run([str(executable)], check=False, timeout=60,
                                capture_output=True, text=True)
        print(result.stdout, end="")
        print(result.stderr, end="")
        if result.returncode != 0 or "PASS media_camcorder_profile_test" not in result.stdout:
            print(f"FAIL camcorder profile unit test (exit {result.returncode})")
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
