// Host libc entry points for the Darwin backend. gesher-base defines the
// POSIX names itself (open, read, ...), so the backend reaches libSystem's
// through the host dlsym bootstrapped by HostDlsym() below -- never through
// the unqualified dlsym symbol, which is gesher's own definition in this
// library (see HostDlsym).
#pragma once

#include <dlfcn.h>
#include <stddef.h>
#include <sys/types.h>

namespace gesher {
namespace host {

using DlsymFn = void* (*)(void*, const char*);

// libSystem's dlsym, bootstrapped in dlfcn_darwin.cc by scanning dyld's
// image list and parsing libdyld's export trie for _dlsym. Resolve must
// never call the unqualified dlsym symbol: this library defines dlsym
// itself, so that call bound to gesher's own definition, whose bootstrap
// called Resolve("dlsym") and re-entered its own function-local static
// initialiser -- the __cxa_guard recursive-init abort that killed
// base_smoke with exit 134. The bootstrap is lock-free (atomics only),
// so Resolve is safe from static initialisers and host signal handlers.
// Never returns nullptr: a failed bootstrap traps with no diagnostic
// write (F-B3-1, F75-4 -- gesher's own write() would re-enter the
// failed bootstrap), so callers need no null path. The nullptr checks in Resolve
// below are dead but harmless.
DlsymFn HostDlsym();

template <typename Fn>
Fn Resolve(const char* name) {
  DlsymFn host_dlsym = HostDlsym();
  if (host_dlsym == nullptr) return nullptr;
  // Darwin RTLD_NEXT is -1, spelled out so the guest <dlfcn.h> values
  // cannot drift this host call. RTLD_NEXT finds libSystem only under
  // the static link: gesher_posix is STATIC and linked into the
  // executable, so "next" after the executable is libSystem. Built as
  // a dylib loaded after libSystem, RTLD_NEXT would skip it and this
  // lookup would need a different handle.
  return reinterpret_cast<Fn>(host_dlsym(reinterpret_cast<void*>(-1), name));
}

using ReadFn = ssize_t (*)(int, void*, size_t);
using WriteFn = ssize_t (*)(int, const void*, size_t);
using PreadFn = ssize_t (*)(int, void*, size_t, off_t);
using PwriteFn = ssize_t (*)(int, const void*, size_t, off_t);
using LseekFn = off_t (*)(int, off_t, int);
using CloseFn = int (*)(int);
using DupFn = int (*)(int);
using Dup2Fn = int (*)(int, int);
using FcntlFn = int (*)(int, int, ...);
using OpenFn = int (*)(const char*, int, ...);
using FsyncFn = int (*)(int);
using IsattyFn = int (*)(int);

inline ReadFn read() {
  static ReadFn fn = Resolve<ReadFn>("read");
  return fn;
}
inline WriteFn write() {
  static WriteFn fn = Resolve<WriteFn>("write");
  return fn;
}
inline PreadFn pread() {
  static PreadFn fn = Resolve<PreadFn>("pread");
  return fn;
}
inline PwriteFn pwrite() {
  static PwriteFn fn = Resolve<PwriteFn>("pwrite");
  return fn;
}
inline LseekFn lseek() {
  static LseekFn fn = Resolve<LseekFn>("lseek");
  return fn;
}
inline CloseFn close() {
  static CloseFn fn = Resolve<CloseFn>("close");
  return fn;
}
inline DupFn dup() {
  static DupFn fn = Resolve<DupFn>("dup");
  return fn;
}
inline Dup2Fn dup2() {
  static Dup2Fn fn = Resolve<Dup2Fn>("dup2");
  return fn;
}
inline FcntlFn fcntl() {
  static FcntlFn fn = Resolve<FcntlFn>("fcntl");
  return fn;
}
inline OpenFn open() {
  static OpenFn fn = Resolve<OpenFn>("open");
  return fn;
}
inline FsyncFn fsync() {
  static FsyncFn fn = Resolve<FsyncFn>("fsync");
  return fn;
}
inline IsattyFn isatty() {
  static IsattyFn fn = Resolve<IsattyFn>("isatty");
  return fn;
}

}  // namespace host
}  // namespace gesher

