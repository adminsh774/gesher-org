#!/usr/bin/env python3
"""Run the AF_UNIX SOCK_SEQPACKET contract (roadmap N44) against Linux.

tests/native/unix_seqpacket_contract.inc is the contract that
tests/native/unix_seqpacket_test.c runs on Gesher (an Android library through
the bionic shim and gesher-base's socket layer, on Windows CI). Compiling the
same file natively and running it on a Linux host shows that every assertion
is Linux's behaviour. This does not exercise Gesher: the Windows track
(tests/windows/tracks/40-native-libs.ps1) runs the production path.
"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent

MAIN = r"""
#define _GNU_SOURCE 1
#include <stdio.h>
static int assertions, failures;
static void check(const char* name, int ok) {
  ++assertions;
  printf("  %-72s %s\n", name, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}
static int seqpacket_rights_available(void) { return 1; }
#define SEQPACKET_FORK 1
#include "unix_seqpacket_contract.inc"
int main(void) {
  seqpacket_contract();
  printf("linux-reference: %d assertions, %d failures\n", assertions, failures);
  return failures ? 1 : 0;
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    if not sys.platform.startswith("linux"):
        print("SKIP linux-reference: needs a Linux host", flush=True)
        return 0
    with tempfile.TemporaryDirectory(prefix="gesher-seqpacket-") as temporary:
        folder = Path(temporary)
        source = folder / "unix_seqpacket_linux_reference.c"
        executable = folder / "unix_seqpacket_linux_reference"
        source.write_text(MAIN, encoding="utf-8")
        command = shlex.split(args.cc) + [
            "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-I", str(ROOT / "tests/native"), str(source), "-o", str(executable),
        ]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True, timeout=120)
        # Output streams as it is produced, so a hang still shows the last check.
        try:
            result = subprocess.run([str(executable)], timeout=120)
        except subprocess.TimeoutExpired:
            print("FAIL linux-reference: timed out", flush=True)
            return 1
        if result.returncode:
            print("FAIL linux-reference", flush=True)
            return 1
        print("PASS linux-reference", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
