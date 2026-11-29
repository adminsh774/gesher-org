#!/usr/bin/env python3
"""Run the blocking record-lock contract (roadmap N36) against Linux.

tests/native/record_lock_wait_contract.inc is the contract that
tests/native/record_lock_wait_test.c runs on Gesher (an Android library through
the bionic shim, on Windows CI, with its cross-process roles started as
separate loader processes). Compiled natively here, with the roles forked,
every assertion is Linux's behaviour. RECORD_LOCK_FIFO stays undefined: Linux
does not promise arrival order among waiters. This does not exercise Gesher.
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
#include <sys/wait.h>
static int assertions, failures;
static void check(const char* name, int ok) {
  ++assertions;
  printf("  %-72s %s\n", name, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}
#include "record_lock_wait_contract.inc"
static int pair(const char* first, const char* second, const char* dir) {
  int bad = 0;
  const char* roles[2] = {first, second};
  pid_t children[2];
  for (int i = 0; i < 2; ++i) {
    children[i] = fork();
    if (children[i] == 0) {
      failures = 0;
      record_lock_role(roles[i], dir);
      _exit(failures ? 1 : 0);
    }
  }
  for (int i = 0; i < 2; ++i) {
    int status = 0;
    waitpid(children[i], &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) bad = 1;
  }
  return bad;
}
#include <sys/stat.h>
int main(int argc, char** argv) {
  record_lock_contract();
  if (argc > 1) {
    static const char* const pairs[][2] = {
        {"holder", "waiter"}, {"cycle-a", "cycle-b"}, {"unlock-holder", "release-waiter"},
        {"close-holder", "close-waiter"}, {"lockf-holder", "lockf-waiter"},
        {"intr-holder", "intr-waiter"}, {"stop-holder", "stop-waiter"}};
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
      char dir[512];
      snprintf(dir, sizeof(dir), "%s/pair%zu", argv[1], i);
      mkdir(dir, 0700);
      if (pair(pairs[i][0], pairs[i][1], dir)) { ++failures; printf("FAIL %s/%s\n", pairs[i][0], pairs[i][1]); }
    }
  }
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
    with tempfile.TemporaryDirectory(prefix="gesher-recordwait-") as temporary:
        folder = Path(temporary)
        source = folder / "record_lock_wait_linux_reference.c"
        executable = folder / "record_lock_wait_linux_reference"
        source.write_text(MAIN, encoding="utf-8")
        command = shlex.split(args.cc) + [
            "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-I", str(ROOT / "tests/native"), str(source), "-o", str(executable),
        ]
        if args.sanitize:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(command, check=True, timeout=120)
        pairs = folder / "pairs"
        pairs.mkdir()
        # Output streams as it is produced, so a hang still shows the last check.
        try:
            result = subprocess.run([str(executable), str(pairs)], timeout=240, cwd=folder)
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
