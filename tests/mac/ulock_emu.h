// In-memory __ulock_wait/__ulock_wake emulation for the QueueWait host
// test. Models the kernel contract the production code relies on:
//   - UL_COMPARE_AND_WAIT compares atomically at entry; a mismatch
//     returns -EAGAIN without sleeping.
//   - A single wake returns 0 to one arbitrary sleeper on the word;
//     UL_WAKE_ALL returns 0 to every sleeper on the word. The kernel
//     does not re-check the word on wake.
//   - __ulock_wake with no sleeper returns -ENOENT.
//   - Timeout returns -ETIMEDOUT.
//   - An injected host signal returns -EINTR (InjectEintr), modelling a
//     signal interrupting the kernel wait.
// All returns are negative errno (UL_NO_ERRNO style), as production
// expects.
#pragma once

#include <cstdint>
#include <sys/types.h>
#include <thread>

namespace gesher {
// Production definition: signal_darwin.cc (outside this 3-file link).
// The stub in ulock_emu.cc mirrors AssignLinuxTid: the main thread's
// tid is the pid, other threads take pid+1, pid+2, ... — the small,
// unique, FUTEX_TID_MASK-fitting ids the guest's gettid() returns.
pid_t LinuxTid();
}  // namespace gesher

// Test hook: make the named thread's current/next __ulock_wait return
// -EINTR, as a host signal interrupting the kernel wait would.
void InjectEintr(std::thread::id tid);

// Number of threads currently sleeping in __ulock_wait on `addr`
// (test synchronization aid).
int UlockSleepers(const volatile void* addr);
