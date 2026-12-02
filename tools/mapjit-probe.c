// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Probe (F28): may one arm64 macOS process hold TWO MAP_JIT regions?
//
// Gesher needs two JIT regions in one process: ART's code cache (via the
// mman shim, which turns a PROT_WRITE|PROT_EXEC anonymous request into a
// MAP_JIT region) and the ELF loader's stub arena (L10). Apple's porting
// guide says one MAP_JIT region per process, but the evidence gathered
// 2026-12-02 (Outflank's macOS 26.2 test with two 16 KiB regions,
// Chromium treating the rule as pre-10.14) suggests the one-region rule
// is unenforced on current macOS. L10's merge is gated on this probe.
//
// What it measures, at ART-relevant sizes (64 MiB + 16 MiB), with errno
// recorded at every step:
//   * both creation orders (64 MiB first, 16 MiB first)
//   * both regions actually executing written code (not just mapping)
//   * re-toggle: rewrite both regions after one write-protect toggle
//     (the toggle is per-thread global; Outflank reports it flips both
//     regions together — the probe records the observed behaviour)
//   * munmap of the second region, then creating a third (slot freed?)
//   * a 64 KiB retry when a second region fails, to separate count
//     enforcement from size enforcement
//   * negative control: RWX anonymous memory WITHOUT MAP_JIT, and
//     mprotect RW->RWX on a plain region — both must fail on arm64,
//     proving MAP_JIT is the load-bearing flag (the ad-hoc CI binary
//     has no Hardened Runtime, so no allow-jit entitlement is in play;
//     the control is about the flag, not the entitlement)
//
// Verdict lines (greppable, mirrored into the workflow summary):
//   F28-VERDICT: L10-UNBLOCKED          both orders coexist + execute
//   F28-VERDICT: ENFORCEMENT-SUSPECTED  a second region was refused
// Exit code: 0 when the probe ran to completion (the verdict is data,
// carried in the log), 1 when even the first region could not be made
// (environment broken; nothing measured).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(__aarch64__)
#define F28_REAL 1
#include <libkern/OSCacheControl.h>
extern void pthread_jit_write_protect_np(int enabled);
#else
#define F28_REAL 0
#endif

#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif

#define MIB(x) ((size_t)(x) * 1024u * 1024u)

static int g_first_region_ok = 0;
static int g_order_a_ok = 0;
static int g_order_b_ok = 0;
static int g_slot_freed_ok = 0;
static int g_control_ok = 0;

static void* MakeJit(size_t size, const char* what) {
  errno = 0;
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  if (p == MAP_FAILED) {
    printf("STEP %s: FAILED errno=%d (%s)\n", what, errno, strerror(errno));
    return NULL;
  }
  printf("STEP %s: ok at %p (%zu MiB)\n", what, p, size / (1024u * 1024u));
  return p;
}

// Writes `mov w0, #value; ret` (arm64) at the region base under the
// write-protect toggle, invalidates the icache, then calls it.
// Returns 1 when the call returns `value`.
static int WriteExec(void* region, int value, const char* what) {
#if F28_REAL
  pthread_jit_write_protect_np(0);
  uint32_t* code = (uint32_t*)region;
  code[0] = 0x52800000u | ((uint32_t)(value & 0xFFFF) << 5);  // mov w0, #value
  code[1] = 0xD65F03C0u;                                       // ret
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(region, 8);
  int (*fn)(void) = (int (*)(void))region;
  int got = fn();
#else
  (void)region;
  (void)value;
  int got = -1;
#endif
  printf("STEP %s: %s (returned %d, want %d)\n", what,
         got == value ? "ok" : "FAILED", got, value);
  return got == value;
}

static int DropRegion(void* p, size_t size, const char* what) {
  errno = 0;
  if (munmap(p, size) != 0) {
    printf("STEP %s: FAILED errno=%d (%s)\n", what, errno, strerror(errno));
    return 0;
  }
  printf("STEP %s: ok\n", what);
  return 1;
}

