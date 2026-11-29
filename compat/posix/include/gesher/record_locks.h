// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Blocking POSIX record locks (roadmap N36) for callers outside gesher-base.
//
// fcntl(F_SETLKW / F_OFD_SETLKW) through gesher-base waits without signal
// interruption. The bionic shim keeps signals in user space, so its fcntl
// passes the calling thread's interrupt flag (futex_interrupt.h's
// `requested`): a signal directed at the thread sets it, and the wait ends
// with EINTR, publishing no lock.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// `command` is F_SETLKW (7) or F_OFD_SETLKW (38); `lock` points to a Linux
// LP64 struct flock. Returns 0, or -1 with errno (EINTR when `interrupt` was
// set, EDEADLK for a cycle of process-owned locks, as fcntl otherwise).
// When the flag is seen, `restart(context)` (if not null; no lock is held)
// runs the signal handlers and returns nonzero to keep waiting with the same
// queue position (SA_RESTART), zero for EINTR.
int gesher_fcntl_lock_wait(int fd, int command, void* lock, volatile long* interrupt,
                           int (*restart)(void*), void* context);

#ifdef __cplusplus
}
#endif
