// AF_UNIX SOCK_SEQPACKET socketpairs (roadmap N44) from an x86-64 Android
// library through the bionic shim: the contract in unix_seqpacket_contract.inc,
// which tools/test_unix_seqpacket_reference.py also runs natively on Linux.
// With $GESHER_BINDER (a binderd descriptor broker), SCM_RIGHTS descriptors
// travel with their records; without one, SCM_RIGHTS fails explicitly.
// Built by native-libs.yml as unix_seqpacket_test.so; elf_load_test calls
// gesher_selftest().
#define _GNU_SOURCE 1
// Socket EPOLLET is an open epoll contract on Gesher (not seqpacket's): the
// contract leaves its "no second report" assertion to the Linux reference.
#define SEQPACKET_EPOLL_SOCKET_EDGES_OPEN 1
#include <stdio.h>
#include <stdlib.h>

static int failures;

static void check(const char* what, int ok) {
  printf("  %-72s %s\n", what, ok ? "ok" : "FAIL");
  fflush(stdout);
  if (!ok) ++failures;
}

static int seqpacket_rights_available(void) {
  const char* device = getenv("GESHER_BINDER");
  return device != NULL && device[0] != '\0';
}

#include "unix_seqpacket_contract.inc"

int gesher_selftest(void) {
  const int broker = seqpacket_rights_available();
  printf("unix_seqpacket: AF_UNIX SOCK_SEQPACKET pairs (%s)\n", broker ? "with a broker" : "without a broker");
  seqpacket_contract();
  if (failures == 0) {
    printf(broker ? "unix_seqpacket: all passed (with a broker)\n" : "unix_seqpacket: all passed (without a broker)\n");
  }
  else printf("unix_seqpacket: %d check(s) failed\n", failures);
  fflush(stdout);
  return failures;
}
