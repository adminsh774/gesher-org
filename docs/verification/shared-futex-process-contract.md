<!-- SPDX-License-Identifier: Apache-2.0 -->
# Cross-process futex contract

This fixture measures [N29 and T02](https://github.com/gesher-runtime/gesher/issues/56) using the public Linux futex syscall. Two independently launched processes map the same file. A release/acquire handshake establishes that the mapping really is shared. The waker then uses an address different from the waiter's address, tests a wrong bitset, byte offset and private key, and requires the matching wake to report exactly one waiter. The waiter must return from the syscall before its monotonic deadline.

The [Android common kernel key lookup](https://android.googlesource.com/kernel/common/+/refs/heads/android16-6.12/kernel/futex/core.c) keys a file-backed shared futex by backing file, page index and byte offset. The [wake implementation](https://android.googlesource.com/kernel/common/+/refs/heads/android16-6.12/kernel/futex/waitwake.c) also checks the bitset intersection.

## Build and run

Build one PIE per supported guest ABI with the Android NDK. Use `aarch64-linux-android35-clang` or `x86_64-linux-android35-clang` from the NDK compiler directory.

```sh
aarch64-linux-android35-clang -std=c11 -O2 -Wall -Wextra -Werror \
    tests/native/shared_futex_process_contract.c -o shared-futex
adb push shared-futex /data/local/tmp/shared-futex
adb shell 'chmod 755 /data/local/tmp/shared-futex && cd /data/local/tmp &&
    dir=$(mktemp -d ./shared-futex.XXXXXX) &&
    trap '\''rm -rf "$dir"'\'' EXIT &&
    ./shared-futex setup "$dir/word" || exit 2
    ./shared-futex waiter "$dir/word" & waiter=$!
    ./shared-futex waker "$dir/word"; waker_status=$?
    wait "$waiter"; waiter_status=$?
    [ "$waker_status" -eq 0 ] && [ "$waiter_status" -eq 0 ]'
```

On Windows, place the exact same ELF alongside or point it at a build of `gesher-exec.exe`. Use a new file on the runtime drive. Pass its absolute guest path (for example `/Temp/shared-futex.unique/word`, with its parent directory already created). Run the following in two terminals, using the same path and matching ABI in both. The first terminal blocks for up to seven seconds in `waiter`; start the second after `setup PASS` or while waiting for `waiter READY`.

```powershell
# First terminal
& $launcher --elf $elf shared-futex setup $guestPath
if ($LASTEXITCODE -ne 0) { throw 'setup failed' }
& $launcher --elf $elf shared-futex waiter $guestPath
# Second terminal
& $launcher --elf $elf shared-futex waker $guestPath
```

Keep both process exit codes and transcripts, the ELF digest, the Android fingerprint and ABI, and the Windows runtime build and revision. A successful row requires both participants to report `PASS` and exit zero. Exit 1 is a failed contract; exit 2 is a setup or rendezvous error. Delete the fresh Windows file after both processes have exited. This ELF does not exercise priority inheritance, robust-list owner death, or the pthread process-shared API; the process contract below does.

## Recorded executions

NDK 28.2.13676358 produced the arm64 PIE SHA-256 `ac5855e857e4ce8a487df3819a85ebe012c9cd6c363e851d32aff1e45cda2365` and the x86-64 PIE SHA-256 `9fb2a560b5b0f23e8da3afa2e3b1963afde2fae4b994316e8ddc9710bee8bc4e`.

| Environment | Guest ABI | Observed result |
| --- | --- | --- |
| Android 16 API 36 emulator, `Android/sdk_phone64_arm64/emu64a:16/BE2A.250530.026.D1/13818094:userdebug/test-keys` | arm64 | Five matching pairs. With no waker, the waiter timed out and returned 1. |
| Android 14 API 34 emulator, `google/sdk_gphone64_arm64/emu64a:14/UE1A.230829.050/12077443:userdebug/dev-keys` | arm64 | Five matching pairs. With no waker, the waiter timed out and returned 1. |
| Gesher portable `0.2.0.3123` from [CI run 45668397258 at `156abd94`](https://github.com/gesher-runtime/gesher/actions/runs/45668397258), Windows 11 Pro ARM64 in Parallels running the x64 launcher | arm64 and x86-64 | Setup and shared-memory rendezvous succeeded. The waker reported zero matching cross-process wakes and exited 1. The waiter reported `ETIMEDOUT` and exited 1. |

The Windows launcher SHA-256 was `6c8f2215f78a46ecc115ade86bf8fa804d5b25e6f5af4bd3af6ea758a9f219d2`. The retained build establishes a Windows baseline for the exact test ELFs. The current source revision and an x86-64 Android reference still need runs.

## Windows component fixture

From the repository root, build the Windows fixture with the project-pinned
LLVM-MinGW 20261006 compiler. Repeat with the other target compiler for both
x64 and ARM64 Windows executables.

```sh
bash tools/test_shared_futex_windows_component.sh \
  /path/to/llvm-mingw/bin/aarch64-w64-mingw32-clang++ shared-futex-component.exe
```

Run the executable on Windows with no arguments. Run it again with
`GESHER_MMAP_NO_PLACEHOLDERS=1` to exercise the other mmap implementation. The
fixture links production mmap, futex dispatch and Bionic pthread code. It uses
separately opened hard links, distinct virtual addresses, a nonzero file
offset, a read-only waker mapping, two competing waiters and a terminated
waiter. It exercises the registered Bionic mutex, condition variable and
reader-writer lock APIs over the same file-backed transport. The tested paths
call the Windows kernel. The fixture adapts descriptor admission and leaves
binder, seals, guest signal delivery, process cloning and the ELF translator
outside the component boundary.

The raw futex implementation at `299bfc990ae05eabc571dadf31de6e72606b1304`
passed the cross-process transport fixture on Windows 11 ARM64 in Parallels,
on both the native ARM64 target and the emulated x64 target with each mmap
implementation. The x64 fixture SHA-256 was
`20aa26c4da7fa7ef05eb75650dfb027e994fe9c25bc5ca5871c665b49232b1a7`
and the ARM64 fixture SHA-256 was
`d13300b3f701e5de3c1d3827a98a3255861e531aaa47224f6e1dbc7180ae9580`.
The Android ELF comparison at the candidate Windows revision still requires
a rebuilt Gesher runtime.

The fixture that also links the registered Bionic pthread implementation
passed on both Windows targets and both mmap implementations, with exit
status 0 in all four runs. Its x64 SHA-256 was
`04f8451cbfeb30b8a587abc6c529f9c4120bf08276c56a86266d97fd7eab071d`
and its ARM64 SHA-256 was
`f3741eaaf356d8051bdb79dc4c7ba0e96cd3eeb84721fd64a8b8c41b888380d9`.

## Process contract: requeue, priority inheritance and robust lists

`tests/native/futex_process_contract_test.inc` runs the Linux futex system
call in separate processes that map one file `MAP_SHARED`. The same source
runs on the Linux kernel (`tests/native/futex_process_linux_reference.cc`,
built and run by `python3 tools/test_futex_contracts.py --linux-reference`)
and on Gesher's production `gesher_posix` code (`futex_process_test.exe`,
run by `tests/windows/tracks/98-system-contracts.ps1`). It checks:

- `FUTEX_REQUEUE`/`FUTEX_CMP_REQUEUE` of waiters in other processes to
  another file-backed word: they stay asleep, a wake there selects them, a
  value mismatch is `EAGAIN`, and a requeued waiter that times out leaves no
  slot behind.
- Timed waits on a shared word with an absolute `CLOCK_MONOTONIC` deadline,
  an absolute `CLOCK_REALTIME` deadline (`FUTEX_CLOCK_REALTIME`) and a
  relative one.
- A directed signal interrupting a shared wait (`EINTR`). On Windows the
  interrupt is the request the bionic shim makes for a signal
  (`gesher/futex_interrupt.h`).
- `FUTEX_LOCK_PI`, `FUTEX_LOCK_PI2`, `FUTEX_TRYLOCK_PI` and
  `FUTEX_UNLOCK_PI` between processes: the word holds the owner's TID, the
  owner's relock and trylock are `EDEADLK`, another thread's trylock is
  `EAGAIN` and its unlock `EPERM`, an unlock hands the word to the waiter in
  the other process as its TID with `FUTEX_WAITERS`, deadlines on both
  clocks end in `ETIMEDOUT`, and `FUTEX_LOCK_PI | FUTEX_CLOCK_REALTIME` is
  `ENOSYS`.
- A PI owner killed while a thread waits: the waiter gets the lock as its
  TID with `FUTEX_WAITERS | FUTEX_OWNER_DIED` (the kernel's
  `exit_pi_state_list` and `fixup_pi_state_owner`). An owner that exited
  holding the word with no waiter: `ESRCH`.
- A thread of another process that holds a robust lock while that process
  exits (`exit`) or is killed: its list is walked too.
- More PI waiters on one file-backed word than its queue has slots: every
  one gets the lock in turn.
- Robust lists (`set_robust_list`/`get_robust_list`): an owner that exits
  or is killed (`SIGKILL`) holding a robust lock and a robust PI lock, with
  an operation pending on a third word. The robust waiter is woken and finds
  `FUTEX_WAITERS | FUTEX_OWNER_DIED` with no owner, so the next locker
  learns that the owner died (`EOWNERDEAD` in a robust mutex); the PI waiter
  gets the lock with `FUTEX_OWNER_DIED`; the pending operation's waiter is
  woken.

The Windows component fixture above also checks bionic's
`PTHREAD_PRIO_INHERIT` process-shared mutex between two processes
(`pthread_mutexattr_setprotocol`, hand-off through `FUTEX_LOCK_PI2` and
`FUTEX_UNLOCK_PI`, error-check relock, destroying a held mutex).

Windows gives threads no priority inheritance: a PI lock is handed on as on
Linux, but its owner's priority is not raised. Gesher walks a robust list on
every exit path it controls: thread exit, `exit`, `_exit`, `quick_exit`, the
last thread's exit, `exec`, a signal's default action, and `kill(2)` with
`SIGKILL`. Like the kernel, it walks a process's lists once its other threads
are stopped: a process that registered a list has a walker thread, which on
request suspends every other thread (but the one ending the process) and
walks; the process ending itself, or Gesher's `kill(2)` through two named
events (the process ID and creation time; created only if new, open to the
user alone), waits for it up to two seconds before terminating the process.
A walk that cannot finish in time (a suspended thread holding a lock it
needs) leaves the rest unwalked and the process still ends; without a walker
the ending thread walks with the others running. A walk implies the
process's death, as on Linux, where only an ending thread or process walks:
the walker walks once and never resumes the threads it suspended, and a
watchdog ends the process if it is still alive five seconds after the walk
began, past the two-second wait in which the requester normally ends it
itself. A thread of the process that ends it records its exit status with
the request, and the watchdog ends the process with that status, so an
ending that blocks after the walk (on a lock a suspended thread holds) still
reports what it asked for; the exit paths flush stdio before the walk. A
request from another process (Gesher's `kill(2)`, or a process of the same
user that signals the request event itself, as it could kill the process)
gets the status `SIGKILL` gives it (`128 + 9`, or Gesher's forked-child
signal status where that applies): the walk, its robust locks handed on with
`FUTEX_OWNER_DIED`, and the process's death as from `SIGKILL`. A second
request during or after the walk is answered when the walk is done, without
another walk. Two paths walk with the other threads running, as
they must keep running: `exit` (at its exit handlers, which may still need
them) and `exec` (Gesher's exec keeps the process to forward signals to the
new program); a lock one of them takes after the walk is not released. A
process that something else terminates (Task Manager, `TerminateProcess`
outside Gesher) walks nothing, nor does an AppContainer process that
Gesher's `kill(2)` ends from outside its container (its event names are in
its own namespace); a PI lock either held still passes to a waiter. A thread group leader
that exits while its process lives counts as alive for a PI waiter. Bionic
has no robust mutex API (`pthread_mutexattr_setrobust`), so robust lists
serve code that registers its own, as glibc does. `FUTEX_WAIT_REQUEUE_PI`
and `FUTEX_CMP_REQUEUE_PI` remain `ENOSYS`, as is a requeue between a
file-backed word and a private one.
