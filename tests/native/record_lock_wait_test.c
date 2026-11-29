// Blocking record locks (roadmap N36) from an x86-64 Android library through
// the bionic shim: the contract in record_lock_wait_contract.inc, which
// tools/test_record_lock_wait_reference.py also runs natively on Linux.
// With $GESHER_LOCK_ROLE (holder, waiter, cycle-a, cycle-b) and
// $GESHER_LOCK_DIR, it plays one side of a cross-process case instead; the
// Windows track starts both sides as separate processes.
// Built by native-libs.yml as record_lock_wait_test.so; elf_load_test calls
// gesher_selftest().
#define _GNU_SOURCE 1
#define RECORD_LOCK_FIFO 1
#include <stdio.h>
#include <stdlib.h>

static int failures;

static void check(const char* what, int ok) {
  printf("  %-72s %s\n", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}

#include "record_lock_wait_contract.inc"

int gesher_selftest(void) {
  const char* role = getenv("GESHER_LOCK_ROLE");
  const char* dir = getenv("GESHER_LOCK_DIR");
  if (role != NULL && role[0] != '\0') {
    printf("record_lock_wait: role %s\n", role);
    record_lock_role(role, dir != NULL ? dir : ".");
    if (failures == 0) printf("record_lock_wait: role %s passed\n", role);
    else printf("record_lock_wait: role %s: %d check(s) failed\n", role, failures);
    fflush(stdout);
    return failures;
  }
  printf("record_lock_wait: F_SETLKW and F_OFD_SETLKW\n");
  record_lock_contract();
  if (failures == 0) printf("record_lock_wait: all passed\n");
  else printf("record_lock_wait: %d check(s) failed\n", failures);
  fflush(stdout);
  return failures;
}