namespace gesher {
namespace host {

// Stat family. The shadow <sys/stat.h> on Darwin is Darwin's own struct
// stat (include_next), so host results fill it directly.
struct HostStat;
using StatFn = int (*)(const char*, void*);
using FstatFn = int (*)(int, void*);
using FstatatFn = int (*)(int, const char*, void*, int);
using AccessFn = int (*)(const char*, int);
using FaccessatFn = int (*)(int, const char*, int, int);
using RenameFn = int (*)(const char*, const char*);
using RenameatFn = int (*)(int, const char*, int, const char*);
using UnlinkFn = int (*)(const char*);
using UnlinkatFn = int (*)(int, const char*, int);
using RmdirFn = int (*)(const char*);
using MkdirFn = int (*)(const char*, mode_t);
using MkdiratFn = int (*)(int, const char*, mode_t);
using ChdirFn = int (*)(const char*);
using FchdirFn = int (*)(int);
using ChmodFn = int (*)(const char*, mode_t);
using FchmodFn = int (*)(int, mode_t);
using FchmodatFn = int (*)(int, const char*, mode_t, int);
using ChownFn = int (*)(const char*, uid_t, gid_t);
using FchownFn = int (*)(int, uid_t, gid_t);
using FchownatFn = int (*)(int, const char*, uid_t, gid_t, int);
using SymlinkFn = int (*)(const char*, const char*);
using SymlinkatFn = int (*)(const char*, int, const char*);
using ReadlinkFn = ssize_t (*)(const char*, char*, size_t);
using ReadlinkatFn = ssize_t (*)(int, const char*, char*, size_t);
using LinkFn = int (*)(const char*, const char*);
using LinkatFn = int (*)(int, const char*, int, const char*, int);
using TruncateFn = int (*)(const char*, off_t);
using FtruncateFn = int (*)(int, off_t);
using GetcwdFn = char* (*)(char*, size_t);
using RealpathFn = char* (*)(const char*, char*);
using UtimensatFn = int (*)(int, const char*, const void*, int);
using FutimensFn = int (*)(int, const void*);
using MkfifoFn = int (*)(const char*, mode_t);
using MknodFn = int (*)(const char*, mode_t, dev_t);
using UmaskFn = mode_t (*)(mode_t);
using RenameatxNpFn = int (*)(int, const char*, int, const char*, unsigned int);

inline StatFn stat() { static StatFn fn = Resolve<StatFn>("stat"); return fn; }
inline StatFn lstat() { static StatFn fn = Resolve<StatFn>("lstat"); return fn; }
inline FstatFn fstat() { static FstatFn fn = Resolve<FstatFn>("fstat"); return fn; }
inline FstatatFn fstatat() { static FstatatFn fn = Resolve<FstatatFn>("fstatat"); return fn; }
inline AccessFn access() { static AccessFn fn = Resolve<AccessFn>("access"); return fn; }
inline FaccessatFn faccessat() { static FaccessatFn fn = Resolve<FaccessatFn>("faccessat"); return fn; }
inline RenameFn rename() { static RenameFn fn = Resolve<RenameFn>("rename"); return fn; }
inline RenameatFn renameat() { static RenameatFn fn = Resolve<RenameatFn>("renameat"); return fn; }
inline UnlinkFn unlink() { static UnlinkFn fn = Resolve<UnlinkFn>("unlink"); return fn; }
inline UnlinkatFn unlinkat() { static UnlinkatFn fn = Resolve<UnlinkatFn>("unlinkat"); return fn; }
inline RmdirFn rmdir() { static RmdirFn fn = Resolve<RmdirFn>("rmdir"); return fn; }
inline MkdirFn mkdir() { static MkdirFn fn = Resolve<MkdirFn>("mkdir"); return fn; }
inline MkdiratFn mkdirat() { static MkdiratFn fn = Resolve<MkdiratFn>("mkdirat"); return fn; }
inline ChdirFn chdir() { static ChdirFn fn = Resolve<ChdirFn>("chdir"); return fn; }
inline FchdirFn fchdir() { static FchdirFn fn = Resolve<FchdirFn>("fchdir"); return fn; }
inline ChmodFn chmod() { static ChmodFn fn = Resolve<ChmodFn>("chmod"); return fn; }
inline FchmodFn fchmod() { static FchmodFn fn = Resolve<FchmodFn>("fchmod"); return fn; }
inline FchmodatFn fchmodat() { static FchmodatFn fn = Resolve<FchmodatFn>("fchmodat"); return fn; }
inline ChownFn chown() { static ChownFn fn = Resolve<ChownFn>("chown"); return fn; }
inline ChownFn lchown() { static ChownFn fn = Resolve<ChownFn>("lchown"); return fn; }
inline FchownFn fchown() { static FchownFn fn = Resolve<FchownFn>("fchown"); return fn; }
inline FchownatFn fchownat() { static FchownatFn fn = Resolve<FchownatFn>("fchownat"); return fn; }
inline SymlinkFn symlink() { static SymlinkFn fn = Resolve<SymlinkFn>("symlink"); return fn; }
inline SymlinkatFn symlinkat() { static SymlinkatFn fn = Resolve<SymlinkatFn>("symlinkat"); return fn; }
inline ReadlinkFn readlink() { static ReadlinkFn fn = Resolve<ReadlinkFn>("readlink"); return fn; }
inline ReadlinkatFn readlinkat() { static ReadlinkatFn fn = Resolve<ReadlinkatFn>("readlinkat"); return fn; }
inline LinkFn link() { static LinkFn fn = Resolve<LinkFn>("link"); return fn; }
inline LinkatFn linkat() { static LinkatFn fn = Resolve<LinkatFn>("linkat"); return fn; }
inline TruncateFn truncate() { static TruncateFn fn = Resolve<TruncateFn>("truncate"); return fn; }
inline FtruncateFn ftruncate() { static FtruncateFn fn = Resolve<FtruncateFn>("ftruncate"); return fn; }
inline GetcwdFn getcwd() { static GetcwdFn fn = Resolve<GetcwdFn>("getcwd"); return fn; }
inline RealpathFn realpath() { static RealpathFn fn = Resolve<RealpathFn>("realpath"); return fn; }
inline UtimensatFn utimensat() { static UtimensatFn fn = Resolve<UtimensatFn>("utimensat"); return fn; }
inline FutimensFn futimens() { static FutimensFn fn = Resolve<FutimensFn>("futimens"); return fn; }
inline MkfifoFn mkfifo() { static MkfifoFn fn = Resolve<MkfifoFn>("mkfifo"); return fn; }
inline MknodFn mknod() { static MknodFn fn = Resolve<MknodFn>("mknod"); return fn; }
inline UmaskFn umask() { static UmaskFn fn = Resolve<UmaskFn>("umask"); return fn; }
inline RenameatxNpFn renameatx_np() { static RenameatxNpFn fn = Resolve<RenameatxNpFn>("renameatx_np"); return fn; }

// Directory streams (host DIR is opaque).
using FdopendirFn = void* (*)(int);
using ReaddirFn = void* (*)(void*);
using ClosedirFn = int (*)(void*);
using RewinddirFn = void (*)(void*);

inline FdopendirFn fdopendir() { static FdopendirFn fn = Resolve<FdopendirFn>("fdopendir"); return fn; }
inline ReaddirFn readdir() { static ReaddirFn fn = Resolve<ReaddirFn>("readdir"); return fn; }
inline ClosedirFn closedir() { static ClosedirFn fn = Resolve<ClosedirFn>("closedir"); return fn; }
inline RewinddirFn rewinddir() { static RewinddirFn fn = Resolve<RewinddirFn>("rewinddir"); return fn; }

}  // namespace host
}  // namespace gesher