// Creates first (size_a) then second (size_b); on second-region failure
// retries at 64 KiB. Executes in both. Leaves both mapped via out
// params when non-NULL; returns 1 when coexistence + execution held.
static int Coexist(size_t size_a, size_t size_b, const char* tag,
                   void** out_a, void** out_b) {
  char label[96];
  snprintf(label, sizeof(label), "%s create first (%zu MiB)", tag,
           size_a / (1024u * 1024u));
  void* a = MakeJit(size_a, label);
  if (a == NULL) return 0;
  g_first_region_ok = 1;

  snprintf(label, sizeof(label), "%s create second (%zu MiB)", tag,
           size_b / (1024u * 1024u));
  void* b = MakeJit(size_b, label);
  if (b == NULL) {
    // Separate count enforcement from size enforcement.
    snprintf(label, sizeof(label), "%s create second retry (64 KiB)", tag);
    b = MakeJit(64u * 1024u, label);
    if (b != NULL) {
      printf("STEP %s note: second region allowed at 64 KiB but not %zu MiB"
             " — size, not count, is the constraint\n",
             tag, size_b / (1024u * 1024u));
      DropRegion(b, 64u * 1024u, "retry cleanup");
    }
    DropRegion(a, size_a, "first cleanup after second failure");
    return 0;
  }

  snprintf(label, sizeof(label), "%s exec first", tag);
  int exec_a = WriteExec(a, 7, label);
  snprintf(label, sizeof(label), "%s exec second", tag);
  int exec_b = WriteExec(b, 42, label);

  // Re-toggle: one toggle-off, rewrite BOTH regions, one toggle-on.
  // Records whether a single per-thread toggle covers both regions.
#if F28_REAL
  pthread_jit_write_protect_np(0);
  uint32_t* ca = (uint32_t*)a;
  uint32_t* cb = (uint32_t*)b;
  ca[0] = 0x52800000u | (9u << 5);
  cb[0] = 0x52800000u | (11u << 5);
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(a, 8);
  sys_icache_invalidate(b, 8);
  int ra = ((int (*)(void))a)();
  int rb = ((int (*)(void))b)();
  printf("STEP %s re-toggle both: %s (first=%d want 9, second=%d want 11)\n",
         tag, (ra == 9 && rb == 11) ? "ok" : "FAILED", ra, rb);
  int retoggle = (ra == 9 && rb == 11);
#else
  int retoggle = 0;
#endif

  int ok = exec_a && exec_b && retoggle;
  if (out_a != NULL) {
    *out_a = a;
    *out_b = b;
  } else {
    DropRegion(b, size_b, "second cleanup");
    DropRegion(a, size_a, "first cleanup");
  }
  return ok;
}

static void NegativeControl(void) {
  errno = 0;
  void* p = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) {
    printf("STEP control mmap RWX without MAP_JIT: refused errno=%d (%s)"
           " — expected\n",
           errno, strerror(errno));
    g_control_ok = 1;
  } else {
    printf("STEP control mmap RWX without MAP_JIT: SUCCEEDED at %p"
           " — unexpected; MAP_JIT is not load-bearing here\n",
           p);
    munmap(p, 16384);
  }

  errno = 0;
  void* q = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                 -1, 0);
  if (q == MAP_FAILED) {
    printf("STEP control plain RW region: FAILED errno=%d (%s)\n", errno,
           strerror(errno));
    return;
  }
  errno = 0;
  if (mprotect(q, 16384, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
    printf("STEP control mprotect RW->RWX: refused errno=%d (%s)"
           " — expected\n",
           errno, strerror(errno));
  } else {
    printf("STEP control mprotect RW->RWX: SUCCEEDED"
           " — unexpected; W+X is reachable without MAP_JIT\n");
    g_control_ok = 0;
  }
  munmap(q, 16384);
}

int main(void) {
  printf("mapjit-probe (F28): page size %ld\n", sysconf(_SC_PAGESIZE));
#if !F28_REAL
  printf("mapjit-probe: not Apple arm64 — SKIP (CI macos legs decide)\n");
  return 0;
#else
  void* a = NULL;
  void* b = NULL;
  g_order_a_ok = Coexist(MIB(64), MIB(16), "orderA(64+16)", &a, &b);
  if (a != NULL && b != NULL) {
    // Slot test: drop the second region, create a third.
    if (DropRegion(b, MIB(16), "slot drop second")) {
      void* c = MakeJit(MIB(16), "slot create third (16 MiB)");
      if (c != NULL) {
        g_slot_freed_ok = WriteExec(c, 13, "slot exec third");
        DropRegion(c, MIB(16), "slot third cleanup");
      }
    }
    DropRegion(a, MIB(64), "orderA first cleanup");
  }

  g_order_b_ok = Coexist(MIB(16), MIB(64), "orderB(16+64)", NULL, NULL);

  NegativeControl();

  printf("VERDICT orderA 64+16 coexist+exec: %s\n",
         g_order_a_ok ? "PASS" : "FAIL");
  printf("VERDICT orderB 16+64 coexist+exec: %s\n",
         g_order_b_ok ? "PASS" : "FAIL");
  printf("VERDICT munmap frees slot: %s\n",
         g_slot_freed_ok ? "PASS" : "FAIL");
  printf("VERDICT negative control (no MAP_JIT, no RWX): %s\n",
         g_control_ok ? "PASS" : "FAIL");
  if (g_order_a_ok && g_order_b_ok) {
    printf("F28-VERDICT: L10-UNBLOCKED\n");
  } else if (g_first_region_ok) {
    printf("F28-VERDICT: ENFORCEMENT-SUSPECTED shared-arena-required\n");
  } else {
    printf("F28-VERDICT: ENV-BROKEN first region refused\n");
  }
  return g_first_region_ok ? 0 : 1;
#endif
}
