// Linux gettid(2) / Windows thread-ID mapping.
//
// On Linux and Android, the main thread (thread group leader) always has
// gettid() == getpid(), while every other thread has a unique tid != pid.
// On Windows, PIDs and TIDs are allocated from the same kernel handle table
// (PspCidTable), so GetCurrentProcessId() never equals any live thread's
// Windows thread ID. Mapping only the main thread's Windows TID <->
// GetCurrentProcessId() preserves Linux's invariant without collisions while
// keeping Windows APIs on real Win32 thread IDs.
#pragma once

#include <sys/types.h>
#include <windows.h>

namespace gesher {

// The main thread's real Windows thread ID (recorded at startup on the
// process's initial thread and reset to the surviving thread in a forked child).
DWORD MainThreadWinTid();

// Converts a Windows thread ID of this process to its Linux TID.
pid_t LinuxTidFromWinTid(DWORD win_tid);

// Converts a Linux TID of this process to its Windows thread ID.
// Returns MainThreadWinTid() when `linux_tid` equals GetCurrentProcessId().
// Returns 0 when `linux_tid <= 0` or when `linux_tid` is the raw unmapped
// MainThreadWinTid() (so the main thread does not have two valid Linux TIDs).
DWORD WinTidFromLinuxTid(pid_t linux_tid);

// Called in a forked child (CloneProcess): the surviving thread is now the
// child's thread group leader.
void ResetMainThreadWinTidAfterFork();

}  // namespace gesher
