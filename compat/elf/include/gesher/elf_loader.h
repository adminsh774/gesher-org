// gesher: an ELF loader for x86-64 Android shared objects on Windows.
//
// Android apps ship their native code as ELF .so files built by the NDK for
// Linux. Windows cannot load them; LoadLibrary wants PE. This loader maps an
// ELF64 x86-64 shared object into memory itself (through gesher-base's mmap /
// mprotect), applies its relocations, resolves its DT_NEEDED dependencies and
// undefined symbols against the bionic shim (compat/bionic) and other loaded
// objects, runs its init arrays, and looks up its exported symbols. The result
// is a handle usable like dlopen's: JNI_OnLoad and Java_* entry points are
// found through Lookup().
//
// See docs/native-libs.md and docs/decisions/0014-native-libs-*.md.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <string>
#include <vector>

namespace gesher::elf {

// A loaded ELF object. Opaque; created by Load(), owned by the loader.
struct Library;

// Resolves a symbol the loaded object imports but none of the ELF objects on
// its dependency graph define: the bionic shim's libc/libm/libdl/liblog/...
// symbols. Returns the address, or nullptr if unknown.
using SymbolResolver = std::function<void*(const char* name)>;

// Registers the process-wide resolver for symbols not found among loaded ELF
// objects (compat/bionic installs it). Without one, only self-contained
// objects load.
void SetBionicResolver(SymbolResolver resolver);

// Options for a load.
struct LoadOptions {
  // Directories searched for a DT_NEEDED soname, in order, before the resolver.
  // The APK's extracted lib/x86_64 goes here.
  std::vector<std::string> search_paths;
  // When true, missing DT_NEEDED libraries that the bionic resolver can satisfy
  // symbol-by-symbol (libc.so, libm.so, libdl.so, liblog.so, libandroid.so,
  // libc++_shared.so provided by the shim) are not an error.
  bool allow_shimmed_needed = true;
  // When true, an undefined function import that nothing defines is bound to
  // a stub that reports it when called (SetUnresolvedHandler), and an
  // undefined data import to a placeholder in an inaccessible region whose
  // use names the symbol and aborts, instead of failing the load. TLS imports
  // must always resolve.
  bool stub_unresolved_functions = true;
  // Only the initial dynamic executable, before its dependencies. Enables
  // link-time local-exec TLS offsets when its PT_TLS layout is compatible.
  bool main_executable = false;
  // Address space the caller reserved for the object (android_dlopen_ext's
  // ANDROID_DLEXT_RESERVED_ADDRESS / _HINT): with use_reserved, the object's load
  // span (page_end(max p_vaddr + p_memsz) - page_start(min p_vaddr)) must fit
  // in [reserved_addr, reserved_addr + reserved_size), and the object is then
  // loaded with its first page at reserved_addr, its segments mapped
  // MAP_FIXED over the caller's mapping. The reservation stays the caller's:
  // what lies beyond the span is left as it was; pages of the span between
  // segments are PROT_NONE (left as the caller mapped them when the segments
  // are file views, mapped PROT_NONE when they are copied); a failed load
  // maps exactly the ranges it mapped back PROT_NONE instead of unmapping
  // them. An object that does not fit fails the load (reserved_hint false)
  // without touching the reservation, or is loaded elsewhere (reserved_hint
  // true). Only the object named by the load: its dependencies are loaded
  // anywhere. reserved_addr must be page aligned when the object fits (only
  // the span is checked against the end of the address space, not
  // reserved_size), and every mapping the load will make must replace pages
  // of one mapping of the caller's (gesher-base's MAP_FIXED condition);
  // otherwise the load fails before anything is mapped. The object stays
  // resident after its last dlclose; if the caller unmaps the reservation,
  // ForgetReservedMappings.
  bool use_reserved = false;
  void* reserved_addr = nullptr;
  size_t reserved_size = 0;
  bool reserved_hint = false;
  // RTLD_NOLOAD: return an object already loaded (with another reference),
  // never map one.
  bool no_load = false;
  // RTLD_NODELETE: the object, once returned, is never unloaded (as an object
  // with DF_1_NODELETE). RTLD_GLOBAL alone does not keep it resident.
  bool keep_resident = false;
  // LoadFileRange with ANDROID_DLEXT_FORCE_LOAD: an object already loaded from
  // the path is not returned (this loader cannot map a second copy).
  bool reject_loaded_file = false;
};

// Loads the ELF object at `path`. On success returns a handle and runs its
// init functions; on failure returns nullptr and sets *error. The file must be
// an ELF64 little-endian x86-64 ET_DYN object. Every handle returned by Load,
// LoadFromMemory, LoadFileRange and OpenLoaded holds one reference, which
// Close releases (dlopen/dlclose).
Library* Load(const char* path, std::string* error, const LoadOptions& options = {});

// Loads from a buffer already in memory (e.g. a segment read from the APK zip).
// `name` names it for diagnostics and soname matching.
Library* LoadFromMemory(const char* name, const void* data, size_t size, std::string* error,
                        const LoadOptions& options = {});

// Loads the ELF object stored as the `size` bytes at `offset` of the open file
// `fd` (borrowed: the loader uses a duplicate of it, so the file mapped is the
// one the caller examined): a library stored uncompressed in an APK, which
// bionic's linker opens from a "base.apk!/lib/x86_64/libfoo.so" path
// (docs/native-libs.md).
// `offset` must be page aligned (4096); segments are mapped from the file
// there, as from a file of their own, and must lie within the range. The
// object is named by `path` (bionic: the APK's realpath + "!/" + the entry),
// which dladdr and dl_iterate_phdr report and which is its soname unless it
// has a DT_SONAME. A second load of the same `path` returns the same object
// (matched by that string, not by the file's device and inode as bionic
// does); a library of the same base name loaded from elsewhere is a
// different one, in both directions (Load() never returns an object loaded
// by this). `was_loaded`, when given, tells whether the object was already
// loaded (decided under the same lock as the load); with
// options.reject_loaded_file such an object is not returned (FORCE_LOAD),
// and with options.no_load only such an object is (RTLD_NOLOAD).
Library* LoadFileRange(const char* path, int fd, uint64_t offset, uint64_t size,
                       std::string* error, const LoadOptions& options = {},
                       bool* was_loaded = nullptr);
// The object LoadFileRange loaded as `path`, or nullptr. Takes no reference:
// the result may be unloaded by another thread's dlclose.
Library* FindFileRange(const char* path);

// The address of exported symbol `name` in `library` (and its dependencies),
// or nullptr. STT_GNU_IFUNC symbols are resolved to their target.
void* Lookup(Library* library, const char* name);

// Looks up `name` across every loaded ELF object (for RTLD_DEFAULT-style
// lookup, and for the bionic resolver to find symbols one object exports to
// another). nullptr if not found.
void* LookupGlobal(const char* name);

// Resolves `name` through the bionic resolver (SetBionicResolver) alone: the
// host (shim) definition, or nullptr. The arm64 translator wraps some of them.
void* ResolveBionic(const char* name);

// Is `library` an arm64-v8a object (run by the arm64 translator, ADR 0047)?
bool IsAarch64(Library* library);

// Opens the already-loaded object whose soname or file base name is `name`
// with another reference (dlopen of a bare name), running its constructors if
// they have not started. Returns nullptr on a miss.
Library* OpenLoaded(const char* name, bool keep_resident = false);

// Returns the already-loaded object whose soname or file base name is `name`,
// or nullptr, without taking a reference or starting its constructors.
Library* Find(const char* name);

// The soname (DT_SONAME, else the file base name) of a loaded object.
const char* Soname(Library* library);

// Releases one reference that Load, LoadFromMemory, LoadFileRange or
// OpenLoaded returned (dlclose). When no reference, pin or dependent keeps a
// load group, its finalizers run (DT_FINI_ARRAY in reverse, then DT_FINI, in
// reverse order of initialization) and its mappings are removed, as bionic
// unloads a library at its last reference; a later load maps it afresh.
// Returns false for a handle that is not loaded or holds no reference.
bool Close(Library* library);

// The ELF object whose mapping contains `address`, for a runtime-owned
// callback whose lifetime can outlast a public handle; null when no object
// contains it. The object stays mapped until ReleaseLifetimePin (null is
// accepted).
Library* RetainForAddress(const void* address);
void ReleaseLifetimePin(Library* library);
// The ELF object whose mapping contains `address` is never unloaded (the
// process-lifetime callbacks of atexit(nullptr dso) and pthread_atfork). Takes
// no loader lock: applied by the next collection.
void KeepResidentForAddress(const void* address);

// The app unmaps or maps over [addr, addr + length) (munmap, MAP_FIXED), which
// it may do with its reservation after dlclose (android_dlopen_ext): an object
// loaded into a reservation there is gone, and is taken out of every list
// (dlsym, dl_iterate_phdr, dladdr, symbol binding of later loads, the arm64
// translator's code ranges) without running any of its code, so no lookup
// reads its unmapped tables. The shim calls it once the operation is sure to be
// carried out (fs_rewrite.cc).
void ForgetReservedMappings(const void* addr, size_t length);

// What dl_iterate_phdr reports for one loaded object.
struct PhdrInfo {
  uintptr_t addr = 0;            // load bias
  const char* name = "";         // soname
  // The file the object was loaded from, made absolute (realpath): what
  // bionic's dl_iterate_phdr gives as dlpi_name. For an object loaded from
  // memory, the name LoadFromMemory was given.
  const char* path = "";
  const void* phdr = nullptr;    // Elf64_Phdr[phnum], inside the mapping
  uint16_t phnum = 0;
  size_t tls_modid = 0;          // 0 when the object has no PT_TLS
  uint64_t adds = 0;             // objects loaded so far (dlpi_adds)
  uint64_t subs = 0;             // objects unloaded so far (dlpi_subs)
};

// Calls `fn` for each loaded (not closed) object, in load order, until it
// returns a non-zero value, which is returned. 0 if every call returned 0.
int ForEachLoaded(const std::function<int(const PhdrInfo&)>& fn);

// For dladdr: the object containing `addr` and the closest exported symbol at
// or below it. Returns false if `addr` is in no loaded object.
struct AddressInfo {
  const char* soname = "";
  const char* path = "";         // as PhdrInfo::path: bionic's dladdr dli_fname
  void* base = nullptr;          // the mapping's start
  const char* symbol = nullptr;  // nullptr if no symbol covers it
  void* symbol_addr = nullptr;
};
bool FindAddress(const void* addr, AddressInfo* info);

// Called (System V ABI, from loaded code) when the object calls a function
// that no loaded object or the shim defines. The loader binds such imports to
// a per-symbol stub that passes the name here, so an object whose unused
// imports are missing still loads. Without a handler the stub aborts.
using UnresolvedHandler = void (*)(const char* name);
void SetUnresolvedHandler(UnresolvedHandler handler);

// Called under the loader lock when a library's code is withdrawn (its last
// close, or its reservation replaced): [base, base + size) names nothing from
// now on, and another library, of either architecture, may be mapped there
// next. For caches keyed by a code address. It must not call the loader.
using UnloadObserver = void (*)(const void* base, size_t size);
void SetUnloadObserver(UnloadObserver observer);

// Per-thread setup: builds this thread's bionic TLS block and stores its
// thread pointer in the TEB slot that the loaded code's rewritten %fs:0
// accesses read (ADR 0014). Call on every thread that will enter loaded native
// code with initial-exec TLS; the stack guard (%fs:0x28, rewritten to the TEB)
// and __tls_get_addr work without it. Safe to call more than once. Returns
// false only if no inline TLS slot or memory is available.
bool SetupThreadTls();

// What the loader's %fs rewrite did to an object (fs_rewrite.h).
struct FsRewriteCounts {
  size_t stack_guard = 0;      // %fs:0x28 -> %gs:0x30
  size_t thread_pointer = 0;   // %fs:0 -> %gs:<TLS slot>
  size_t stubbed = 0;          // %fs:(%reg) replayed out of line
  size_t trapped = 0;          // not rewritable: int3 + diagnostic if reached
  size_t decode_errors = 0;    // bytes skipped while decoding code
  size_t bytes_decoded = 0;
  bool used_unwind_info = false;  // .eh_frame_hdr supplied ranges or boundary anchors
  size_t syscalls = 0;         // raw `syscall` instructions turned into emulated traps
  bool self_unpacking = false; // code unpacked at run time: rewritten on first execution
};
FsRewriteCounts FsRewrites(Library* library);

// --- Raw system calls and code made at run time (ADR 0084) --------------------
// A raw Linux x86-64 system call made by loaded code (a `syscall` instruction
// the loader turned into a trap): `nr` and the six arguments as the kernel
// takes them; returns the kernel's result, or -errno. The bionic shim installs
// it (it maps the call to its own functions); without one every raw system
// call returns -ENOSYS.
using RawSyscallHandler = int64_t (*)(int64_t nr, const int64_t args[6]);
void SetRawSyscallHandler(RawSyscallHandler handler);

// mprotect/mmap/munmap for loaded code (the bionic shim's): as gesher-base's,
// except that pages of a loaded x86-64 object that are made executable are
// kept non-executable until their first execution, when the loader rewrites
// the code then in them (%fs accesses, raw system calls) and gives them the
// requested protection. Same results and errno as mprotect/mmap/munmap.
// `raw_syscall`: the call is a raw system call of loaded code (a packer's
// unpacker); executable memory it maps or protects outside every loaded
// object waits for its first execution too (UPX 5 maps its decompressor from
// a memfd). libc's mmap/mprotect (a JIT's) leave such memory as asked.
int ProtectLoadedMemory(void* addr, size_t len, int prot, bool raw_syscall = false);
// Calls `watch` when loaded code is about to make memory in [lo, hi) writable:
// ProtectLoadedMemory with PROT_WRITE, or MapLoadedMemory with MAP_FIXED over
// it (an inline hook patching code there), before the change. One range at a
// time (the ART symbol layer's code, ADR 0098); a null `watch` removes it.
// `watch` runs on the caller's thread, without the loader's locks held.
using CodeWriteWatch = void (*)();
void WatchCodeWrites(uintptr_t lo, uintptr_t hi, CodeWriteWatch watch);
void* MapLoadedMemory(void* addr, size_t len, int prot, int flags, int fd, int64_t offset,
                      bool raw_syscall = false);
int UnmapLoadedMemory(void* addr, size_t len);
// msync for loaded code: also writes back the private copies made of shared
// file mappings gesher-base cannot place (MapLoadedMemory), as munmap does.
int SyncLoadedMemory(void* addr, size_t len, int flags);

// __tls_get_addr's worker: the address of loaded module `module_id`'s TLS
// variable at `offset` in the current thread. The bionic shim wraps this as the
// System V __tls_get_addr the loaded code calls for general-dynamic TLS.
void* TlsGetAddr(size_t module_id, size_t offset);

// --- Executables (docs/exec.md) ----------------------------------------------
// An Android executable is a PIE: an ET_DYN object with PT_INTERP
// (/system/bin/linker64) whose entry point is the NDK's _start. Load() maps it
// like a shared object; the launcher (compat/elf/exec) then enters it.

// What a launcher needs to start a loaded executable at its entry point.
struct ExecutableInfo {
  void* entry = nullptr;        // e_entry + load bias (_start); null if e_entry is 0
  const void* phdr = nullptr;   // Elf64_Phdr[phnum] inside the mapping (AT_PHDR)
  uint16_t phnum = 0;           // AT_PHNUM
  void* base = nullptr;         // the mapping's start
  bool has_interp = false;      // PT_INTERP present: built as an executable
  bool aarch64 = false;         // an arm64-v8a program: entered through the translator
};
// Fills `info` for `library`; false if `library` is null.
bool GetExecutableInfo(Library* library, ExecutableInfo* info);

// The (argc, argv, envp) that init functions (DT_PREINIT_ARRAY, DT_INIT,
// DT_INIT_ARRAY) are called with from now on, as bionic's linker calls them.
// Until this is called they get argc 0 and null argv/envp. The arrays must
// outlive every later load.
void SetInitArguments(int argc, char** argv, char** envp);

}  // namespace gesher::elf
