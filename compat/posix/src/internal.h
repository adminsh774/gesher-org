// gesher-base internals shared by the implementation files.
#pragma once

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__APPLE__)
// The Darwin declarations below (netlink, sockaddr conversion) use
// socklen_t/sockaddr/msghdr. On Windows this header must not pull in
// <sys/socket.h>: winsock.cc includes <winsock2.h> first and the Linux
// constants in gesher's socket.h would collide with Winsock's.
#include <sys/socket.h>
#endif

#include <memory>
#include <string>
#include <vector>

namespace gesher {

// The host object behind a descriptor: a Win32 HANDLE, or on Darwin the
// host fd itself (pinning against fd reuse is a dup()).
#if defined(_WIN32)
using gesher_handle = HANDLE;
// INVALID_HANDLE_VALUE is a reinterpret_cast, so it cannot initialise a
// constexpr variable under clang; const is enough (nothing needs it in a
// constant expression).
inline const gesher_handle kInvalidHandle = INVALID_HANDLE_VALUE;
#else
using gesher_handle = int;
inline constexpr gesher_handle kInvalidHandle = -1;
#endif

// A path in the host's form: UTF-16 on Windows, UTF-8 on Darwin.
#if defined(_WIN32)
using HostPath = std::wstring;
#else
using HostPath = std::string;
#endif

// POSIX paths are UTF-8; Windows APIs take UTF-16 (on Darwin, identity).
HostPath Widen(const char* utf8);
std::string Narrow(const HostPath& host);

#if defined(_WIN32)
// Maps a Win32 error code to the closest errno value.
int ErrnoFromWin32(DWORD error);
#endif
// Maps a host error (Win32 code, or Darwin errno) to Linux's numbering.
int ErrnoFromHost(unsigned long host_error);

// Sets errno from the host's last error and returns -1.
inline int FailWithLastError() {
#if defined(_WIN32)
  errno = ErrnoFromWin32(GetLastError());
#else
  errno = ErrnoFromHost(static_cast<unsigned long>(errno));
#endif
  return -1;
}

// Passes on a host libc call's result, translating the errno it set on
// failure to Linux's numbering (see <errno.h>).
inline int CrtResult(int result) {
  if (result < 0) errno = gesher_errno_from_crt(errno);
  return result;
}

// The host object behind a descriptor, pinned against reuse (on Darwin a
// dup the caller closes), or kInvalidHandle.
gesher_handle HandleFromFd(int fd);

// Make invalid CRT descriptors report their documented errors instead of
// terminating the process. Lazy OFD import can run before C++ initializers.
void InitializeCrtDescriptorErrors();

// After a successful write to `fd` (fd.cc's write, pwrite): IN_MODIFY for the
// inotify watches on the file or its directory in this process at once, as
// Linux reports each write; NTFS tells ReadDirectoryChangesW only when it
// updates the directory entry, often at close (inotify.cc, ADR 0057). Cheap
// when no inotify instance exists.
void InotifyNoteWrite(int fd);
#if defined(_WIN32)
// An already pinned file object, for I/O that can outlive close/reuse of fd.
// (On Darwin the pinned object is an fd; the int form covers it.)
void InotifyNoteWrite(gesher_handle file);
#endif

// The bottom of the current thread's stack that Windows keeps for itself:
// the lowest page, never committed, and the stack guarantee above it (two
// pages by default on x64, or what SetThreadStackGuarantee set). Touching
// its top page while it is the last guard page raises STATUS_STACK_OVERFLOW.
// pthread_attr_getguardsize reports it, so ART puts its protected region
// right above it (fault_signals.cc, docs/decisions/0036).
size_t StackBottomReserve();

// An access violation at `addr` (access: 0 read, 1 write, 8 execute, as in
// EXCEPTION_RECORD) that only raced madvise(MADV_DONTNEED): mman.cc gives
// private pages back and commits them again, zero-filled, and another
// thread's access between the two faults where Linux would have read zeros.
// Waits until no madvise of that page is in flight; true when the page now
// allows the access, so the faulting instruction can be retried
// (fault_signals.cc).
bool RetryAfterMadvise(uintptr_t addr, uintptr_t access);

// Microseconds on the Android monotonic clock (excludes system suspend). Timeouts keep
// their deadline on it: GetTickCount64 moves in 15.6 ms steps, and a wait
// that ends a step early would return before Linux's would.
uint64_t MonotonicMicros();
// A deadline `timeout_ms` from now, or ~0 for a negative (infinite) timeout.
uint64_t DeadlineAfter(int timeout_ms);
// Milliseconds left until `deadline`, rounded up; 0 once it has passed.
int MillisUntil(uint64_t deadline);

// Where a Linux path leads on Windows (path.cc,
// docs/decisions/0010-paths.md, 0045-posix-paths-tz-procfs.md).
enum class PathKind {
  kFile,     // a file system path, in `windows`
  kNull,     // /dev/null
  kZero,     // /dev/zero
  kRandom,   // /dev/random, /dev/urandom
  kVirtual,  // a name under /proc, or /etc/timezone: procfs.cc, by `windows`
             // (the normalized name, e.g. "proc/self/status", as UTF-16)
  kBinder,   // /dev/binder, when a binderd serves $GESHER_BINDER (binder.cc)
  kMissing,  // any other name under /dev or /sys
};
PathKind MapPath(const char* path, HostPath* host);

// A Windows path as Linux code sees it: '/' separators, no drive when it is
// the current one, /mnt/<drive>/... when it is another (getcwd, realpath).
std::string LinuxPath(const HostPath& host);

// A Linux path's file on disk, for the calls that take one (stat, open,
// rename, ...): MapPath for kFile, with errno set otherwise: ENOENT for a
// missing or empty name, `special` for a device or virtual file. Returns false
// with errno set when there is no file.
bool DiskPath(const char* path, HostPath* host, int special);
int OpenMapped(const char* path, int linux_flags, mode_t mode);

// unlink (directory false) and rmdir (true) of a mapped path (path.cc).
int PosixDelete(const HostPath& host, bool directory);

// The *at calls' path: one relative to directory fd `dirfd` joined onto its
// path; absolute paths and AT_FDCWD unchanged. False (errno set) if dirfd is
// not a directory.
bool ResolveAt(int dirfd, const char* path, std::string* out);

// Virtual files and directories (procfs.cc), named as MapPath's kVirtual.
extern "C" const unsigned char* gesher_auxv_random(void);
extern "C" const char* gesher_auxv_platform(void);
extern "C" uint64_t gesher_auxv_hwcap(void);
extern "C" uint64_t gesher_auxv_hwcap2(void);
extern "C" const char* gesher_auxv_execfn(void);

namespace procfs {
// S_IFREG, S_IFDIR or S_IFLNK, or 0 when there is no such name.
unsigned Type(const HostPath& name);
// open(): an fd on a snapshot of the file's content; -1 with errno set.
int Open(const HostPath& name, int flags);
// opendir(): the directory's entries (name, d_type); false with errno set.
struct Entry {
  std::string name;
  unsigned char type;
};
bool List(const HostPath& name, std::vector<Entry>* entries);
// readlink(): the link's target as a Linux path; false with errno set.
bool ReadLink(const HostPath& name, std::string* target);
// n for /proc/self/fd/<n> when fd n is open, else -1.
int FdOfLink(const HostPath& name);
// The name's Linux path, as an fd open on it reports it: "/proc/<pid>/maps"
// for proc/self/maps.
std::string LinuxName(const HostPath& name);
// The inode number stat and fstat report for that Linux path.
unsigned long long Inode(const std::string& linux_path);
// What stat and lstat need of a name, from one lookup: its type (as Type()),
// its permission bits, and for a link what following it fails with (Linux
// refuses /proc/<pid>/map_files/* to a process without
// CAP_CHECKPOINT_RESTORE: EPERM; else 0) and n for /proc/self/fd/<n> (else
// -1).
struct NameStatus {
  unsigned type = 0;
  unsigned mode = 0;
  int follow_error = 0;
  int fd = -1;
};
NameStatus Describe(const HostPath& name);
// The times (100 ns units since 1601, FILETIME's) stat and fstat report for
// that Linux path: the process's start for /proc/<pid>/..., boot otherwise.
long long Time(const std::string& linux_path);
// Whether the file behind `file` (a handle of an fd) is one that open() made
// for a name here: its Linux path, its type (S_IFREG, S_IFDIR, or S_IFLNK
// for a link itself, opened O_PATH | O_NOFOLLOW) and, if `mode` is given,
// the permission bits stat gave the name when it was opened. Such an fd
// stays a /proc file for fstat, fstatfs, getdents64, readlink of
// /proc/self/fd/<n> and the *at calls, as Linux's does.
bool DescribeHandle(gesher_handle file, unsigned* type, std::string* linux_path,
                    unsigned* mode = nullptr);
// As DescribeHandle, for a file the caller already knows is
// FILE_ATTRIBUTE_TEMPORARY (only those can be one): one query, of the
// attribute.
bool DescribeTemporaryFile(gesher_handle file, unsigned* type, std::string* linux_path,
                           unsigned* mode = nullptr);
}  // namespace procfs

// Whether the file view mmap made at `address` maps a file mmap was given
// open for writing (O_RDWR): Linux's f_mode of a mapping's file, which
// /proc/<pid>/map_files shows (mman.cc).
bool MappedFileWritable(const void* address);

// Whether the file view mmap made at `address` is MAP_PRIVATE (1) or
// MAP_SHARED (0); -1 when no view of mmap's is there (mman.cc). A private
// view that is not writable is mapped read-only, so its protection alone does
// not tell; /proc/<pid>/maps shows it as "p", as Linux does.
int MappedViewPrivate(const void* address);

// Symbolic links on disk (links.cc): whether a handle opened with
// FILE_FLAG_OPEN_REPARSE_POINT is a symbolic link or junction, and its target
// as a Linux path (relative targets stay relative).
bool IsSymlinkHandle(gesher_handle h);
bool ReadSymlinkHandle(gesher_handle h, std::string* target);

// The IANA id of Windows' time zone (windows_zones.cc), as /etc/timezone holds
// it; "Etc/UTC" if it has none.
std::string WindowsZoneId();

// A new CRT fd open on NUL (fd.cc), which reserves a number for an fd that
// gesher-base serves itself: a socket, eventfd or epoll.
int ReserveFd();

// Rewinds fd's directory stream (dirent_darwin.cc); false when fd has none.
bool DirentRewind(int fd);

struct OpenFileDescription;

// Darwin signals/process (signal_darwin.cc, process_darwin.cc).
int ThreadKill(int tid, int sig);
void DeliverPendingSignals();
sigset_t CurrentMask();
void ReportCrash(int sig, const siginfo_t* info, void* context);
bool CrashTraceEnabled();
bool LastDeliveryRestart();

// PendingSignal / EnqueueProcess / DeliverPendingSignals: gesher/signal_delivery.h
int ProcessKill(int pid, int sig);
long Prctl(int option, va_list args);

#if defined(__APPLE__)
// Darwin netlink (netlink_darwin.cc).
bool IsNetlink(int fd);
int CreateNetlinkSocket(int sock_type, bool nonblocking);
void ForgetNetlink(int fd);
void CopyNetlinkRegistration(int from, int to);
int NetlinkBind(int fd, const struct sockaddr* addr, socklen_t len);
int NetlinkConnect(int fd, const struct sockaddr* addr, socklen_t len);
int NetlinkGetName(int fd, struct sockaddr* addr, socklen_t* len, bool peer);
ssize_t NetlinkSend(int fd, const struct msghdr* msg, int flags);
int NetlinkSetSockOpt(int fd, int level, int name, const void* value, socklen_t len);
int NetlinkGetSockOpt(int fd, int level, int name, void* value, socklen_t* len);
#endif

// Sync fences (fence_darwin.cc).
int CreateSyncFence(const char* name);
void SignalSyncFence(int fd, int status);
bool IsSyncFence(int fd);
void ForgetSyncFence(int fd);
void CopySyncFenceRegistration(int from, int to);
int SyncFenceIoctl(int fd, unsigned long request, void* arg);

// System linker fork hooks (system_linker_darwin.cc).
namespace system_linker {
void LinkerForkLock();
void LinkerForkUnlock();
}  // namespace system_linker

// Font environment fork hooks (font_environment_darwin.cc).
void FontEnvironmentForkLock();
void FontEnvironmentForkUnlock();

// Ptrace state fork hooks (ptrace_state_darwin.cc).
namespace ptrace {
void PtraceForkLock();
void PtraceForkUnlock();
}  // namespace ptrace

// Binder fd classification/adoption (fd_darwin.cc, socket_darwin.cc,
// fence_darwin.cc) and fork hooks (binder_darwin.cc).
bool IsSocketFd(int fd);
int RegisterSocketFd(int fd);
int RegisterFenceFd(int fd);
bool IsEpollFd(int fd);
bool FdIsHostBacked(int fd);
int AdoptBinderFd(int host_fd, uint32_t kind, uint32_t metadata);
void BinderForkLock();
void BinderForkUnlock();

// Revocable file fork hooks (revocable_darwin.cc).
void RevocableForkLock();
void RevocableForkUnlock();

// Stdio registry fork hooks (stdio_darwin.cc).
namespace stdio {
void StdioForkLock();
void StdioForkUnlock();
}  // namespace stdio

// Storage policy fork hooks (storage_policy_darwin.cc).
void StoragePolicyForkLock();
void StoragePolicyForkUnlock();

// Property area fork hooks (system_properties_darwin.cc).
namespace properties {
void PropertiesForkLock();
void PropertiesForkUnlock();
}  // namespace properties

// Structured logging fork hooks (logging_darwin.cc).
namespace logging {
void LoggingForkLock();
void LoggingForkUnlock();
}  // namespace logging

// Darwin inotify (inotify_darwin.cc).
bool IsInotify(int fd);
ssize_t InotifyRead(int fd, void* buf, size_t count);
void ForgetInotify(int fd);
void CopyInotifyRegistration(int from, int to);

// Linux-visible thread ids (signal_darwin.cc): the main thread's tid is
// the pid; other threads get sequential tids, as Linux assigns.
pid_t LinuxTid();
void SetClearTid(int* tid_address);
void FutexWake(const volatile void* addr, int count);
std::vector<pid_t> ListLinuxTids();

// Fork support (process_darwin.cc): every subsystem with process-local
// state exposes a lock pair for the fork set and, where the child's
// state must differ, an AfterFork reset.
void SignalForkLock();
void SignalForkUnlock();
void SignalAfterFork();
void OfdForkLock();
void OfdForkUnlock();
void RecordLockForkLock();
void RecordLockForkUnlock();
void RecordLockAfterFork();
void FutexForkLock();
void FutexForkUnlock();
void FutexAfterFork();
void TimerForkLock();
void TimerForkUnlock();
void TimerAfterFork();
void EventForkLock();
void EventForkUnlock();
void EventAfterFork();
void InotifyForkLock();
void InotifyForkUnlock();
void InotifyAfterFork();
void SocketForkLock();
void SocketForkUnlock();
void SocketAfterFork();
void NetlinkForkLock();
void NetlinkForkUnlock();
void NetlinkAfterFork();
void MemfdForkLock();
void MemfdForkUnlock();
void MmanForkLock();
void MmanForkUnlock();
void ProcfsForkLock();
void ProcfsForkUnlock();
void PthreadForkLock();
void PthreadForkUnlock();
void PthreadAfterFork();

// Darwin event objects (event_darwin.cc).
void ForgetEventObjects(int fd);
void CopyEventRegistration(int from, int to);
void EpollOnClose(int fd);
bool IsEventfd(int fd);
bool IsTimerfd(int fd);
ssize_t EventfdRead(int fd, void* buf, size_t count);
ssize_t EventfdWrite(int fd, const void* buf, size_t count);
ssize_t TimerfdRead(int fd, void* buf, size_t count);

#if defined(__APPLE__)
// Sockaddr conversion between guest (Linux) and host (Darwin) layouts
// (socket_darwin.cc), for netdb.
socklen_t ConvertHostSockaddr(const void* host, socklen_t host_len, struct sockaddr* guest,
                              socklen_t guest_capacity);
bool ConvertGuestSockaddr(const struct sockaddr* guest, socklen_t guest_len, void* host,
                          socklen_t* host_len);
#endif

// Darwin sockets (socket_darwin.cc).
void RegisterSocket(int fd, int domain, int type, int protocol);
void ForgetSocket(int fd);
void CopySocketRegistration(int from, int to);
bool IsSocket(int fd);

// Record-lock close hooks (record_lock_darwin.cc): POSIX locks die with
// any close of the file; OFD locks die at their description's last fd.
void RecordLockOnClose(int fd, const std::shared_ptr<OpenFileDescription>& closing,
                       bool last_fd);

// Roll back a private, unpublished duplication while another guarded user
// alias survives. Retires actual virtual resources/bookkeeping without
// treating internal housekeeping as a user POSIX any-close operation.
int CloseUnpublishedDuplicate(int fd);

// Character devices Windows lacks: a CRT fd on NUL whose reads fd.cc serves.
enum class Device { kZero, kRandom };
// Exact logical device behind a NUL-backed fd; false for ordinary NUL handles.
bool DeviceFromFd(int fd, Device* device);
// Takes over `fd`, which must be open on NUL.
void RegisterDevice(int fd, Device device);
// CRT stream close/reopen bypasses close(). Retire its device OFD slot after
// the real operation, while the descriptor guard still prevents fd reuse.
// On failure the CRT may already have closed the descriptor (e.g. after a
// flush error); a still-open descriptor keeps its marker.
void ForgetStreamDevice(int fd, bool closed_or_replaced);

// Open file description management and file status flags (ofd.cc).
int RegisterOfd(int fd, int flags);
int DupOfd(int old_fd, int new_fd);
void ForgetOfd(int fd);
int GetFileStatusFlags(int fd);
int SetFileStatusFlags(int fd, int flags);
bool IsAppendMode(int fd);
bool IsNonBlockingMode(int fd);
// memfd seals (memfd_seals.cc): stored on the file, so every descriptor of it,
// in any process, shares them. Descriptors known to be memfds are registered.
bool InitMemfdSeals(gesher_handle file, bool allow_sealing);
void RegisterMemfd(int fd);
void ForgetMemfd(int fd);
bool IsRegisteredMemfd(int fd);
// After receiving a descriptor from another process (Binder): registers it if
// its file carries seals.
void RegisterMemfdIfSealed(int fd, gesher_handle file);
// Sockets in Binder transactions (socket.cc; ADR 0088 phase 3). A socket fd
// travels as its SOCKET handle, which binderd duplicates like any other handle,
// with its open description's state as metadata (in the fd object's
// pad_flags, which the kernel ABI leaves unused), since a SOCKET does not
// carry Gesher's state. kTransferredSocket marks such metadata.
inline constexpr uint32_t kTransferredSocket = 0x1;
// False if fd is not a socket; else its handle and description's metadata.
bool TransferSocket(int fd, uintptr_t* socket, uint64_t* metadata);
// A new fd for `socket`, this process's own handle (taken over, closed on
// failure), with the description `metadata` describes; -1 with errno.
int AdoptSocket(uintptr_t socket, uint64_t metadata);
// dup/dup2/F_DUPFD: `to` is a memfd exactly when `from` is.
void CopyMemfdRegistration(int from, int to);
// fcntl F_GET_SEALS / F_ADD_SEALS: -1 with errno (EINVAL for another file).
int GetMemfdSeals(int fd);
int AddMemfdSeals(int fd, unsigned seals);
// 0, or the errno (EPERM) the file's seals give a write of `length` bytes at
// `offset` (or at the descriptor's position), or a resize to `new_size`.
int MemfdWriteError(int fd, bool at_position, uint64_t offset, uint64_t length);
int MemfdResizeError(int fd, uint64_t new_size);
// fallocate up to `end`: EPERM only when it would grow an F_SEAL_GROW memfd.
int MemfdGrowError(int fd, uint64_t end);
// A MAP_SHARED mapping of fd: EPERM when writable and write-sealed; sets
// *deny_write when a write seal must keep the mapping from becoming writable.
// A writable mapping of a memfd also yields a lease in *write_lease (which the
// caller must supply for a writable request): F_SEAL_WRITE answers EBUSY for as
// long as any lease of the file lives, in any process. The mapping's owner holds
// the lease until the last page of the mapping is unmapped (or the process
// dies, when the OS releases it); an error returns no lease.
int MemfdSharedMapError(int fd, bool writable, bool* deny_write,
                        std::shared_ptr<void>* write_lease);
// Snapshot I/O must check the pinned object, never a recycled descriptor.
bool FileHasMemfdSeals(gesher_handle file);
int MemfdWriteHandleError(gesher_handle file, bool at_position, uint64_t offset,
                          uint64_t length, bool append);
int MemfdResizeHandleError(gesher_handle file, uint64_t new_size);
int MemfdGrowHandleError(gesher_handle file, uint64_t end);
int MemfdSharedMapHandleError(gesher_handle file, bool writable, bool* deny_write,
                               std::shared_ptr<void>* write_lease);
// In a forked child (ADR 0092): a write lease the child inherited with its
// mapping becomes the child's own (its byte-range lock was the parent's).
void RenewMemfdWriteLeaseInChild(void* write_lease);

}  // namespace gesher
