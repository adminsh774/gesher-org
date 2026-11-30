// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Between the futex system call (syscall.cc) and the robust lists
// (robust_list.cc), both in the executable's copy of gesher_posix.
#pragma once

#include <stdint.h>

namespace gesher::futex {

// Linux's handle_futex_death for one robust list entry of a thread that
// ended: a word `tid` still owns becomes FUTEX_OWNER_DIED with no owner and
// one waiter is woken; a PI word goes to its first waiter, still marked
// FUTEX_OWNER_DIED. A `pending` (list_op_pending) entry on a free non-PI
// word wakes a waiter too. Inaccessible words are skipped, as the kernel
// skips entries it cannot read.
void HandleDeath(volatile int* address, int32_t tid, bool pi, bool pending);

}  // namespace gesher::futex
