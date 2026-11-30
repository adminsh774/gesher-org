# Resource limits and children's usage

Roadmap N38 (issue #56). `getrlimit`, `setrlimit`, `prlimit` and `getrusage`
are in gesher-base (`compat/posix/src/process.cc`); the bionic shim's entries
reach the same implementation. The limits table and the reaped children's
usage exist once per process, in the executable's copy of gesher-base
(`gesher_resource_owner_v1`): gesher-base is linked statically into every
module, and every module reads and changes that one copy.

## Defaults

Linux's defaults, except where Windows decides the value: `RLIMIT_NOFILE` is
the CRT descriptor table's size (8192, which `sysconf(_SC_OPEN_MAX)` also
reports), `RLIMIT_STACK` the executable's stack reserve and `RLIMIT_CORE` 0 (no
core dumps). Hard limits can be lowered but not raised (no process has
`CAP_SYS_RESOURCE`); a soft limit can be set anywhere up to its hard limit.

## What is enforced

| Limit | Where | What the application sees |
| --- | --- | --- |
| `RLIMIT_NOFILE` | The bionic shim's descriptor-creating entries: `open`, `openat`, `creat`, `dup`, `socket`, `accept`, `accept4`, `pipe`, `pipe2`, `socketpair`, `eventfd`, `epoll_create`, `epoll_create1`, `memfd_create`, `inotify_init`, `inotify_init1`, `timerfd_create`, `fcntl(F_DUPFD)` and `fcntl(F_DUPFD_CLOEXEC)` (and the same calls made through `syscall(2)`, the x86-64 `syscall` instruction and the arm64 translator) | `EMFILE` when no descriptor below the soft limit is free, before anything is created (an `open(O_CREAT)` creates no file); `EBADF` for `dup2`/`dup3` to a descriptor at or above it (not for `dup2(fd, fd)`); `EINVAL` for `F_DUPFD` from one at or above it. |
| `RLIMIT_FSIZE` | The bionic shim's `write`, `pwrite`, `writev`, `pwritev`, `__write_chk`, `__pwrite_chk`, `ftruncate`, `truncate`, `fallocate` and `posix_fallocate` on regular files | As Linux's `generic_write_check_limits` and `inode_newsize_ok`: a write starting at or past the limit raises `SIGXFSZ` and fails with `EFBIG`; one that crosses it is short; growing a file past it raises `SIGXFSZ` and fails with `EFBIG` (`posix_fallocate` returns `EFBIG`). Shrinking is not limited. |
| `RLIMIT_AS`, `RLIMIT_DATA` | A Windows job the process puts itself in at the first finite limit: the smaller of the two soft limits is the job's per-process committed-memory limit (`JOB_OBJECT_LIMIT_PROCESS_MEMORY`) | A commit past it fails, so `mmap` and `malloc` fail with `ENOMEM`. `setrlimit` fails (and the old limit stays) when Windows refuses the job. |
| `RLIMIT_CPU` | A watchdog thread that samples the process's CPU time (user + kernel, `GetProcessTimes`) | As Linux's posix-cpu-timers: `SIGXCPU` at the soft limit, and a second of CPU time later again while the soft limit is below the hard one (the soft limit is raised by a second each time, as Linux does); the process is ended as by `SIGKILL` at the hard limit. A limit of 0 seconds counts as 1 for the soft limit. |

The other limits are reported and can be changed without being enforced by
these paths (`RLIMIT_SIGPENDING` is enforced by the signal queue itself).

## Children's usage

A child's CPU time (user and kernel), peak working set and page faults are
read from its process (`GetProcessTimes`, `GetProcessMemoryInfo`) when it is
reaped, and join `RUSAGE_CHILDREN` (`getrusage`) and the children's fields of
`times()`: `ru_maxrss` is the largest child's, the times and faults are sums, as
on Linux. Reaping is `wait`, `waitpid` and `wait4` in native code (`wait4` also
reports the waited child's own usage) and Java's `Process.waitFor` (libcore's
`UNIXProcess`). A child that is never waited for, or that is reaped at its exit
because `SIGCHLD` is ignored, is not counted, as on Linux.

## Limits of this implementation

- Only the bionic shim's entries enforce `RLIMIT_NOFILE` and `RLIMIT_FSIZE`.
  Code built for Windows (ART, the framework's native libraries) and the shim's
  own stdio (`fwrite`, `fprintf` and the like write through gesher-base, not
  through the shim's `write`) are not held to them.
- `RLIMIT_AS` and `RLIMIT_DATA` are enforced on committed memory, not on
  address space: reserved but uncommitted ranges (`PROT_NONE` mappings) and
  image and file mappings do not count, so an address-space limit is more
  permissive than Linux's. All of the process's commits count, Gesher's own
  included, as Linux counts the whole process.
- Limits are not passed to spawned programs (their `getrlimit` reports the
  defaults), so the job lets every process this one starts leave it. A forked
  child (ADR 0092) keeps its parent's limits and gets its own job and watchdog.
- `SIGXCPU` arrives as a signal from outside the program's threads (through the
  process's signal mailbox), with `si_code` `SI_USER` rather than Linux's
  `SI_KERNEL`. A process without the bionic shim takes it as a pending signal
  rather than by its default action.
- `RUSAGE_CHILDREN` counts direct children only: a child's own reaped children
  are not added to it, because their usage cannot be read from the child once
  it has exited.
- A child that calls `exec` loses the exec'd program's usage: the program runs
  in a Windows process of its own (docs/exec.md), and only the reaped child's
  process (the one that exec'd and waited for it) is counted.

## Tests

`tests/exec/resource_limits_contract.c` uses only public libc calls. It runs
natively on Linux as the reference (`.github/workflows/exec.yml`) and as NDK
x86-64 and arm64 programs in `gesher-exec` on Windows
(`tests/windows/tracks/42-exec.ps1`): over-limit descriptors, file sizes,
mappings and CPU time (a child that receives `SIGXCPU` and is then killed at
the hard limit), and the measured CPU time of real reaped children in
`RUSAGE_CHILDREN`, `wait4` and `times()`.