namespace gesher {
namespace host {

using MmapFn = void* (*)(void*, size_t, int, int, int, off_t);
using MunmapFn = int (*)(void*, size_t);
using MprotectFn = int (*)(void*, size_t, int);
using MadviseFn = int (*)(void*, size_t, int);
using MsyncFn = int (*)(void*, size_t, int);
using MlockFn = int (*)(const void*, size_t);
using MunlockallFn = int (*)();

inline MmapFn mmap() { static MmapFn fn = Resolve<MmapFn>("mmap"); return fn; }
inline MunmapFn munmap() { static MunmapFn fn = Resolve<MunmapFn>("munmap"); return fn; }
inline MprotectFn mprotect() { static MprotectFn fn = Resolve<MprotectFn>("mprotect"); return fn; }
inline MadviseFn madvise() { static MadviseFn fn = Resolve<MadviseFn>("madvise"); return fn; }
inline MsyncFn msync() { static MsyncFn fn = Resolve<MsyncFn>("msync"); return fn; }
inline MlockFn mlock() { static MlockFn fn = Resolve<MlockFn>("mlock"); return fn; }
inline MlockFn munlock() { static MlockFn fn = Resolve<MlockFn>("munlock"); return fn; }
inline MunlockallFn munlockall() { static MunlockallFn fn = Resolve<MunlockallFn>("munlockall"); return fn; }

}  // namespace host
}  // namespace gesher

namespace gesher {
namespace host {

using SetsockoptFn = int (*)(int, int, int, const void*, unsigned int);
using GetsockoptFn = int (*)(int, int, int, void*, unsigned int*);

inline SetsockoptFn setsockopt() { static SetsockoptFn fn = Resolve<SetsockoptFn>("setsockopt"); return fn; }
inline GetsockoptFn getsockopt() { static GetsockoptFn fn = Resolve<GetsockoptFn>("getsockopt"); return fn; }

}  // namespace host
}  // namespace gesher

namespace gesher {
namespace host {

using SocketFn = int (*)(int, int, int);
using SocketpairFn = int (*)(int, int, int, int*);

inline SocketFn socket() { static SocketFn fn = Resolve<SocketFn>("socket"); return fn; }
inline SocketpairFn socketpair() { static SocketpairFn fn = Resolve<SocketpairFn>("socketpair"); return fn; }

}  // namespace host
}  // namespace gesher
