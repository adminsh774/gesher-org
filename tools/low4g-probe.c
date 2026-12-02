// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Probe: what may a native arm64 macOS process map below 4 GiB?
//
// ART's managed heap, card table and boot-image literals assume the low
// 4 GiB (heap.cc), but XNU enforces a hard 4 GiB __PAGEZERO for arm64
// executables. This probe reports, on the CI runner, which routes to
// low memory exist without any entitlement: an mmap hint below 4 GiB,
// MAP_FIXED below 4 GiB, and mach_vm_allocate below 4 GiB. It also
// sanity-checks MAP_JIT (the JIT code-cache route) ad-hoc.
#include <errno.h>
#include <mach/mach.h>
#include <mach/vm_map.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void Report(const char* what, void* p) {
  if (p == MAP_FAILED) {
    printf("%s: FAILED errno=%d (%s)\n", what, errno, strerror(errno));
  } else {
    printf("%s: ok at %p (%s 4 GiB)\n", what, p,
           (uintptr_t)p < 0x100000000ULL ? "below" : "above");
    munmap(p, 16384);
  }
}

int main(void) {
  printf("low4g-probe: page size %ld\n", sysconf(_SC_PAGESIZE));

  void* hint = mmap((void*)0x40000000, 16384, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANON, -1, 0);
  Report("mmap hint 0x40000000", hint);

  void* fixed = mmap((void*)0x40000000, 16384, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  Report("mmap MAP_FIXED 0x40000000", fixed);

  vm_address_t addr = 0x40000000;
  kern_return_t kr = vm_allocate(mach_task_self(), &addr, 16384, VM_FLAGS_FIXED);
  if (kr != KERN_SUCCESS) {
    printf("vm_allocate VM_FLAGS_FIXED 0x40000000: FAILED kr=%d (%s)\n", kr,
           mach_error_string(kr));
  } else {
    printf("vm_allocate VM_FLAGS_FIXED 0x40000000: ok at 0x%lx\n", (unsigned long)addr);
    vm_deallocate(mach_task_self(), addr, 16384);
  }

  addr = 0;
  kr = vm_allocate(mach_task_self(), &addr, 16384, VM_FLAGS_ANYWHERE);
  if (kr != KERN_SUCCESS) {
    printf("vm_allocate anywhere: FAILED kr=%d (%s)\n", kr, mach_error_string(kr));
  } else {
    printf("vm_allocate anywhere: ok at 0x%lx (%s 4 GiB)\n", (unsigned long)addr,
           addr < 0x100000000ULL ? "below" : "above");
    vm_deallocate(mach_task_self(), addr, 16384);
  }

#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif
  void* jit = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
  Report("mmap MAP_JIT RWX", jit);
  return 0;
}
