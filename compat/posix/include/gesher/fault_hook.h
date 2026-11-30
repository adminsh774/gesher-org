// SPDX-License-Identifier: Apache-2.0
// A synchronous fault for the loaded (bionic) code's own handlers.
//
// gesher-base's fault dispatcher (fault_signals.cc) turns a Windows exception
// into a Linux signal and offers it first to the handler in its own sigaction
// table: libsigchain's, in ART processes (ART's implicit checks), or a host
// program's. When that table has no handler for the signal, or libsigchain
// declined the fault (its "old action" is gesher-base's sentinel), the fault
// is offered to this hook, as libsigchain on Android passes a fault ART does
// not claim to the handler the application installed. The bionic shim sets it
// (signal_bionic.cc) to run a handler a loaded .so installed with sigaction.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct gesher_fault {
  int signo;              // SIGSEGV, SIGBUS, SIGILL, SIGFPE or SIGTRAP
  int code;               // si_code (SEGV_MAPERR, ILL_ILLOPN, SI_KERNEL, ...)
  void* addr;             // si_addr
  void* context;          // the Windows CONTEXT, with Linux's pc; written back
  uintptr_t sp;           // the interrupted stack pointer
  uint64_t err, trapno;   // x86-64: REG_ERR and REG_TRAPNO as Linux reports them
  // A native stack overflow (a push or call into the last guard page): only
  // a handler with SA_ONSTACK on an armed alternate stack can take it.
  int native_overflow;
  // Called right before a handler runs (the handler may leave by a jump).
  void (*before_handler)(const struct gesher_fault* fault);
};

// Returns nonzero when a handler took the fault: execution continues at
// `context`, as after sigreturn. Zero leaves the exception to Windows.
extern int (*gesher_fault_hook)(struct gesher_fault* fault);

#ifdef __cplusplus
}
#endif
