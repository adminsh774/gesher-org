// gesher: the ELF loader (gesher/elf_loader.h). See docs/native-libs.md.

#include <gesher/elf_loader.h>

#include <elf.h>
#include <link.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef _WIN32
#include <io.h>
#endif

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include <gesher/application_target_sdk.h>
// On macOS arm64 the guest architecture is the host architecture: arm64
// objects execute natively instead of through the Dynarmic translator
// (ADR 0047), and x86-64 objects are refused (no in-process translation).
#ifndef GESHER_ELF_NATIVE_ARM64
#if defined(__APPLE__) && defined(__aarch64__)
#define GESHER_ELF_NATIVE_ARM64 1
#endif
#endif
#ifndef GESHER_ELF_NATIVE_ARM64
#include <gesher/arm64_runtime.h>
#endif
// The fork set (gesher/fork.h); a host test that compiles this file alone
// supplies a stub of it, or none.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

#include "fs_rewrite.h"
#include "tls.h"

// Whether gesher-base's mmap is placeholder-based (compat/posix/src/mman.cc):
// MAP_FIXED file views inside a reservation, executable file views.
extern "C" int gesher_mmap_placeholders(void);
#ifdef GESHER_ELF_NATIVE_ARM64
extern "C" int gesher_jit_write_enter(void);
extern "C" int gesher_jit_write_exit(void);
#endif
// Whether mmap(addr, length, ..., MAP_PRIVATE | MAP_FIXED, ...) replaces only
// gesher-base's own mappings there (compat/posix/src/mman.cc).
extern "C" int gesher_mmap_fixed_replaces(const void* addr, size_t length);

// DT_RELR's entry type; this elf.h predates it.
using Elf64_Relr = uint64_t;

// Android's own dynamic tags: packed relocations (lld/relocation_packer
// --pack-dyn-relocs=android, "APS2") and the pre-standard RELR tags.
#ifndef DT_ANDROID_RELA
#define DT_ANDROID_RELA 0x60000011
#endif
#ifndef DT_ANDROID_RELASZ
#define DT_ANDROID_RELASZ 0x60000012
#endif
#ifndef DT_ANDROID_RELR
#define DT_ANDROID_RELR 0x6fffe000
#endif
#ifndef DT_ANDROID_RELRSZ
#define DT_ANDROID_RELRSZ 0x6fffe001
#endif

// AArch64 e_machine and relocations (this elf.h defines most, but guard each
// in case the toolchain's headers differ).
#ifndef EM_AARCH64
#define EM_AARCH64 183
#endif
#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif
#ifndef R_AARCH64_RELATIVE
#define R_AARCH64_RELATIVE 1027
#endif
#ifndef R_AARCH64_COPY
#define R_AARCH64_COPY 1024
#endif
#ifndef R_AARCH64_TLS_DTPMOD64
#define R_AARCH64_TLS_DTPMOD64 1028
#endif
#ifndef R_AARCH64_TLS_DTPOFF64
#define R_AARCH64_TLS_DTPOFF64 1029
#endif
#ifndef R_AARCH64_TLS_TPREL64
#define R_AARCH64_TLS_TPREL64 1030
#endif
#ifndef R_AARCH64_TLSDESC
#define R_AARCH64_TLSDESC 1031
#endif
#ifndef R_AARCH64_IRELATIVE
#define R_AARCH64_IRELATIVE 1032
#endif

// Loaded Android code is System V ABI on x86-64 (docs/decisions/0006-managed-abi.md), so
// every call into it (init, ifunc resolvers) goes through a sysv_abi pointer.
// On AArch64, AAPCS64 is the standard calling convention for both guest and host.
#if defined(GESHER_ELF_NATIVE_ARM64)
#define SYSV
#elif defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV
#endif

namespace gesher::elf {

#ifdef GESHER_ELF_NATIVE_ARM64
// No %fs rewrite runs on native arm64, so no registration is ever created;
// the destructor exists only to complete the unique_ptr in Library.
FsRewriteRegistration::~FsRewriteRegistration() = default;
#endif

namespace {

constexpr size_t kPageSize = 0x1000;

// --- host platform primitives -------------------------------------------------
// The loader maps segments through gesher-base's mmap/mprotect on both
// platforms; only stub pages, the unresolved-data region, the file view,
// icache flushes and the caller-range give-back fallback touch the host
// directly.

int HostPid() {
#ifdef _WIN32
  return static_cast<int>(GetCurrentProcessId());
#else
  return static_cast<int>(getpid());
#endif
}

size_t HostPageSize() {
#ifdef _WIN32
  return kPageSize;
#else
  static const size_t size = [] {
    long v = sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : kPageSize;
  }();
  return size;
#endif
}

// A page the loader writes code into and then executes (unresolved stubs).
uint8_t* AllocStubPage(size_t size) {
#ifdef _WIN32
  return static_cast<uint8_t*>(
      VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#else
  void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  // MAP_JIT arena (mman_darwin): the fresh page starts sealed (EXEC).
  // MakeUnresolvedStub unseals before writing and seals after, so the
  // write section is entered exactly once per stub; entering here as
  // well leaked one toggle depth per fresh page and parked the thread
  // in WRITE mode, where executing any MAP_JIT code faults.
  return static_cast<uint8_t*>(p);
#endif
}

void SealStubPage(uint8_t* p, size_t size) {
#ifdef _WIN32
  FlushInstructionCache(GetCurrentProcess(), p, size);
#else
  const size_t page = HostPageSize();
  auto* base = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(p) & ~(page - 1));
  if (mprotect(base, page, PROT_READ | PROT_EXEC) != 0) {
#ifdef GESHER_ELF_NATIVE_ARM64
    // The seal's mprotect is what exits the write section the stub
    // write entered; on failure, exit it here so the toggle depth
    // does not leak and leave the thread in write mode.
    gesher_jit_write_exit();
#endif
  }
  __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + size));
#endif
}

// Sealing drops write permission from the whole page, so writing the next
// stub into a page that already holds sealed stubs must restore it first
// (on Darwin this is the MAP_JIT write-protect toggle for this thread).
void UnsealStubPage(uint8_t* p, size_t size) {
#ifndef _WIN32
  (void)size;
  const size_t page = HostPageSize();
  auto* base = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(p) & ~(page - 1));
  mprotect(base, page, PROT_READ | PROT_WRITE);
#else
  (void)p;
  (void)size;
#endif
}

void FreeStubPage(uint8_t* p, size_t size) {
#ifdef _WIN32
  (void)size;
  VirtualFree(p, 0, MEM_RELEASE);
#else
  munmap(p, size);
#endif
}

// An inaccessible region (unresolved-data placeholders).
uint8_t* AllocNoAccess(size_t size) {
#ifdef _WIN32
  return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
#else
  void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
}

void FreeRegion(uint8_t* p, size_t size) {
#ifdef _WIN32
  (void)size;
  VirtualFree(p, 0, MEM_RELEASE);
#else
  munmap(p, size);
#endif
}

// The TLSDESC static resolver for native arm64: TLSDESC descriptors whose
// module is in the static TLS area resolve to the stored offset (the
// guest adds its thread pointer). Called by guest code with x0 = the
// descriptor address; AAPCS64 is shared with the host.
#ifdef GESHER_ELF_NATIVE_ARM64
extern "C" uint64_t gesher_tlsdesc_static(const uint64_t* descriptor) {
  std::fprintf(stderr, "gesher-trace: tlsdesc_static desc=%p offset=%llu\n",
                 static_cast<const void*>(descriptor),
                 static_cast<unsigned long long>(descriptor[1]));
  return descriptor[1];
}
#endif

// Guest-arm64 execution primitives: through the translator on Windows,
// direct on native arm64.
namespace guest_arm64 {
#ifdef GESHER_ELF_NATIVE_ARM64
inline uint64_t CallIfuncResolver(void* addr) {
  using Resolver = void* (*)();
  uint64_t resolved = reinterpret_cast<uint64_t>(reinterpret_cast<Resolver>(addr)());
  std::fprintf(stderr, "gesher-trace: ifunc resolver=%p resolved=%llx\n", addr,
                 static_cast<unsigned long long>(resolved));
  return resolved;
}
inline void* BindHostFunction(void* f) { return f; }
inline void UnbindHostFunction(void*) {}
inline void* GuestSymbol(const char*) { return nullptr; }
inline void AddCode(void*, size_t, const char*) {}
inline void RemoveCode(void*, size_t) {}
inline bool EnsureLoaded() { return true; }
inline void* TlsDescStatic() { return reinterpret_cast<void*>(&gesher_tlsdesc_static); }
inline void Call(void* f, uint64_t* args, int count) {
  using Fn3 = void (*)(uint64_t, uint64_t, uint64_t);
  using Fn0 = void (*)();
  if (count == 0) {
    reinterpret_cast<Fn0>(f)();
  } else {
    reinterpret_cast<Fn3>(f)(args[0], count > 1 ? args[1] : 0, count > 2 ? args[2] : 0);
  }
}
#else
using gesher::arm64::AddCode;
using gesher::arm64::BindHostFunction;
using gesher::arm64::Call;
using gesher::arm64::CallIfuncResolver;
using gesher::arm64::EnsureLoaded;
using gesher::arm64::GuestSymbol;
using gesher::arm64::RemoveCode;
using gesher::arm64::TlsDescStatic;
using gesher::arm64::UnbindHostFunction;
#endif
}  // namespace guest_arm64

size_t PageDown(size_t v) { return v & ~(kPageSize - 1); }

// Host-page rounding: protections are applied at the host's page
// granularity (16 KiB on Apple Silicon), so a host page shared by two
// segments takes the union of their protections.
uintptr_t HostPageDown(uintptr_t v) { return v & ~(HostPageSize() - 1); }
uintptr_t HostPageUp(uintptr_t v) {
  const size_t ps = HostPageSize();
  return (v + ps - 1) & ~(ps - 1);
}
size_t PageUp(size_t v) { return (v + kPageSize - 1) & ~(kPageSize - 1); }

// The GNU hash of a symbol name (DT_GNU_HASH).
uint32_t GnuHash(const char* name) {
  uint32_t h = 5381;
  for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p != 0; ++p) {
    h += (h << 5) + *p;
  }
  return h;
}

// The System V hash of a symbol name (DT_HASH).
uint32_t SysvHash(const char* name) {
  uint32_t h = 0, g;
  for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p != 0; ++p) {
    h = (h << 4) + *p;
    g = h & 0xf0000000;
    if (g != 0) h ^= g >> 24;
    h &= ~g;
  }
  return h;
}

}  // namespace

struct ImageIdentity {
  uint64_t volume;
  uint64_t index[2];
  bool wide;
  bool operator==(const ImageIdentity&) const = default;
};

// A loaded object. File-backed objects keep the identity of the opened file.
struct Library {
  std::string name;       // file base name or given name
  std::string soname;     // DT_SONAME, or a basename for legacy targets
  std::string path;       // the file's absolute path (realpath), else name
  std::optional<ImageIdentity> file_id;
  uint8_t* base = nullptr;   // where the first PT_LOAD landed
  uint8_t* load_bias = nullptr;  // base - first PT_LOAD p_vaddr
  size_t map_size = 0;       // total reserved span
#ifdef GESHER_ELF_NATIVE_ARM64
  // Stub island for rewritten mrs/msr tpidr_el0 sites, appended to the
  // reservation after the segments (RewriteThreadPointerAccess).
  size_t island_offset = 0;  // from base
  size_t island_size = 0;
  size_t tp_rewrites = 0;
  // Vaddr ranges inside executable segments that $d mapping symbols mark
  // as data; the TP-rewrite and SCS scans skip them. Empty when the
  // object carries no usable .symtab mapping symbols.
  std::vector<std::pair<uint64_t, uint64_t>> text_data_ranges;
#endif
  // [base, base + map_size) is part of the caller's reservation
  // (LoadOptions::reserved_addr): given back PROT_NONE, never unmapped.
  bool mapped_by_caller = false;
  // The parts of the caller's reservation this load mapped over ([start,
  // length)), each given back PROT_NONE when the load fails or the object is
  // unloaded (GiveBackCallerRanges). Pages between segments are left alone.
  std::vector<std::pair<uint8_t*, size_t>> caller_ranges;
  // The caller unmapped or mapped over its reservation while it was loaded
  // (ForgetReservedMappings): no longer listed; the handle stays valid memory
  // but finds nothing. Read without g_mutex by ForEachLoaded.
  std::atomic<bool> retired{false};
  // dl_iterate_phdr callbacks running for it now (ForEachLoaded), which an
  // unmap of its reservation waits for (ForgetReservedMappings).
  std::atomic<int> in_callback{0};
  // A loader-owned copy of a reserved object's TLS initialization image
  // (TlsModule::init_image points here, not into the mapping), so threads
  // made after the caller unmapped the reservation still initialize its TLS.
  std::unique_ptr<uint8_t[]> tls_image_copy;
  bool is_closed = false;
  bool is_closing = false;  // finalizers claimed, still visible until they finish
  bool keep_resident = false;
  bool reclaim_when_idle = false;
  size_t open_references = 0;
  size_t lifetime_pins = 0;
  uint64_t init_order = 0;
  Library* load_group_root = nullptr;
  std::vector<Library*> relocation_dependencies;
  bool is_aarch64 = false;   // EM_AARCH64: translated guest code (ADR 0047)
  bool relocation_global = false;  // DF_1_GLOBAL or the main executable
  bool symbolic_lookup = false;    // DT_SYMBOLIC or DF_SYMBOLIC
  // Loaded from a range of a file (LoadFileRange: a library stored in an
  // APK, "base.apk!/lib.so"): known by its whole path, never by a file base name.
  bool from_file_range = false;

  // Dynamic section data (pointers into the mapping).
  const Elf64_Sym* symtab = nullptr;
  const char* strtab = nullptr;
  size_t strtab_size = 0;

  // GNU hash.
  bool has_gnu_hash = false;
  uint32_t gnu_nbucket = 0;
  uint32_t gnu_symndx = 0;     // first symbol covered by the hash
  uint32_t gnu_maskwords = 0;
  uint32_t gnu_shift2 = 0;
  const uint64_t* gnu_bloom = nullptr;
  const uint32_t* gnu_buckets = nullptr;
  const uint32_t* gnu_chain = nullptr;

  // SysV hash (fallback, and it gives the symbol count).
  bool has_sysv_hash = false;
  uint32_t sysv_nbucket = 0;
  uint32_t sysv_nchain = 0;     // == number of symbols
  const uint32_t* sysv_buckets = nullptr;
  const uint32_t* sysv_chain = nullptr;

  // Relocations.
  const Elf64_Rela* rela = nullptr;
  size_t rela_count = 0;
  const Elf64_Rela* jmprel = nullptr;
  size_t jmprel_count = 0;
  const Elf64_Relr* relr = nullptr;
  size_t relr_count = 0;
  const uint8_t* android_rela = nullptr;  // DT_ANDROID_RELA: packed (APS2)
  size_t android_rela_size = 0;

  // Init/fini. System V, like all loaded code.
  void (SYSV* init_func)() = nullptr;
  void (SYSV* fini_func)() = nullptr;
  void (SYSV** init_array)() = nullptr;
  size_t init_array_count = 0;
  void (SYSV** fini_array)() = nullptr;
  size_t fini_array_count = 0;
  bool init_done = false;
  // DT_PREINIT_ARRAY: only executables have one.
  void (SYSV** preinit_array)() = nullptr;
  size_t preinit_array_count = 0;

  // e_entry + load bias (executables: _start), and whether PT_INTERP exists.
  void* entry = nullptr;
  bool has_interp = false;
  bool text_relocations = false;

  // TLS (PT_TLS).
  TlsModule tls{};

  // What the %fs rewrite did (fs_rewrite.h).
  FsRewriteStats fs{};
  std::unique_ptr<FsRewriteRegistration> rewrite_registration;
  bool guest_code_registered = false;

  // The program headers inside the mapping, for dl_iterate_phdr.
  const Elf64_Phdr* phdr = nullptr;
  uint16_t phnum = 0;

  // LoadOptions::stub_unresolved_functions for this load.
  bool stub_unresolved = true;

  // Load time only: what of the mapping is writable now (page-rounded
  // [start, end) ranges), and the pages of read-only segments made writable
  // since (EnsureWritable). The final protections come from the program
  // headers (ProtectSegments).
  std::vector<std::pair<uintptr_t, uintptr_t>> writable;
  std::set<uintptr_t> made_writable;
#ifdef GESHER_ELF_NATIVE_ARM64
  // Host pages placed as MAP_JIT (they hold executable bytes; Darwin
  // W^X forbids RWX mprotect and EXEC on written plain pages). Writes
  // to them run under the JIT write toggle; their final protection is
  // RX by toggle state, recorded through the shim's mprotect.
  std::set<uintptr_t> jit_pages;
#endif
  const Elf64_Phdr* file_phdr = nullptr;  // the program headers in the file image
  uint16_t file_phnum = 0;
  bool overlapping_load_pages = false;

  std::vector<std::string> needed;
  std::vector<Library*> dependencies;
  // Only the loading thread can see this private relocation scope. It is
  // cleared before publishing the completed graph.
  const std::vector<Library*>* load_scope = nullptr;
  const std::vector<Library*>* pending_globals = nullptr;

  // Unresolved-import diagnostics have the same lifetime as this object.
  // In particular, no process-global stub may retain its unmapped strtab.
  std::vector<uint8_t*> unresolved_pages;
  size_t unresolved_page_used = 0;
  std::vector<void*> unresolved_functions;
  uint8_t* unresolved_data = nullptr;
  std::vector<const char*> unresolved_data_names;
  // Relocation time only: the stubbed-import notes, written together (Relocate).
  std::string load_notes;

  // Two-pass relocation state (LinkPrepare/LinkFinish).
  // The TLS init image in the mapping, before tls.init_image is repointed
  // at tls_image_copy; second-pass writes land here.
  const uint8_t* tls_mapped_init_image = nullptr;
  // The APS2 packed-relocation snapshot, taken once before the first
  // pass: a first-pass write may overwrite the mapped APS2 bytes, so the
  // second pass must decode the same snapshot, never the mapping.
  std::vector<uint8_t> packed_rela_snapshot;
  // Set once LinkPrepare has prepared this module's TLS; a first-pass
  // relocation write into TLS after that point fails the load (see
  // NoteTlsWrite).
  bool tls_prepared = false;
};

namespace {

// Adds a line to the object's stubbed-import notes.
[[gnu::format(printf, 2, 3)]] void NoteLoad(Library* lib, const char* format, ...) {
  char line[512];
  va_list args;
  va_start(args, format);
  const int n = std::vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  if (n > 0) lib->load_notes.append(line, std::min<size_t>(static_cast<size_t>(n), sizeof(line) - 1));
}

}  // namespace

namespace {

// Like bionic's recursive dlopen lock: serialize complete load operations,
// while constructors and IFUNC callbacks may re-enter on the same thread.
// A recursive mutex that knows whether the calling thread holds it
// (ForgetReservedMappings must not wait for other threads while it does).
//
// A fork (gesher/fork.h) needs the loader's tables consistent, not the whole
// operation finished: bionic's fork does not wait for dlopen at all. While
// the holder runs application code (AppCode: constructors, finalizers) the
// tables are complete, and that code may wait for another thread that forks
// (a constructor that joins a thread calling fork). So the fork set holds
// `busy_`, which the holder of `mutex_` keeps except while application code
// runs; a re-entry from that code takes it again at its own depth.
class LoaderMutex {
 public:
  void lock() {
    mutex_.lock();
    ++held_;
    if (busy_from_ == 0) {
      busy_.lock();
      busy_from_ = held_;
    }
  }
  void unlock() {
    if (busy_from_ == held_) {
      busy_from_ = 0;
      busy_.unlock();
    }
    --held_;
    mutex_.unlock();
  }
  static bool HeldByThisThread() { return held_ > 0; }

  // Application code called under the lock (the tables are complete): a
  // fork from another thread may run meanwhile. IFUNC resolvers are not
  // released so: they run in the middle of relocation, and a resolver that
  // waits for a thread calling fork() still holds that fork off.
  class AppCode {
   public:
    explicit AppCode(LoaderMutex& m) : m_(m), from_(busy_from_) {
      if (from_ == 0) return;
      busy_from_ = 0;
      m_.busy_.unlock();
    }
    ~AppCode() {
      if (from_ == 0) return;
      m_.busy_.lock();
      busy_from_ = from_;
    }
    AppCode(const AppCode&) = delete;
    AppCode& operator=(const AppCode&) = delete;

   private:
    LoaderMutex& m_;
    const int from_;
  };

  // The fork set's operations. The forking thread may itself be inside the
  // loader (an IFUNC resolver): it already excludes every other thread then.
  // While a fork holds the set, its own thread must not lock() this (busy_ is
  // not recursive, and mutex_ may be another thread's, in a constructor):
  // the fork path and the Child callbacks never enter the loader.
  bool TryForFork() {
    fork_self_ = busy_from_ != 0;
    return fork_self_ || busy_.try_lock();
  }
  void UnlockForFork() {
    if (!fork_self_) busy_.unlock();
    fork_self_ = false;
  }
  // The child has the forking thread only. `mutex_` may be held by a parent
  // thread that is running a constructor: the child's copy is made anew,
  // held by this thread at its own depth (outer frames of a fork from a
  // constructor release it normally). `busy_` is this thread's as it was.
  void ChildAfterFork() {
    new (&mutex_) std::recursive_mutex();
    for (int i = 0; i < held_; ++i) mutex_.lock();
    new (&busy_) std::mutex();
    if (fork_self_) busy_.lock();
    fork_self_ = false;
  }

 private:
  std::recursive_mutex mutex_;
  std::mutex busy_;
  bool fork_self_ = false;  // the current fork round's thread holds busy_
  static thread_local int held_;
  static thread_local int busy_from_;  // the depth that took busy_; 0: not held
};
thread_local int LoaderMutex::held_ = 0;
thread_local int LoaderMutex::busy_from_ = 0;
LoaderMutex g_mutex;
std::vector<Library*>& Loaded() {
  static std::vector<Library*> v;
  return v;
}
// DF_1_GLOBAL objects in publication order, with each graph in DT_NEEDED
// breadth-first order. As with Loaded(), all access is under g_mutex.
std::vector<Library*>& RelocationGlobals() {
  static std::vector<Library*> libraries;
  return libraries;
}
SymbolResolver g_resolver;
uint64_t g_load_count = 0;  // under g_mutex
uint64_t g_init_order = 0;   // under g_mutex
uint64_t g_unload_count = 0; // under g_mutex
bool g_closes_pending = false;
void CollectClosedGroups();
void ReclaimRetiredImage(Library* library);
UnresolvedHandler g_unresolved_handler = nullptr;
std::atomic<UnloadObserver> g_unload_observer{nullptr};
// Addresses whose library must stay resident (KeepResidentForAddress). Their
// own lock: a registration never waits for the loader lock, which a
// constructor may hold while it waits for the registering thread.
std::mutex g_resident_mutex;
std::vector<const void*> g_resident_addresses;  // under g_resident_mutex
// dl_iterate_phdr callbacks running on this thread (ForEachLoaded): an unmap
// from inside one does not wait for other callbacks.
thread_local int t_callback_depth = 0;
// The reserved objects this thread's running callbacks are for, innermost
// last, each with how many nested callbacks in a row are for it
// (CallbackScope): a forked child keeps only the forking thread's callbacks
// counted in Library::in_callback (ElfForkChild). Nesting on one object takes
// one entry at any depth; only more than this many alternations between
// objects go unlisted (then the child counts fewer, never more: its
// decrements stop at zero, so nothing waits for ever).
struct CallbackEntry {
  Library* lib;
  int count;
};
constexpr int kCallbackStack = 64;
thread_local CallbackEntry t_callback_libs[kCallbackStack];
thread_local int t_callback_libs_count = 0;
// Callbacks running for reserved objects end here (Library::in_callback).
std::mutex g_callbacks_mutex;
std::condition_variable g_callbacks_cv;

// Objects loaded into a caller's reservation and still listed: [base, base +
// map_size). munmap and MAP_FIXED of the app look here (ForgetReservedMappings)
// without taking g_mutex.
std::mutex g_reserved_mutex;
std::vector<Library*> g_reserved_objects;
std::atomic<size_t> g_reserved_count{0};

// Opt-in load-time metadata lets a later raw fatal PC be resolved offline.
// Do not call FindAddress from a fault handler: the interrupted thread may
// already hold g_mutex. No process memory, arguments or app payload is logged.
void TraceMapping(const Library& lib) {
  static const bool enabled = [] {
    const char* value = std::getenv("GESHER_TRACE_ELF_MAPPINGS");
    return value != nullptr && std::strcmp(value, "1") == 0;
  }();
  if (!enabled) return;
  const char* basename = lib.name.c_str();
  for (const char* p = basename; *p != '\0'; ++p) {
    if (*p == '/' || *p == '\\') basename = p + 1;
  }
  char name[129];
  size_t length = 0;
  while (basename[length] != '\0' && length < sizeof(name) - 1) {
    unsigned char c = basename[length];
    name[length++] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '+' || c == '-')
                        ? c : '_';
  }
  if (length == 0) name[length++] = '_';
  name[length] = '\0';
  std::fprintf(stderr,
               "gesher-elf-map: pid=%lu abi=%s base=0x%llx bias=0x%llx span=0x%llx name=%s\n",
               static_cast<unsigned long>(HostPid()), lib.is_aarch64 ? "arm64-v8a" : "x86_64",
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(lib.base)),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(lib.load_bias)),
               static_cast<unsigned long long>(lib.map_size), name);
  std::fflush(stderr);  // initializers/IFUNC resolvers can fault before load returns
}

// --- stubs for unresolved function imports ---------------------------------

// Called by a stub, System V, with the symbol's name.
void SYSV UnresolvedCalled(const char* name) {
  if (g_unresolved_handler != nullptr) g_unresolved_handler(name);
  std::fprintf(stderr, "gesher elf: called unresolved function '%s'\n", name);
  std::fflush(stderr);
  std::abort();
}

// A stub loads the name and jumps to UnresolvedCalled (x86-64: mov rdi/rax
// imm64 + jmp rax; native arm64: ldr x0/x16 literals + br x16).
constexpr size_t kStubSize = 32;
// On native arm64 the stub page must be a whole host page: gesher
// mprotect rounds to the host page size, and a sub-host-page JIT
// region classifies partial and refuses the seal (EINVAL).
size_t StubPageSize() {
#ifdef GESHER_ELF_NATIVE_ARM64
  return HostPageSize();
#else
  return kPageSize;
#endif
}

void* MakeUnresolvedStub(Library* lib, const char* name) {
  if (lib->unresolved_pages.empty() || lib->unresolved_page_used + kStubSize > StubPageSize()) {
    uint8_t* page = AllocStubPage(StubPageSize());
    if (page == nullptr) return nullptr;
    lib->unresolved_pages.push_back(page);
    lib->unresolved_page_used = 0;
  }
  uint8_t* p = lib->unresolved_pages.back() + lib->unresolved_page_used;
  lib->unresolved_page_used += kStubSize;
  UnsealStubPage(p, kStubSize);
  // The owning library withdraws translator bindings and frees these stubs
  // before releasing the strtab mapping on an aborted load.
  uint64_t name_ptr = reinterpret_cast<uint64_t>(name);
  uint64_t target = reinterpret_cast<uint64_t>(&UnresolvedCalled);
#ifdef GESHER_ELF_NATIVE_ARM64
  // ldr x0, [pc+16]; ldr x16, [pc+20]; br x16; nop; .quad name; .quad target
  const uint32_t code[4] = {0x58000080, 0x580000B0, 0xD61F0200, 0xD503201F};
  std::memcpy(p, code, sizeof(code));
  std::memcpy(p + 16, &name_ptr, 8);
  std::memcpy(p + 24, &target, 8);
#else
  p[0] = 0x48; p[1] = 0xBF;  // mov rdi, imm64
  std::memcpy(p + 2, &name_ptr, 8);
  p[10] = 0x48; p[11] = 0xB8;  // mov rax, imm64
  std::memcpy(p + 12, &target, 8);
  p[20] = 0xFF; p[21] = 0xE0;  // jmp rax
#endif
  SealStubPage(p, kStubSize);
  lib->unresolved_functions.push_back(p);
  return p;
}

// --- placeholders for unresolved data imports ---------------------------------
// A data import nothing defines (an object the shim lacks) is bound to its own
// slot in a reserved, inaccessible region instead of failing the load, so an
// object whose missing data is never touched still loads. Touching it faults;
// the handler below names the symbol and aborts.
constexpr size_t kDataSlot = 256;
constexpr size_t kDataRegionSize = size_t{1} << 20;  // 4096 slots
std::mutex g_data_mutex;
std::vector<Library*> g_data_owners;
#ifdef _WIN32
std::once_flag g_data_handler_once;
#endif

#ifdef _WIN32
LONG CALLBACK UnresolvedDataHandler(EXCEPTION_POINTERS* info) {
  const EXCEPTION_RECORD* r = info->ExceptionRecord;
  if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) {
    return EXCEPTION_CONTINUE_SEARCH;
  }
  auto addr = static_cast<uintptr_t>(r->ExceptionInformation[1]);
  std::string name;
  size_t offset = 0;
  {
    std::lock_guard<std::mutex> lock(g_data_mutex);
    for (Library* lib : g_data_owners) {
      auto base = reinterpret_cast<uintptr_t>(lib->unresolved_data);
      if (addr < base || addr >= base + kDataRegionSize) continue;
      size_t slot = (addr - base) / kDataSlot;
      name = slot < lib->unresolved_data_names.size() ? lib->unresolved_data_names[slot] : "?";
      offset = (addr - base) % kDataSlot;
      break;
    }
  }
  if (name.empty()) return EXCEPTION_CONTINUE_SEARCH;
  std::fprintf(stderr,
               "gesher elf: loaded code accessed data symbol '%s' (+%zu), which nothing "
               "defines (the bionic shim lacks it)\n",
               name.c_str(), offset);
  std::fflush(stderr);
  std::abort();
}
#endif  // _WIN32
// On Darwin the region faults with SIGSEGV and the crash reporter names the
// address; naming the symbol from the fault is a later slice.

void* MakeUnresolvedData(Library* lib, const char* name) {
  std::lock_guard<std::mutex> lock(g_data_mutex);
  if (lib->unresolved_data == nullptr) {
    lib->unresolved_data = AllocNoAccess(kDataRegionSize);
    if (lib->unresolved_data == nullptr) return nullptr;
    g_data_owners.push_back(lib);
#ifdef _WIN32
    std::call_once(g_data_handler_once, [] { AddVectoredExceptionHandler(1, UnresolvedDataHandler); });
#endif
  }
  const size_t used = lib->unresolved_data_names.size() * kDataSlot;
  if (used + kDataSlot > kDataRegionSize) return nullptr;
  void* p = lib->unresolved_data + used;
  lib->unresolved_data_names.push_back(name);
  return p;
}

bool SymbolDefined(const Elf64_Sym* sym) {
  return sym->st_shndx != SHN_UNDEF;
}

// Finds a symbol by name defined in `lib`. Returns the Elf64_Sym or nullptr.
const Elf64_Sym* FindDefinedSymbol(const Library* lib, const char* name, uint32_t gnu_hash,
                                   uint32_t sysv_hash) {
  if (lib->has_gnu_hash) {
    // Bloom filter.
    uint32_t h1 = gnu_hash;
    uint32_t word = (h1 / 64) & (lib->gnu_maskwords - 1);
    uint64_t mask = (uint64_t{1} << (h1 % 64)) |
                    (uint64_t{1} << ((h1 >> lib->gnu_shift2) % 64));
    if ((lib->gnu_bloom[word] & mask) != mask) return nullptr;

    uint32_t n = lib->gnu_buckets[h1 % lib->gnu_nbucket];
    if (n < lib->gnu_symndx) return nullptr;
    const uint32_t* chain = lib->gnu_chain;
    for (;; ++n) {
      uint32_t ch = chain[n - lib->gnu_symndx];
      if (((ch ^ h1) >> 1) == 0) {
        const Elf64_Sym* sym = &lib->symtab[n];
        if (SymbolDefined(sym) && std::strcmp(lib->strtab + sym->st_name, name) == 0) {
          return sym;
        }
      }
      if (ch & 1) break;
    }
    return nullptr;
  }
  if (lib->has_sysv_hash) {
    for (uint32_t n = lib->sysv_buckets[sysv_hash % lib->sysv_nbucket]; n != STN_UNDEF;
         n = lib->sysv_chain[n]) {
      const Elf64_Sym* sym = &lib->symtab[n];
      if (SymbolDefined(sym) && std::strcmp(lib->strtab + sym->st_name, name) == 0) {
        return sym;
      }
    }
  }
  return nullptr;
}

// Resolves an IFUNC: the symbol value is a resolver function returning the real
// address; it uses System V, like all loaded code.
void* ResolveIfunc(void* addr) {
  using Resolver = void* (SYSV*)();
  return reinterpret_cast<Resolver>(addr)();
}

// The address of a defined symbol, resolving IFUNCs. For a guest aarch64
// object the IFUNC resolver is guest code, run through the translator.
void* SymbolAddress(const Library* lib, const Elf64_Sym* sym) {
  void* addr = lib->load_bias + sym->st_value;
  if (ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC) {
    if (lib->is_aarch64) {
      addr = reinterpret_cast<void*>(guest_arm64::CallIfuncResolver(addr));
    } else {
      addr = ResolveIfunc(addr);
    }
  }
  return addr;
}

Library* FindLocked(const std::string& name) {
  for (Library* lib : Loaded()) {
    if (lib->soname == name || lib->name == name) return lib;
  }
  return nullptr;
}

Library* FindSoname(const std::vector<Library*>& libraries, const std::string& name) {
  if (name.empty()) return nullptr;
  for (Library* lib : libraries) {
    if (lib->soname == name) return lib;
  }
  return nullptr;
}

Library* FindFile(const std::vector<Library*>& libraries, const ImageIdentity& id) {
  for (Library* lib : libraries) {
    if (lib->file_id == id) return lib;
  }
  return nullptr;
}

// Looks up `name` as exported by any loaded object. Fills *out_lib/*out_sym.
// `arch` limits the search to x86-64 (0) or arm64 (1) objects, so a guest
// object never binds to host code and vice versa (ADR 0047); -1 is any.
void* LookupGlobalLocked(const char* name, const Library** out_lib, const Elf64_Sym** out_sym,
                         int arch = -1) {
  uint32_t gh = GnuHash(name), sh = SysvHash(name);
  for (Library* lib : Loaded()) {
    if (lib->is_closed) continue;
    if (arch >= 0 && lib->is_aarch64 != (arch == 1)) continue;
    const Elf64_Sym* sym = FindDefinedSymbol(lib, name, gh, sh);
    if (sym != nullptr && ELF64_ST_BIND(sym->st_info) != STB_LOCAL) {
      if (out_lib) *out_lib = lib;
      if (out_sym) *out_sym = sym;
      return SymbolAddress(lib, sym);
    }
  }
  return nullptr;
}

struct ResolvedSymbol {
  void* address = nullptr;
  const Library* lib = nullptr;   // nullptr for a shim symbol
  const Elf64_Sym* sym = nullptr;
  bool found = false;
};

// The explicit ELF global group precedes the ordinary dependency search.
// Android's relocation group uses DF_1_GLOBAL, independent of the RTLD_GLOBAL
// dlopen flag. Keep the existing fallback for the shim and its callers.
ResolvedSymbol ResolveForReloc(Library* lib, const Elf64_Sym* reference) {
  if (reference->st_shndx != SHN_UNDEF &&
      (ELF64_ST_BIND(reference->st_info) == STB_LOCAL ||
       ELF64_ST_VISIBILITY(reference->st_other) != STV_DEFAULT)) {
    return {SymbolAddress(lib, reference), lib, reference, true};
  }
  const char* name = lib->strtab + reference->st_name;
  const uint32_t gh = GnuHash(name), sh = SysvHash(name);
  auto lookup = [&](Library* candidate) -> ResolvedSymbol {
    if (candidate->is_closed || candidate->is_closing ||
        candidate->is_aarch64 != lib->is_aarch64) return {};
    const Elf64_Sym* symbol = FindDefinedSymbol(candidate, name, gh, sh);
    if (symbol == nullptr || ELF64_ST_BIND(symbol->st_info) == STB_LOCAL) return {};
    // The existing fallback can bind an object outside DT_NEEDED. Preserve
    // that provider while the relocation can still be called or read.
    if (candidate != lib &&
        std::find(lib->relocation_dependencies.begin(), lib->relocation_dependencies.end(),
                  candidate) == lib->relocation_dependencies.end()) {
      lib->relocation_dependencies.push_back(candidate);
    }
    return {SymbolAddress(candidate, symbol), candidate, symbol, true};
  };
  if (lib->symbolic_lookup) {
    if (auto self = lookup(lib); self.found) return self;
  }
  for (Library* candidate : RelocationGlobals()) {
    if (auto result = lookup(candidate); result.found) return result;
  }
  if (lib->pending_globals != nullptr) {
    for (Library* candidate : *lib->pending_globals) {
      if (auto result = lookup(candidate); result.found) return result;
    }
  }
  if (auto self = lookup(lib); self.found) return self;
  for (Library* dependency : lib->dependencies) {
    if (auto result = lookup(dependency); result.found) return result;
  }
  for (Library* candidate : Loaded()) {
    if (auto result = lookup(candidate); result.found) return result;
  }
  // Siblings and transitive dependencies are prepared together but are not
  // visible through the process registry until the entire graph succeeds.
  if (lib->load_scope != nullptr) {
    for (Library* candidate : *lib->load_scope) {
      if (auto result = lookup(candidate); result.found) return result;
    }
  }
  if (g_resolver) {
    if (void* address = g_resolver(name)) return {address, nullptr, nullptr, true};
  }
  return {};
}

void Fail(std::string* error, const std::string& msg) {
  if (error) *error = msg;
}

// The path an object loaded from `path` reports (dladdr's dli_fname,
// dl_iterate_phdr's dlpi_name): bionic gives the file's realpath, which code
// in apps builds the paths of the libraries next to it from (Gecko finds
// libmozavcodec.so beside the library that defines its malloc). The path as
// given when it cannot be resolved, made absolute.
std::string AbsolutePath(const char* path) {
  if (char* resolved = realpath(path, nullptr)) {
    std::string out = resolved;
    std::free(resolved);
    return out;
  }
  if (path[0] == '/') return path;
  char cwd[4096];
  if (getcwd(cwd, sizeof(cwd)) == nullptr) return path;
  std::string out = cwd;
  if (out.empty() || out.back() != '/') out += '/';
  return out + path;
}

// An object's file, open for mapping its segments, and a read-only view of
// all of it (program and section headers, the %fs rewrite's metadata). The
// view is the file's page cache: nothing of it is copied or charged to commit,
// and it is unmapped once the object is loaded. For an object stored in a
// range of a larger file (LoadFileRange), `data` and `size` are that range,
// which starts at `offset` in the file.
struct FileImage {
  int fd = -1;
  std::optional<ImageIdentity> id;
  const uint8_t* data = nullptr;
  size_t size = 0;
  uint64_t offset = 0;
  void* view = nullptr;
  size_t view_size = 0;  // Darwin: the mmap length behind view
  std::vector<uint8_t> copy;  // when the file cannot be viewed

  FileImage() = default;
  FileImage(const FileImage&) = delete;
  FileImage& operator=(const FileImage&) = delete;
  ~FileImage() {
    if (view != nullptr) {
#ifdef _WIN32
      UnmapViewOfFile(view);
#else
      munmap(view, view_size);
#endif
    }
    if (fd >= 0) close(fd);
  }
};

// `length` 0: the whole file. Otherwise the object is the `length` bytes at
// `offset`, which must lie within the file. `fd` >= 0: the file is that
// descriptor (a duplicate of it is used), already open; `path` names it.
// A whole file gets its identity (device and file index), which loads are
// deduplicated on; a range does not: several objects share its file, and
// LoadFileRange deduplicates them by path.
bool OpenImage(const char* path, FileImage* image, std::string* error, uint64_t offset = 0,
               uint64_t length = 0, int fd = -1) {
  image->fd = fd >= 0 ? dup(fd) : open(path, O_RDONLY);
  if (image->fd < 0) {
    Fail(error, std::string("cannot open ") + path);
    return false;
  }
  struct stat st {};
  if (fstat(image->fd, &st) != 0 || st.st_size <= 0) {
    Fail(error, std::string("cannot stat ") + path);
    return false;
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);
  if (length == 0) {
    offset = 0;
    length = file_size;
  } else if (offset > file_size || length > file_size - offset) {
    Fail(error, std::string("the object's range lies outside ") + path);
    return false;
  }
  image->offset = offset;
  image->size = static_cast<size_t>(length);
  if (offset != 0 || length != file_size) return true;
#ifdef _WIN32
  FILE_ID_INFO file_id{};
  HANDLE file = reinterpret_cast<HANDLE>(_get_osfhandle(image->fd));
  if (file != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandleEx(file, FileIdInfo, &file_id, sizeof(file_id))) {
    ImageIdentity id{file_id.VolumeSerialNumber, {}, true};
    std::memcpy(id.index, file_id.FileId.Identifier, sizeof(id.index));
    if (id.index[0] != 0 || id.index[1] != 0) image->id = id;
    return true;
  }
#endif
  if (st.st_ino != 0) {
    image->id = ImageIdentity{static_cast<uint64_t>(st.st_dev),
                              {static_cast<uint64_t>(st.st_ino), 0}, false};
  }
  return true;
}

// Views the range OpenImage chose (image->offset, image->size).
bool MapImage(const char* path, FileImage* image, std::string* error) {
  const uint64_t offset = image->offset;
  // A view starts on an allocation-granularity (64 KiB) boundary.
  const uint64_t view_offset = offset & ~uint64_t{0xffff};
#ifdef _WIN32
  HANDLE file = reinterpret_cast<HANDLE>(_get_osfhandle(image->fd));
  if (file != INVALID_HANDLE_VALUE) {
    if (HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
      image->view = MapViewOfFile(mapping, FILE_MAP_READ, static_cast<DWORD>(view_offset >> 32),
                                  static_cast<DWORD>(view_offset),
                                  static_cast<SIZE_T>(offset - view_offset + image->size));
      CloseHandle(mapping);  // the view keeps the section
    }
  }
#else
  {
    const size_t len = static_cast<size_t>(offset - view_offset + image->size);
    void* v = mmap(nullptr, len, PROT_READ, MAP_PRIVATE, image->fd,
                   static_cast<off_t>(view_offset));
    if (v != MAP_FAILED) {
      image->view = v;
      image->view_size = len;
    }
  }
#endif
  if (image->view != nullptr) {
    image->data = static_cast<const uint8_t*>(image->view) + (offset - view_offset);
    return true;
  }
  // Not viewable (not a disk file?): read it.
  image->copy.resize(image->size);
  size_t off = 0;
  while (off < image->size) {
    ssize_t n = pread(image->fd, image->copy.data() + off, image->size - off,
                      static_cast<off_t>(offset + off));
    if (n <= 0) {
      Fail(error, std::string("short read on ") + path);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  image->data = image->copy.data();
  return true;
}

int ProtFor(uint32_t p_flags) {
  int prot = 0;
  if (p_flags & PF_R) prot |= PROT_READ;
  if (p_flags & PF_W) prot |= PROT_WRITE;
  if (p_flags & PF_X) prot |= PROT_EXEC;
  return prot;
}

// The protection a segment is mapped with before relocation, which is its
// final one (ProtectSegments): a guest aarch64 object's code is never
// host-executable, the translator reads it (ADR 0047).
int LoadProt(const Library* lib, uint32_t p_flags) {
  int prot = ProtFor(p_flags);
#if !defined(__aarch64__)
  if (lib->is_aarch64 && (prot & PROT_EXEC)) prot = (prot & ~PROT_EXEC) | PROT_READ;
#else
  (void)lib;
#endif
  return prot;
}

#ifdef GESHER_ELF_NATIVE_ARM64
// The MAP_JIT write toggle (compat/posix/src/darwin/jit_toggle.cc):
// depth-counted per thread; WRITE mode makes MAP_JIT pages writable
// and non-executable, EXEC mode the reverse. Entry points are
// declared near the top of this file.

bool IsJitPage(const Library* lib, uintptr_t page) {
  return lib->jit_pages.count(HostPageDown(page)) != 0;
}

// Holds the JIT write toggle in WRITE mode while the loader writes to
// a MAP_JIT page. A no-op for ranges with no JIT page. Guest code must
// not run inside the scope (IFUNC resolvers exit it first).
class JitWriteScope {
 public:
  JitWriteScope(const Library* lib, uintptr_t addr, size_t n) {
    const size_t host_page = HostPageSize();
    for (uintptr_t page = HostPageDown(addr); page < addr + n; page += host_page) {
      if (IsJitPage(lib, page)) {
        wanted_ = true;
        Enter();
        break;
      }
    }
  }
  ~JitWriteScope() { Exit(); }
  JitWriteScope(const JitWriteScope&) = delete;
  JitWriteScope& operator=(const JitWriteScope&) = delete;

  // Re-enters after an Exit() for guest code (IFUNC resolvers). A scope
  // whose range touches no JIT page never enters: Enter() honours the
  // constructor's decision instead of toggling spuriously.
  void Enter() {
    if (wanted_ && !entered_) {
      gesher_jit_write_enter();
      entered_ = true;
    }
  }
  void Exit() {
    if (entered_) {
      gesher_jit_write_exit();
      entered_ = false;
    }
  }

 private:
  bool wanted_ = false;
  bool entered_ = false;
};

// Places the library's executable host pages (pages intersecting a
// PF_X segment, plus the tpidr stub island) as MAP_JIT. Darwin
// refuses MAP_JIT with MAP_FIXED, so each contiguous run is unmapped
// from the reservation and re-mapped by hint with an exact-landing
// check, the discipline mman_darwin's JIT recreation uses. The pages
// start zero-filled; segment contents are copied in under the toggle.
bool PlaceJitPages(Library* lib, const Elf64_Ehdr* ehdr, const Elf64_Phdr* phdr,
                   std::string* error) {
  const size_t host_page = HostPageSize();
  const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
  const uintptr_t bias = reinterpret_cast<uintptr_t>(lib->load_bias);
  // place_run unmaps whole host pages; a base that is only 4K-aligned on a
  // 16K host would make HostPageDown reach the caller's page before the
  // reservation. Fail before any munmap instead of destroying caller bytes.
  if (HostPageDown(base) != base) {
    Fail(error, "reserved address is not host-page aligned for MAP_JIT placement");
    return false;
  }
  const uintptr_t map_end = HostPageUp(base + lib->map_size);
  std::set<uintptr_t> pages;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD || !(phdr[i].p_flags & PF_X)) continue;
    const uintptr_t start = HostPageDown(bias + PageDown(phdr[i].p_vaddr));
    const uintptr_t end = HostPageUp(bias + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz));
    for (uintptr_t page = start; page < end; page += host_page) pages.insert(page);
  }
  if (lib->island_size > 0) {
    const uintptr_t start = HostPageDown(base + lib->island_offset);
    const uintptr_t end = HostPageUp(base + lib->island_offset + lib->island_size);
    for (uintptr_t page = start; page < end; page += host_page) pages.insert(page);
  }
  uintptr_t run_start = 0;
  uintptr_t run_end = 0;
  auto place_run = [&]() {
    if (run_end <= run_start) return true;
    void* at = reinterpret_cast<void*>(run_start);
    const size_t n = run_end - run_start;
    if (run_start < base || run_end > map_end) {
      Fail(error, "MAP_JIT page run lies outside the reservation");
      return false;
    }
    // Record the run before unmapping it: every path below replaces
    // caller reservation pages (a placed MAP_JIT run, or a hole when
    // placement fails), and DiscardLibrary must give the run back
    // PROT_NONE (GiveBackCallerRanges) instead of leaving MAP_JIT
    // pages or a hole in the caller's reservation. Duplicate coverage
    // (the whole-span entry in the copy path) is idempotent there.
    if (lib->mapped_by_caller) {
      lib->caller_ranges.emplace_back(static_cast<uint8_t*>(at), n);
    }
    if (munmap(at, n) != 0) {
      Fail(error, "unmapping a reservation page for MAP_JIT placement failed");
      return false;
    }
    void* p = mmap(at, n, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != at) {
      // The hint landed elsewhere: drop the stray mapping (and its shim
      // registry entry) instead of leaking it into the process.
      if (p != MAP_FAILED) munmap(p, n);
      Fail(error, "placing a MAP_JIT code page failed");
      return false;
    }
    return true;
  };
  for (uintptr_t page : pages) {
    if (run_end == 0) {
      run_start = page;
      run_end = page + host_page;
    } else if (page == run_end) {
      run_end = page + host_page;
    } else {
      if (!place_run()) return false;
      run_start = page;
      run_end = page + host_page;
    }
  }
  if (!place_run()) return false;
  lib->jit_pages = std::move(pages);
  return true;
}
#endif  // GESHER_ELF_NATIVE_ARM64

// Makes [addr, addr + n) of the mapping writable: pages of a read-only
// segment that a relocation (DT_TEXTREL) or .bss zeroing writes. Copy-on-
// write, so only such pages stop being the file's shared ones;
// ProtectSegments sets the final protection afterwards.
bool MakeWritable(Library* lib, uintptr_t addr, size_t n) {
  const auto base = reinterpret_cast<uintptr_t>(lib->base);
  const auto bias = reinterpret_cast<uintptr_t>(lib->load_bias);
  const size_t host_page = HostPageSize();
  for (uintptr_t page = HostPageDown(addr); page < addr + n; page += host_page) {
    if (page + host_page <= base || page >= base + lib->map_size) continue;  // not ours: as before
    if (lib->made_writable.count(page) != 0) continue;
#ifdef GESHER_ELF_NATIVE_ARM64
    // A MAP_JIT page needs no mprotect: the write runs under the JIT
    // toggle (JitWriteScope at the write site), and the page stays RX
    // in EXEC mode. mprotect here would also unbalance the toggle.
    if (IsJitPage(lib, page)) {
      lib->made_writable.insert(page);
      continue;
    }
#endif
    int prot = PROT_READ | PROT_WRITE;
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      if (ph.p_type == PT_LOAD && page < bias + PageUp(ph.p_vaddr + ph.p_memsz) &&
          page + host_page > bias + PageDown(ph.p_vaddr)) {
        prot |= LoadProt(lib, ph.p_flags);  // code stays executable (IFUNC resolvers)
      }
    }
    if (mprotect(reinterpret_cast<void*>(page), host_page, prot) != 0) {
#ifdef GESHER_ELF_NATIVE_ARM64
      // W^X: an executable page cannot gain write access on Darwin.
      // Patch with EXEC dropped; ProtectSegments restores the final
      // protection afterwards (IFUNC resolvers already ran during Link).
      if (mprotect(reinterpret_cast<void*>(page), host_page, PROT_READ | PROT_WRITE) != 0)
        return false;
#else
      return false;
#endif
    }
    lib->made_writable.insert(page);
  }
  return true;
}

inline bool EnsureWritable(Library* lib, const void* where, size_t n) {
  const auto a = reinterpret_cast<uintptr_t>(where);
  for (const auto& r : lib->writable) {
    if (a >= r.first && a + n <= r.second) return true;
  }
  return MakeWritable(lib, a, n);
}

bool ProtectSegments(Library* lib, const uint8_t* data, std::string* error);

#ifdef GESHER_ELF_NATIVE_ARM64
// --- TPIDR_EL0 rewriting ---------------------------------------------------
// XNU rewrites TPIDR_EL0 on every context switch (per-CPU info), so guest
// arm64 code cannot read its thread pointer from it. The guest TP lives
// in a pthread TSD slot (tls.cc); every guest `mrs Xt, tpidr_el0` /
// `msr tpidr_el0, Xt` site is rewritten to branch to a per-site stub in
// an island appended to the load reservation. A stub preserves every
// register except the mrs destination (x16 is restored too) and calls
// GesherThreadBlock / GesherSetThreadBlock. Data words inside .text that
// happen to match the encoding are skipped where $d mapping symbols mark
// them (CollectTextDataRanges). Mapping symbols exist only in unstripped
// libraries: a stripped library (no .symtab) is still scanned in full, so
// it keeps the risk that a data word matching the encoding is rewritten
// (Hark review finding 8). This narrows the risk; it does not close it.
constexpr size_t kTpStubSlot = 208;     // code (<=176) + literal + padding
constexpr size_t kTpStubLiteral = 192;  // helper address within the slot
constexpr uint32_t kMrsTpidrEl0 = 0xD53BD040u;
constexpr uint32_t kMsrTpidrEl0 = 0xD51BD040u;
constexpr uint32_t kNop = 0xD503201Fu;

#ifdef __APPLE__
extern "C" void sys_icache_invalidate(void* start, size_t len);
#endif
void FlushInstructionCache(void* at, size_t n) {
#ifdef __APPLE__
  sys_icache_invalidate(at, n);
#else
  __builtin___clear_cache(static_cast<char*>(at), static_cast<char*>(at) + n);
#endif
}

bool TpBranchInRange(const uint8_t* from, const uint8_t* to) {
  const int64_t words = (reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from)) / 4;
  return words >= -(int64_t{1} << 25) && words < (int64_t{1} << 25);
}

uint32_t TpEncB(const uint8_t* from, const uint8_t* to) {
  int64_t off = (reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from)) / 4;
  return 0x14000000u | static_cast<uint32_t>(off & 0x3FFFFFF);
}
uint32_t TpEncStp(uint32_t rt1, uint32_t rt2, int imm) {
  return 0xA9000000u | (static_cast<uint32_t>(imm / 8) << 15) | (rt2 << 10) |
         (31u << 5) | rt1;
}
uint32_t TpEncLdp(uint32_t rt1, uint32_t rt2, int imm) {
  return 0xA9400000u | (static_cast<uint32_t>(imm / 8) << 15) | (rt2 << 10) |
         (31u << 5) | rt1;
}
uint32_t TpEncStr(uint32_t rt, int imm) {
  return 0xF9000000u | (static_cast<uint32_t>(imm / 8) << 10) | (31u << 5) | rt;
}
uint32_t TpEncLdr(uint32_t rt, int imm) {
  return 0xF9400000u | (static_cast<uint32_t>(imm / 8) << 10) | (31u << 5) | rt;
}
uint32_t TpEncMov(uint32_t rd, uint32_t rn) { return 0xAA0003E0u | (rn << 16) | rd; }

void EmitTpStub(uint8_t* stub, const uint8_t* site, uint32_t rt, bool is_mrs) {
  uint32_t code[48];
  size_t n = 0;
  code[n++] = 0xD10403FFu;  // sub sp, sp, #256
  for (uint32_t r = 0; r < 30; r += 2) code[n++] = TpEncStp(r, r + 1, static_cast<int>(r * 8));
  code[n++] = TpEncStr(30, 240);
  // NZCV too: mrs/msr leave the flags alone, the helper call does not,
  // and guest code may hold flags live across the site.
  code[n++] = 0xD53B4200u | 16u;   // mrs x16, nzcv
  code[n++] = TpEncStr(16, 248);
  size_t ldr_literal = n;
  code[n++] = 0x58000000u | (16u);  // ldr x16, literal (offset patched below)
  if (!is_mrs) {
    // saved Xt -> x0. Rt==31 is xzr: x0 = 0 (frame offset 248 holds NZCV, not zero).
    code[n++] = rt == 31 ? 0xAA1F03E0u /* mov x0, xzr */
                         : TpEncLdr(0, static_cast<int>(rt * 8));
  }
  code[n++] = 0xD63F0200u;                                       // blr x16
  if (is_mrs) {
    code[n++] = TpEncMov(16, 0);  // result survives the restores in x16
    for (uint32_t r = 0; r < 30; r += 2) {
      if (r == 16) {
        code[n++] = TpEncLdr(17, 136);  // x16 keeps the result for now
      } else {
        code[n++] = TpEncLdp(r, r + 1, static_cast<int>(r * 8));
      }
    }
    code[n++] = TpEncLdr(30, 240);
    code[n++] = TpEncMov(rt, 16);
    // Restore NZCV through a scratch that is then reloaded from the frame.
    uint32_t scratch = rt == 17 ? 16 : 17;
    code[n++] = TpEncLdr(scratch, 248);
    code[n++] = 0xD51B4200u | scratch;  // msr nzcv, scratch
    code[n++] = TpEncLdr(scratch, static_cast<int>(scratch * 8));
    if (rt != 16) code[n++] = TpEncLdr(16, 128);  // restore guest x16
  } else {
    for (uint32_t r = 0; r < 30; r += 2) code[n++] = TpEncLdp(r, r + 1, static_cast<int>(r * 8));
    code[n++] = TpEncLdr(30, 240);
    code[n++] = TpEncLdr(16, 248);
    code[n++] = 0xD51B4200u | 16u;  // msr nzcv, x16
    code[n++] = TpEncLdr(16, 128);
  }
  code[n++] = 0x910403FFu;  // add sp, sp, #256
  size_t b_back = n;
  code[n++] = TpEncB(stub + b_back * 4, site + 4);
  // ldr x16, [pc, #off]: off = literal - instruction address.
  int64_t lit_off = static_cast<int64_t>(kTpStubLiteral) - static_cast<int64_t>(ldr_literal * 4);
  code[ldr_literal] =
      0x58000000u | (static_cast<uint32_t>((lit_off / 4) & 0x7FFFF) << 5) | 16u;
  std::memset(stub, 0, kTpStubSlot);
  std::memcpy(stub, code, n * 4);
  uint64_t helper = is_mrs
                        ? reinterpret_cast<uint64_t>(&GesherThreadBlock)
                        : reinterpret_cast<uint64_t>(&GesherSetThreadBlock);
  std::memcpy(stub + kTpStubLiteral, &helper, 8);
}

// ShadowCallStack prologue/epilogue: str x30, [x18], #8 / ldr x30, [x18, #-8]!
// Darwin reserves x18 and the OS may clobber it, so a guest library built
// with SCS would write through a clobbered register. Refuse loudly instead
// of corrupting silently (SCS guest libraries are unsupported in v1).
constexpr uint32_t kScsPush = 0xF800865Eu;
constexpr uint32_t kScsPop = 0xF85F8E5Eu;

// Collects $d mapping-symbol ranges (ARM mapping symbols: $x code, $d
// data; a mapping symbol covers bytes until the next one) from .symtab,
// so the text scans can skip data words that happen to match an
// instruction encoding. Best-effort: malformed or absent metadata
// leaves the ranges empty and the scans cover the whole segment.
void CollectTextDataRanges(Library* lib, const uint8_t* data, size_t size) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  if (ehdr->e_shoff == 0 || ehdr->e_shnum == 0 || ehdr->e_shentsize < sizeof(Elf64_Shdr)) return;
  if (ehdr->e_shoff > size || ehdr->e_shnum > (size - ehdr->e_shoff) / sizeof(Elf64_Shdr)) return;
  const auto* shdr = reinterpret_cast<const Elf64_Shdr*>(data + ehdr->e_shoff);
  const Elf64_Shdr* symtab = nullptr;
  for (int i = 0; i < ehdr->e_shnum; ++i) {
    if (shdr[i].sh_type == SHT_SYMTAB) {
      symtab = &shdr[i];
      break;
    }
  }
  if (symtab == nullptr || symtab->sh_link >= ehdr->e_shnum) return;
  const Elf64_Shdr& strtab = shdr[symtab->sh_link];
  if (symtab->sh_offset > size || symtab->sh_size > size - symtab->sh_offset) return;
  if (strtab.sh_offset > size || strtab.sh_size > size - strtab.sh_offset) return;
  if (symtab->sh_entsize < sizeof(Elf64_Sym)) return;
  const auto* syms = reinterpret_cast<const Elf64_Sym*>(data + symtab->sh_offset);
  const char* strs = reinterpret_cast<const char*>(data + strtab.sh_offset);
  const size_t count = symtab->sh_size / sizeof(Elf64_Sym);
  // (address, is_data) for mapping symbols inside executable PT_LOADs.
  std::vector<std::pair<uint64_t, bool>> marks;
  for (size_t i = 0; i < count; ++i) {
    const Elf64_Sym& s = syms[i];
    if (s.st_name >= strtab.sh_size) continue;
    const char* name = strs + s.st_name;
    if (name[0] != '$' || (name[1] != 'd' && name[1] != 'x')) continue;
    if (name[2] != '\0' && name[2] != '.') continue;
    for (int j = 0; j < lib->file_phnum; ++j) {
      const Elf64_Phdr& ph = lib->file_phdr[j];
      if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && s.st_value >= ph.p_vaddr &&
          s.st_value < ph.p_vaddr + ph.p_filesz) {
        marks.emplace_back(s.st_value, name[1] == 'd');
        break;
      }
    }
  }
  if (marks.empty()) return;
  std::sort(marks.begin(), marks.end());
  auto& ranges = lib->text_data_ranges;
  for (size_t i = 0; i < marks.size(); ++i) {
    if (!marks[i].second) continue;
    uint64_t end = i + 1 < marks.size() ? marks[i + 1].first : UINT64_MAX;
    for (int j = 0; j < lib->file_phnum; ++j) {
      const Elf64_Phdr& ph = lib->file_phdr[j];
      if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && marks[i].first >= ph.p_vaddr &&
          marks[i].first < ph.p_vaddr + ph.p_filesz) {
        end = std::min(end, ph.p_vaddr + ph.p_filesz);
        break;
      }
    }
    if (end > marks[i].first) ranges.emplace_back(marks[i].first, end);
  }
  // Sorted by start with overlapping/adjacent ranges merged, so
  // InTextDataRange can binary-search (it runs per word over every
  // executable segment).
  std::sort(ranges.begin(), ranges.end());
  size_t out = 0;
  for (size_t i = 1; i < ranges.size(); ++i) {
    if (ranges[i].first <= ranges[out].second) {
      ranges[out].second = std::max(ranges[out].second, ranges[i].second);
    } else {
      ranges[++out] = ranges[i];
    }
  }
  if (!ranges.empty()) ranges.resize(out + 1);
}

// text_data_ranges is sorted by start and non-overlapping
// (CollectTextDataRanges): the only candidate is the last range starting at
// or before vaddr.
bool InTextDataRange(const Library* lib, uint64_t vaddr) {
  const auto& ranges = lib->text_data_ranges;
  auto it = std::upper_bound(ranges.begin(), ranges.end(), vaddr,
                             [](uint64_t v, const std::pair<uint64_t, uint64_t>& r) {
                               return v < r.first;
                             });
  if (it == ranges.begin()) return false;
  --it;
  return vaddr < it->second;
}

bool RejectShadowCallStack(Library* lib, std::string* error) {
  for (uint16_t i = 0; i < lib->file_phnum; ++i) {
    const Elf64_Phdr& ph = lib->file_phdr[i];
    if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
    const uint8_t* seg = lib->load_bias + ph.p_vaddr;
    for (uint64_t at = 0; at + 4 <= ph.p_filesz; at += 4) {
      if (InTextDataRange(lib, ph.p_vaddr + at)) continue;
      uint32_t w;
      std::memcpy(&w, seg + at, 4);
      if (w == kScsPush || w == kScsPop) {
        Fail(error, lib->name +
                        ": built with ShadowCallStack (x18 is reserved on Darwin); unsupported");
        return false;
      }
    }
  }
  return true;
}

bool RewriteThreadPointerAccess(Library* lib, std::string* error) {
  if (!RejectShadowCallStack(lib, error)) return false;
  if (lib->island_size == 0) return true;
  uint8_t* island = lib->base + lib->island_offset;
  // The island pages are MAP_JIT pages (PlaceJitPages); writes run
  // under the toggle and the final RX is recorded by ProtectSegments.
  // Only a load that placed no JIT pages (no PF_X segment claimed the
  // island) falls back to the plain RW mapping.
  const bool island_jit = IsJitPage(lib, reinterpret_cast<uintptr_t>(island));
  if (!island_jit &&
      mmap(island, lib->island_size, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    Fail(error, lib->name + ": cannot map the thread-pointer stub island");
    return false;
  }
  size_t stub_at = 0;
  for (uint16_t i = 0; i < lib->file_phnum; ++i) {
    const Elf64_Phdr& ph = lib->file_phdr[i];
    if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
    uint8_t* seg = lib->load_bias + ph.p_vaddr;
    for (uint64_t at = 0; at + 4 <= ph.p_filesz; at += 4) {
      if (InTextDataRange(lib, ph.p_vaddr + at)) continue;
      uint8_t* site = seg + at;
      uint32_t w;
      std::memcpy(&w, site, 4);
      bool is_mrs = (w & ~0x1Fu) == kMrsTpidrEl0;
      bool is_msr = (w & ~0x1Fu) == kMsrTpidrEl0;
      if (!is_mrs && !is_msr) continue;
      uint32_t rt = w & 0x1F;
      if (!EnsureWritable(lib, site, 4)) {
        Fail(error, lib->name + ": cannot make a thread-pointer site writable");
        return false;
      }
      if (rt == 31 && is_mrs) {  // mrs xzr, tpidr_el0: no observable effect
        JitWriteScope write(lib, reinterpret_cast<uintptr_t>(site), 4);
        std::memcpy(site, &kNop, 4);
      } else {  // includes msr tpidr_el0, xzr (clears the thread pointer)
        if (stub_at + kTpStubSlot > lib->island_size) {
          Fail(error, lib->name + ": thread-pointer stub island overflow");
          return false;
        }
        uint8_t* stub = island + stub_at;
        // B imm26 reaches +-128 MiB; the island sits after the segments, so a
        // large library could otherwise wrap the offset silently.
        if (!TpBranchInRange(site, stub) || !TpBranchInRange(stub + kTpStubSlot, site + 4)) {
          Fail(error, lib->name + ": thread-pointer stub island out of branch range");
          return false;
        }
        stub_at += kTpStubSlot;
        {
          JitWriteScope write(lib, reinterpret_cast<uintptr_t>(stub), kTpStubSlot);
          EmitTpStub(stub, site, rt, is_mrs);
        }
        uint32_t b = TpEncB(site, stub);
        JitWriteScope write(lib, reinterpret_cast<uintptr_t>(site), 4);
        std::memcpy(site, &b, 4);
      }
      ++lib->tp_rewrites;
    }
    FlushInstructionCache(seg, static_cast<size_t>(ph.p_filesz));
  }
  if (!island_jit && mprotect(island, lib->island_size, PROT_READ | PROT_EXEC) != 0) {
    Fail(error, lib->name + ": cannot make the thread-pointer stub island executable");
    return false;
  }
  FlushInstructionCache(island, lib->island_size);
  return true;
}
#endif  // GESHER_ELF_NATIVE_ARM64


// Makes the pages of [base, base + map_size) that no PT_LOAD segment covers
// inaccessible and uncommitted (an anonymous PROT_NONE mapping over them).
bool ProtectGaps(Library* lib, const Elf64_Phdr* phdr, int phnum, std::string* error) {
  std::vector<std::pair<uintptr_t, uintptr_t>> used;
  const auto bias = reinterpret_cast<uintptr_t>(lib->load_bias);
  for (int i = 0; i < phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    used.emplace_back(bias + PageDown(phdr[i].p_vaddr),
                      bias + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz));
  }
#ifdef GESHER_ELF_NATIVE_ARM64
  if (lib->island_size > 0) {
    used.emplace_back(reinterpret_cast<uintptr_t>(lib->base) + lib->island_offset,
                      reinterpret_cast<uintptr_t>(lib->base) + lib->island_offset +
                          lib->island_size);
  }
#endif
  std::sort(used.begin(), used.end());
  uintptr_t at = reinterpret_cast<uintptr_t>(lib->base);
  const uintptr_t end = at + lib->map_size;
  auto protect = [&](uintptr_t from, uintptr_t to) {
    // Whole host pages only: a partial edge page holds segment bytes and
    // keeps the segment's protection (ProtectSegments' union).
    from = HostPageUp(from);
    to = HostPageDown(to);
    if (from >= to) return true;
    void* p = reinterpret_cast<void*>(from);
    const size_t n = to - from;
    if (mmap(p, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p) return true;
    return mprotect(p, n, PROT_NONE) == 0;  // at least inaccessible
  };
  for (const auto& r : used) {
    if (!protect(at, std::min(r.first, end))) {
      Fail(error, "cannot make the gaps between segments inaccessible");
      return false;
    }
    at = std::max(at, r.second);
  }
  if (!protect(at, end)) {
    Fail(error, "cannot make the gaps between segments inaccessible");
    return false;
  }
  return true;
}

// Gives the parts of the caller's reservation this object mapped over back
// as bionic does (soinfo_free: an anonymous PROT_NONE mapping, MAP_FIXED):
// still mapped, the caller's. gesher-base replaces each range under its lock
// in one step (it punches the range, then fills the same placeholder), so no
// other mapping can take it in between. If that fails, what of the object is
// left there is at least taken down: file views unmapped, other pages made
// inaccessible.
void GiveBackCallerRanges(Library* lib) {
  for (const auto& range : lib->caller_ranges) {
    void* p = range.first;
    if (mmap(p, range.second, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == p) {
      continue;
    }
    std::fprintf(stderr, "gesher elf: %s: cannot map [%p, %p) of the caller's reservation back "
                 "PROT_NONE (errno %d)\n", lib->name.c_str(), p,
                 static_cast<void*>(range.first + range.second), errno);
#ifdef _WIN32
    for (uint8_t* at = range.first; at < range.first + range.second;) {
      MEMORY_BASIC_INFORMATION info;
      if (VirtualQuery(at, &info, sizeof(info)) != sizeof(info)) break;
      uint8_t* run_end = std::min(range.first + range.second,
                                  static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
      const size_t n = static_cast<size_t>(run_end - at);
      if (info.Type == MEM_MAPPED) {
        munmap(at, n);
      } else if (info.State == MEM_COMMIT && (info.Protect & 0xff) != PAGE_NOACCESS) {
        mprotect(at, n, PROT_NONE);
      }
      at = run_end;
    }
#else
    // Page-step: unmap each host page and put a PROT_NONE page back, which
    // gives the range back in the state the caller reserved it in.
    const size_t ps = HostPageSize();
    for (uint8_t* at = range.first; at < range.first + range.second; at += ps) {
      munmap(at, ps);
      mmap(at, ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    }
#endif
  }
  lib->caller_ranges.clear();
}

// Removes `lib` from the objects munmap looks for (g_reserved_objects).
void ForgetReservedObject(Library* lib) {
  std::lock_guard<std::mutex> lock(g_reserved_mutex);
  auto& v = g_reserved_objects;
  const size_t before = v.size();
  v.erase(std::remove(v.begin(), v.end(), lib), v.end());
  g_reserved_count -= before - v.size();
}

// Maps the PT_LOAD segments of the object into a fresh reservation. Fills
// base, load_bias, map_size. Returns false on error.
//
// With the file open (`fd`) and placeholder-based mmap, each segment is a
// private view of the file (MAP_PRIVATE | MAP_FIXED into the reservation, as
// bionic's linker maps them): code and read-only data stay the file's shared,
// demand-paged pages, which every process loading the object shares and
// nothing charges to commit; writable data is copy-on-write, private where
// written (relocations); .bss is anonymous zero pages. A segment whose file
// offset and address differ modulo the page size is copied into anonymous
// pages instead, and so is every segment of an object loaded from memory, or
// without placeholders, or whose segments share a page.
//
// With options.use_reserved (android_dlopen_ext's RESERVED_ADDRESS/_HINT), the
// span goes at the start of the caller's reservation when it fits, as bionic's
// ElfReader::ReserveAddressSpace places it: no reservation of the loader's own,
// every mapping MAP_FIXED over the caller's pages, which stay the caller's
// (mapped_by_caller; caller_ranges records what was mapped over). Pages of
// the span between segments keep what the caller mapped there with file
// views, and become PROT_NONE when the segments are copied (ProtectGaps). A
// span that does not fit, or reaches pages gesher-base does not track, fails
// the load before anything is mapped; with the hint, one that does not fit
// is loaded anywhere.
// `fd_offset`: where `data` starts in the file `fd` (LoadFileRange), page aligned.
bool MapSegments(Library* lib, const uint8_t* data, size_t size, int fd, uint64_t fd_offset,
                 const LoadOptions& options, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  if (ehdr->e_phoff > size || ehdr->e_phnum * sizeof(Elf64_Phdr) > size - ehdr->e_phoff) {
    Fail(error, "program headers outside the file");
    return false;
  }
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  lib->file_phdr = phdr;
  lib->file_phnum = ehdr->e_phnum;
#ifdef GESHER_ELF_NATIVE_ARM64
  CollectTextDataRanges(lib, data, size);
#endif

  // Span of all PT_LOAD segments, and whether their pages overlap (two
  // segments on one page cannot be two views).
  uint64_t min_vaddr = UINT64_MAX, max_vaddr = 0;
  // File views map at segment page boundaries; with host pages larger
  // than the guest's 4 KiB (Apple Silicon), a segment page is not a host
  // page boundary and the view cannot land — copy instead (always
  // correct, just slower).
  bool can_view = fd >= 0 && gesher_mmap_placeholders() != 0 && HostPageSize() == kPageSize;
  std::vector<std::pair<uint64_t, uint64_t>> pages;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    if (phdr[i].p_filesz > phdr[i].p_memsz || phdr[i].p_offset > size ||
        phdr[i].p_filesz > size - phdr[i].p_offset) {
      Fail(error, "a PT_LOAD segment outside the file");
      return false;
    }
    min_vaddr = std::min(min_vaddr, phdr[i].p_vaddr);
    max_vaddr = std::max(max_vaddr, phdr[i].p_vaddr + phdr[i].p_memsz);
    pages.emplace_back(PageDown(phdr[i].p_vaddr), PageUp(phdr[i].p_vaddr + phdr[i].p_memsz));
  }
  if (min_vaddr == UINT64_MAX) {
    Fail(error, "no PT_LOAD segments");
    return false;
  }
  std::sort(pages.begin(), pages.end());
  bool shared_pages = false;
  for (size_t i = 1; i < pages.size(); ++i) {
    if (pages[i].first < pages[i - 1].second) shared_pages = true;
  }
  lib->overlapping_load_pages = shared_pages;
  if (shared_pages) can_view = false;
  min_vaddr = PageDown(min_vaddr);
  max_vaddr = PageUp(max_vaddr);
  lib->map_size = max_vaddr - min_vaddr;
#ifdef GESHER_ELF_NATIVE_ARM64
  // Size the tpidr_el0 stub island from a pre-scan of the executable
  // segments' file bytes (the rewrite itself runs after relocation).
  {
    size_t sites = 0;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
      const Elf64_Phdr& ph = phdr[i];
      if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
      const uint8_t* seg = data + ph.p_offset;
      for (uint64_t at = 0; at + 4 <= ph.p_filesz; at += 4) {
        uint32_t w;
        std::memcpy(&w, seg + at, 4);
        if ((w & ~0x1Fu) == 0xD53BD040u || (w & ~0x1Fu) == 0xD51BD040u) ++sites;
      }
    }
    if (sites > 0) {
      lib->island_offset = HostPageUp(lib->map_size);
      lib->island_size = HostPageUp(sites * kTpStubSlot);
      lib->map_size = lib->island_offset + lib->island_size;
    }
  }
#endif

  uint8_t* reserved = nullptr;
  if (options.use_reserved) {
    if (lib->map_size > options.reserved_size) {
      if (!options.reserved_hint) {
        // bionic's text, including its first number (reserved_size - load_size, negative).
        char message[256];
        // The name is the file's path, as bionic's ElfReader names it.
        std::snprintf(message, sizeof(message),
                      "reserved address space %zd smaller than %zd bytes needed for \"%s\"",
                      static_cast<ssize_t>(options.reserved_size - lib->map_size),
                      static_cast<ssize_t>(lib->map_size), lib->path.c_str());
        Fail(error, message);
        return false;
      }
      // Too small for a hint: anywhere, as without one.
    } else {
      // Only the span is used, whatever reserved_size says beyond it.
      const auto at = reinterpret_cast<uintptr_t>(options.reserved_addr);
      if (at == 0 || at % kPageSize != 0 || lib->map_size > UINTPTR_MAX - at) {
        // bionic would mmap MAP_FIXED there and fail; never map elsewhere.
        char message[600];
        std::snprintf(message, sizeof(message),
                      "reserved address %p is not a page-aligned address range for \"%s\"",
                      options.reserved_addr, lib->path.c_str());
        Fail(error, message);
        return false;
      }
      // bionic maps MAP_FIXED over whatever is there. gesher-base's MAP_FIXED
      // replaces only its own mappings, and each one within one mapping of
      // the caller's (gesher_mmap_fixed_replaces). Every mapping this load
      // will make is checked first, so a span reaching address space that is
      // free, not gesher-base's, or a mapping crossing from one of the
      // caller's mappings into another fails here, before anything is mapped.
      std::vector<std::pair<uint8_t*, size_t>> planned;
      uint8_t* bias = static_cast<uint8_t*>(options.reserved_addr) - min_vaddr;
      if (!can_view) {
        planned.emplace_back(static_cast<uint8_t*>(options.reserved_addr), lib->map_size);
      } else {
        for (int i = 0; i < ehdr->e_phnum; ++i) {
          const Elf64_Phdr& ph = phdr[i];
          if (ph.p_type != PT_LOAD) continue;
          uint8_t* seg_page = bias + PageDown(ph.p_vaddr);
          uint8_t* seg_end = bias + PageUp(ph.p_vaddr + ph.p_memsz);
          uint8_t* file_page_end = bias + PageUp(ph.p_vaddr + ph.p_filesz);
          if (ph.p_filesz > 0) planned.emplace_back(seg_page, file_page_end - seg_page);
          uint8_t* anon_start = ph.p_filesz > 0 ? file_page_end : seg_page;
          if (seg_end > anon_start) planned.emplace_back(anon_start, seg_end - anon_start);
        }
      }
      for (const auto& range : planned) {
        if (gesher_mmap_fixed_replaces(range.first, range.second) != 0) continue;
        char message[700];
        std::snprintf(message, sizeof(message),
                      "reserved address space [%p, %p) needed for \"%s\" is not one mapping "
                      "of the caller's at [%p, %p)",
                      options.reserved_addr,
                      static_cast<void*>(static_cast<uint8_t*>(options.reserved_addr) + lib->map_size),
                      lib->path.c_str(), static_cast<void*>(range.first),
                      static_cast<void*>(range.first + range.second));
        Fail(error, message);
        return false;
      }
      reserved = static_cast<uint8_t*>(options.reserved_addr);
    }
  }

  if (!can_view) {
    // Copy while writable, then give each segment its requested protection,
    // just like file views. IFUNC resolvers can run during relocation, before
    // the final protection pass; leaving copied code RW would make that path
    // non-executable (including every LoadFromMemory request).
    if (reserved != nullptr) {
      // From here on a failure gives the span back PROT_NONE (DiscardLibrary):
      // a failed MAP_FIXED may already have replaced the caller's pages.
      lib->base = reserved;
      lib->mapped_by_caller = true;
      lib->caller_ranges.emplace_back(reserved, lib->map_size);
    }
    void* reservation = mmap(reserved, lib->map_size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | (reserved ? MAP_FIXED : 0), -1, 0);
    if (reservation == MAP_FAILED || (reserved != nullptr && reservation != reserved)) {
      Fail(error, reserved ? "mapping into the reserved address space failed"
                           : "mmap reservation failed");
      return false;
    }
    lib->base = static_cast<uint8_t*>(reservation);
    lib->load_bias = lib->base - min_vaddr;
#ifdef GESHER_ELF_NATIVE_ARM64
    if (!PlaceJitPages(lib, ehdr, phdr, error)) return false;
#endif
    for (int i = 0; i < ehdr->e_phnum; ++i) {
      if (phdr[i].p_type != PT_LOAD) continue;
      uint8_t* seg = lib->load_bias + phdr[i].p_vaddr;
      if (phdr[i].p_filesz > 0) {
#ifdef GESHER_ELF_NATIVE_ARM64
        JitWriteScope write(lib, reinterpret_cast<uintptr_t>(seg),
                            static_cast<size_t>(phdr[i].p_filesz));
#endif
        std::memcpy(seg, data + phdr[i].p_offset, phdr[i].p_filesz);
      }
      // .bss (p_memsz > p_filesz) stays zero from the anonymous mapping.
    }
    // The copied bytes include code on MAP_JIT pages, and IFUNC
    // resolvers execute them during Link, before any later seal:
    // invalidate the instruction cache over each executable
    // segment's file bytes now. Per segment, never the whole span:
    // gap pages have no read access (or no translation yet), and
    // cache maintenance on them can fault at EL0.
#ifdef GESHER_ELF_NATIVE_ARM64
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X) || ph.p_filesz == 0) continue;
      FlushInstructionCache(lib->load_bias + ph.p_vaddr,
                            static_cast<size_t>(ph.p_filesz));
    }
#endif
    if (!ProtectSegments(lib, data, error)) return false;
    // Pages of the span between segments: inaccessible and uncommitted, as
    // they are in a file-view load (and as bionic leaves a reservation's).
    if (!ProtectGaps(lib, phdr, ehdr->e_phnum, error)) return false;
    // With overlapping segments the last protection wins. Do not mark a
    // whole segment writable in that case: EnsureWritable checks each page.
    if (!shared_pages) {
      for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdr[i].p_type != PT_LOAD || !(phdr[i].p_flags & PF_W)) continue;
        lib->writable.emplace_back(
            reinterpret_cast<uintptr_t>(lib->load_bias + PageDown(phdr[i].p_vaddr)),
            reinterpret_cast<uintptr_t>(lib->load_bias + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz)));
      }
    }
    return true;
  }

  // The reservation: inaccessible and uncommitted; the segments replace parts
  // of it, and the gaps between them stay so. The caller's, when it gave one.
  if (reserved != nullptr) {
    lib->base = reserved;
    lib->mapped_by_caller = true;
  } else {
    void* reservation = mmap(nullptr, lib->map_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reservation == MAP_FAILED) {
      Fail(error, "mmap reservation failed");
      return false;
    }
    lib->base = static_cast<uint8_t*>(reservation);
  }
  lib->load_bias = lib->base - min_vaddr;
#ifdef GESHER_ELF_NATIVE_ARM64
  if (!PlaceJitPages(lib, ehdr, phdr, error)) return false;
#endif

  size_t viewed = 0, copied = 0;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    const Elf64_Phdr& ph = phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    const int prot = LoadProt(lib, ph.p_flags);
    uint8_t* seg_page = lib->load_bias + PageDown(ph.p_vaddr);
    uint8_t* seg_end = lib->load_bias + PageUp(ph.p_vaddr + ph.p_memsz);
    uint8_t* file_end = lib->load_bias + ph.p_vaddr + ph.p_filesz;  // end of the file's bytes
    uint8_t* file_page_end = lib->load_bias + PageUp(ph.p_vaddr + ph.p_filesz);
    if (prot & PROT_WRITE) {
      lib->writable.emplace_back(reinterpret_cast<uintptr_t>(seg_page),
                                 reinterpret_cast<uintptr_t>(seg_end));
    }
    if (ph.p_filesz > 0) {
      const size_t len = static_cast<size_t>(file_page_end - seg_page);
      bool mapped = false;
      if (lib->mapped_by_caller) lib->caller_ranges.emplace_back(seg_page, len);
#ifdef GESHER_ELF_NATIVE_ARM64
      // A segment touching MAP_JIT pages is copied, never file-mapped:
      // a MAP_FIXED file view would replace the JIT page, and written
      // code pages cannot regain EXEC without MAP_JIT.
      bool touches_jit = false;
      for (uintptr_t page = HostPageDown(reinterpret_cast<uintptr_t>(seg_page));
           page < reinterpret_cast<uintptr_t>(file_page_end); page += HostPageSize()) {
        if (IsJitPage(lib, page)) touches_jit = true;
      }
      if (touches_jit) {
        for (uintptr_t page = HostPageDown(reinterpret_cast<uintptr_t>(seg_page));
             page < reinterpret_cast<uintptr_t>(file_page_end); page += HostPageSize()) {
          if (IsJitPage(lib, page)) continue;  // already placed, zero-filled
          if (mmap(reinterpret_cast<void*>(page), HostPageSize(), PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
              reinterpret_cast<void*>(page)) {
            Fail(error, "mapping a segment failed");
            return false;
          }
        }
        JitWriteScope write(lib, reinterpret_cast<uintptr_t>(lib->load_bias + ph.p_vaddr),
                            static_cast<size_t>(ph.p_filesz));
        std::memcpy(lib->load_bias + ph.p_vaddr, data + ph.p_offset, ph.p_filesz);
        copied += len;
        mapped = true;  // handled; ProtectSegments sets final protections
      }
#endif
      if (!mapped && ph.p_vaddr % kPageSize == ph.p_offset % kPageSize) {
        mapped = mmap(seg_page, len, prot, MAP_PRIVATE | MAP_FIXED, fd,
                      static_cast<off_t>(fd_offset + PageDown(ph.p_offset))) == seg_page;
      }
      if (mapped) {
        viewed += len;
      } else {
        // Not mappable at this address: the file's bytes copied into
        // anonymous pages, as for an object in memory.
        if (mmap(seg_page, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0) != seg_page) {
          Fail(error, "mapping a segment failed");
          return false;
        }
        std::memcpy(lib->load_bias + ph.p_vaddr, data + ph.p_offset, ph.p_filesz);
        if (prot != (PROT_READ | PROT_WRITE) && mprotect(seg_page, len, prot) != 0) {
          Fail(error, "mprotect of a segment failed");
          return false;
        }
        copied += len;
      }
      // .bss that starts inside the last file page: the file's bytes after
      // p_filesz on that page (the next segment's) read as zeros.
      if (ph.p_memsz > ph.p_filesz && file_end < file_page_end) {
        uint8_t* zero_end = std::min(file_page_end, lib->load_bias + ph.p_vaddr + ph.p_memsz);
        if (!EnsureWritable(lib, file_end, static_cast<size_t>(zero_end - file_end))) {
          Fail(error, "cannot zero the start of a segment's .bss");
          return false;
        }
#ifdef GESHER_ELF_NATIVE_ARM64
        JitWriteScope write(lib, reinterpret_cast<uintptr_t>(file_end),
                            static_cast<size_t>(zero_end - file_end));
#endif
        std::memset(file_end, 0, static_cast<size_t>(zero_end - file_end));
      }
    }
    // The rest of .bss: anonymous zero pages.
    uint8_t* anon_start = ph.p_filesz > 0 ? file_page_end : seg_page;
    if (seg_end > anon_start && lib->mapped_by_caller) {
      lib->caller_ranges.emplace_back(anon_start, static_cast<size_t>(seg_end - anon_start));
    }
#ifdef GESHER_ELF_NATIVE_ARM64
    if (seg_end > anon_start) {
      // MAP_JIT pages in the range are already placed and zero-filled;
      // map only the plain pages between them.
      uintptr_t at = reinterpret_cast<uintptr_t>(anon_start);
      const uintptr_t end_at = reinterpret_cast<uintptr_t>(seg_end);
      while (at < end_at) {
        if (IsJitPage(lib, at)) {
          at = HostPageUp(at + 1);
          continue;
        }
        uintptr_t run_end = at;
        while (run_end < end_at && !IsJitPage(lib, run_end)) run_end += HostPageSize();
        run_end = std::min(run_end, end_at);
        if (mmap(reinterpret_cast<void*>(at), static_cast<size_t>(run_end - at), prot,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) !=
            reinterpret_cast<void*>(at)) {
          Fail(error, "mapping a segment's .bss failed");
          return false;
        }
        at = run_end;
      }
    }
#else
    if (seg_end > anon_start &&
        mmap(anon_start, static_cast<size_t>(seg_end - anon_start), prot,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != anon_start) {
      Fail(error, "mapping a segment's .bss failed");
      return false;
    }
#endif
  }
  if (copied != 0) {
    std::fprintf(stderr, "gesher elf: %s: 0x%zx bytes of segments mapped, 0x%zx copied\n",
                 lib->name.c_str(), viewed, copied);
  }
  return true;
}

// Set each segment's requested protection when copied and after relocation.
// For a guest aarch64
// object, executable segments are made readable but NOT executable: the host
// never runs guest code, the translator reads it (ADR 0047).
bool ProtectSegments(Library* lib, const uint8_t* data, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  // Protections land at host-page granularity: a host page takes the
  // union of the protections of the segments covering any of its bytes,
  // and pages no segment covers become inaccessible.
  const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
  const uintptr_t end = HostPageUp(base + lib->map_size);
  const size_t host_page = HostPageSize();
  uintptr_t run_start = base;
  int run_prot = -1;
#ifdef GESHER_ELF_NATIVE_ARM64
  bool run_jit = false;
#endif
  auto flush = [&](uintptr_t upto) {
    if (run_prot < 0 || upto <= run_start) return true;
#ifdef GESHER_ELF_NATIVE_ARM64
    if (run_jit) {
      // A MAP_JIT run is RX in EXEC mode already; record RX through
      // the shim's mprotect, which needs an open write section to
      // exit. Open one, then let mprotect close it and record RX.
      gesher_jit_write_enter();
      if (mprotect(reinterpret_cast<void*>(run_start), upto - run_start,
                   PROT_READ | PROT_EXEC) != 0) {
        // Balance the depth: a failed seal must not leave the thread
        // parked in write mode.
        gesher_jit_write_exit();
        return false;
      }
      return true;
    }
#endif
    return mprotect(reinterpret_cast<void*>(run_start), upto - run_start, run_prot) == 0;
  };
  for (uintptr_t page = base; page < end; page += host_page) {
    int prot = PROT_NONE;
    for (int i = 0; i < ehdr->e_phnum; ++i) {
      if (phdr[i].p_type != PT_LOAD) continue;
      const uintptr_t seg_start = reinterpret_cast<uintptr_t>(lib->load_bias) + PageDown(phdr[i].p_vaddr);
      const uintptr_t seg_end =
          reinterpret_cast<uintptr_t>(lib->load_bias) + PageUp(phdr[i].p_vaddr + phdr[i].p_memsz);
      if (page < seg_end && page + host_page > seg_start) prot |= LoadProt(lib, phdr[i].p_flags);
    }
#ifdef GESHER_ELF_NATIVE_ARM64
    // The tpidr_el0 stub island sits past the segments; it stays RX.
    if (lib->island_size > 0 && page >= base + lib->island_offset &&
        page < base + lib->island_offset + lib->island_size) {
      prot = PROT_READ | PROT_EXEC;
    }
    const bool jit = IsJitPage(lib, page);
    if (jit) {
      // Executable bytes live on MAP_JIT pages, which are never RWX:
      // the final protection is RX. Data bytes sharing the host page
      // (a 4K-aligned ELF's segment boundary) were written during
      // Link under the toggle; a guest runtime write to them faults,
      // the known cost of a mixed page (16K-aligned objects, ART's
      // included, have none).
      prot = PROT_READ | PROT_EXEC;
    } else if ((prot & PROT_EXEC) != 0 && (prot & PROT_WRITE) != 0) {
      prot &= ~PROT_WRITE;  // W^X: never request RWX
    }
    if (prot != run_prot || jit != run_jit) {
#else
    if (prot != run_prot) {
#endif
      if (!flush(page)) {
        Fail(error, "mprotect of a segment failed");
        return false;
      }
      run_start = page;
      run_prot = prot;
#ifdef GESHER_ELF_NATIVE_ARM64
      run_jit = jit;
#endif
    }
  }
  if (!flush(end)) {
    Fail(error, "mprotect of a segment failed");
    return false;
  }
  return true;
}

// Registers a guest aarch64 object's executable segments with the translator,
// so branches into them run as guest code.
void RegisterGuestCode(Library* lib, const uint8_t* data) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD || !(phdr[i].p_flags & PF_X)) continue;
    uint8_t* start = lib->load_bias + PageDown(phdr[i].p_vaddr);
    size_t len = PageUp(phdr[i].p_vaddr + phdr[i].p_memsz) - PageDown(phdr[i].p_vaddr);
    const std::string& name = lib->soname.empty() ? lib->name : lib->soname;
    guest_arm64::AddCode(start, len, name.c_str());
  }
}

// Resolves an on-disk dynamic string without reading past DT_STRSZ or the
// file-backed part of its PT_LOAD segment.
std::optional<std::string_view> DynamicString(const Library& lib, const uint8_t* data,
                                              uint64_t offset) {
  if (lib.strtab == nullptr || offset >= lib.strtab_size) return std::nullopt;
  const uintptr_t table = reinterpret_cast<uintptr_t>(lib.strtab) -
                          reinterpret_cast<uintptr_t>(lib.load_bias);
  for (size_t i = 0; i < lib.file_phnum; ++i) {
    const auto& ph = lib.file_phdr[i];
    if (ph.p_type != PT_LOAD || table < ph.p_vaddr) continue;
    const uint64_t table_offset = table - ph.p_vaddr;
    if (table_offset >= ph.p_filesz || offset >= ph.p_filesz - table_offset) continue;
    const size_t remaining =
        std::min<uint64_t>(lib.strtab_size - offset, ph.p_filesz - table_offset - offset);
    const char* start = reinterpret_cast<const char*>(data + ph.p_offset + table_offset + offset);
    if (const void* end = std::memchr(start, 0, remaining)) {
      return std::string_view(start, static_cast<const char*>(end) - start);
    }
  }
  return std::nullopt;
}

// Parses PT_DYNAMIC and PT_TLS.
bool ParseDynamic(Library* lib, const uint8_t* data, bool main_executable,
                  std::string_view* runpath, std::string* error) {
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  const Elf64_Dyn* dyn = nullptr;

  // The program headers as mapped: PT_PHDR, else the PT_LOAD holding e_phoff.
  lib->phnum = ehdr->e_phnum;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type == PT_PHDR) {
      lib->phdr = reinterpret_cast<const Elf64_Phdr*>(lib->load_bias + phdr[i].p_vaddr);
    }
  }
  for (int i = 0; i < ehdr->e_phnum && lib->phdr == nullptr; ++i) {
    if (phdr[i].p_type == PT_LOAD && phdr[i].p_offset <= ehdr->e_phoff &&
        ehdr->e_phoff + ehdr->e_phnum * sizeof(Elf64_Phdr) <= phdr[i].p_offset + phdr[i].p_filesz) {
      lib->phdr = reinterpret_cast<const Elf64_Phdr*>(lib->load_bias + phdr[i].p_vaddr +
                                                      (ehdr->e_phoff - phdr[i].p_offset));
    }
  }

  if (ehdr->e_entry != 0) lib->entry = lib->load_bias + ehdr->e_entry;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type == PT_INTERP) lib->has_interp = true;
    if (phdr[i].p_type == PT_DYNAMIC) {
      dyn = reinterpret_cast<const Elf64_Dyn*>(lib->load_bias + phdr[i].p_vaddr);
    } else if (phdr[i].p_type == PT_TLS) {
      lib->tls.present = true;
      lib->tls.init_image = lib->load_bias + phdr[i].p_vaddr;
      lib->tls.init_size = phdr[i].p_filesz;
      lib->tls.total_size = phdr[i].p_memsz;
      lib->tls.align = phdr[i].p_align ? phdr[i].p_align : 1;
    }
  }
  if (dyn == nullptr) return true;

  size_t pltrel_size = 0;
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
    uint64_t v = d->d_un.d_val;
    uint8_t* p = lib->load_bias + d->d_un.d_ptr;
    switch (d->d_tag) {
      case DT_SYMTAB: lib->symtab = reinterpret_cast<const Elf64_Sym*>(p); break;
      case DT_STRTAB: lib->strtab = reinterpret_cast<const char*>(p); break;
      case DT_STRSZ: lib->strtab_size = v; break;
      case DT_SONAME: /* resolved after strtab is known */ break;
      case DT_HASH: {
        const uint32_t* h = reinterpret_cast<const uint32_t*>(p);
        lib->has_sysv_hash = true;
        lib->sysv_nbucket = h[0];
        lib->sysv_nchain = h[1];
        lib->sysv_buckets = h + 2;
        lib->sysv_chain = h + 2 + lib->sysv_nbucket;
        break;
      }
      case DT_GNU_HASH: {
        const uint32_t* h = reinterpret_cast<const uint32_t*>(p);
        lib->has_gnu_hash = true;
        lib->gnu_nbucket = h[0];
        lib->gnu_symndx = h[1];
        lib->gnu_maskwords = h[2];
        lib->gnu_shift2 = h[3];
        lib->gnu_bloom = reinterpret_cast<const uint64_t*>(h + 4);
        lib->gnu_buckets = reinterpret_cast<const uint32_t*>(lib->gnu_bloom + lib->gnu_maskwords);
        lib->gnu_chain = lib->gnu_buckets + lib->gnu_nbucket;
        break;
      }
      case DT_RELA: lib->rela = reinterpret_cast<const Elf64_Rela*>(p); break;
      case DT_RELASZ: lib->rela_count = v / sizeof(Elf64_Rela); break;
      case DT_JMPREL: lib->jmprel = reinterpret_cast<const Elf64_Rela*>(p); break;
      case DT_PLTRELSZ: pltrel_size = v; break;
      case DT_RELR: lib->relr = reinterpret_cast<const Elf64_Relr*>(p); break;
      case DT_RELRSZ: lib->relr_count = v / sizeof(Elf64_Relr); break;
      case DT_ANDROID_RELR: lib->relr = reinterpret_cast<const Elf64_Relr*>(p); break;
      case DT_ANDROID_RELRSZ: lib->relr_count = v / sizeof(Elf64_Relr); break;
      case DT_ANDROID_RELA: lib->android_rela = p; break;
      case DT_ANDROID_RELASZ: lib->android_rela_size = v; break;
      case DT_TEXTREL: lib->text_relocations = true; break;
      case DT_SYMBOLIC: lib->symbolic_lookup = true; break;
      case DT_FLAGS:
        lib->text_relocations |= (v & DF_TEXTREL) != 0;
        lib->symbolic_lookup |= (v & DF_SYMBOLIC) != 0;
        break;
      case DT_FLAGS_1:
        lib->relocation_global |= (v & DF_1_GLOBAL) != 0;
        lib->keep_resident |= (v & DF_1_NODELETE) != 0;
        break;
      case DT_INIT: lib->init_func = reinterpret_cast<void (SYSV*)()>(p); break;
      case DT_FINI: lib->fini_func = reinterpret_cast<void (SYSV*)()>(p); break;
      case DT_INIT_ARRAY: lib->init_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_INIT_ARRAYSZ: lib->init_array_count = v / sizeof(void*); break;
      case DT_FINI_ARRAY: lib->fini_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_FINI_ARRAYSZ: lib->fini_array_count = v / sizeof(void*); break;
      case DT_PREINIT_ARRAY: lib->preinit_array = reinterpret_cast<void (SYSV**)()>(p); break;
      case DT_PREINIT_ARRAYSZ: lib->preinit_array_count = v / sizeof(void*); break;
      default: break;
    }
  }
  lib->jmprel_count = pltrel_size / sizeof(Elf64_Rela);

  // Dynamic strings now that strtab is set.
  for (const Elf64_Dyn* d = dyn; d->d_tag != DT_NULL; ++d) {
    if (d->d_tag == DT_SONAME && lib->strtab) {
      lib->soname = lib->strtab + d->d_un.d_val;
    } else if (d->d_tag == DT_NEEDED && lib->strtab) {
      lib->needed.emplace_back(lib->strtab + d->d_un.d_val);
    } else if (d->d_tag == DT_RUNPATH) {
      auto path = DynamicString(*lib, data, d->d_un.d_val);
      if (!path) {
        Fail(error, lib->name + ": invalid DT_RUNPATH string");
        return false;
      }
      *runpath = *path;
    }
  }
  // Bionic kept basename lookup for applications targeting pre-M. A modern
  // object with no DT_SONAME is still accessible through its file identity.
  const uint32_t target_sdk = ApplicationTargetSdkVersion();
  if (lib->soname.empty() && !main_executable && target_sdk != 0 && target_sdk < 23) {
    const size_t slash = lib->path.find_last_of("/\\");
    lib->soname = slash == std::string::npos ? lib->path : lib->path.substr(slash + 1);
  }
  return true;
}

// Applies one RELA relocation. Returns false and sets *error if a needed symbol
// is missing.
bool ApplyRela(Library* lib, const Elf64_Rela& r, std::string* error) {
  uint32_t type = ELF64_R_TYPE(r.r_info);
  uint32_t sym_index = ELF64_R_SYM(r.r_info);
  uint64_t* where = reinterpret_cast<uint64_t*>(lib->load_bias + r.r_offset);
  if (!EnsureWritable(lib, where, sizeof(*where))) {
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  }

  auto resolve = [&](ResolvedSymbol* rs) -> bool {
    const Elf64_Sym* sym = &lib->symtab[sym_index];
    *rs = ResolveForReloc(lib, sym);
    if (!rs->found) {
      const char* name = lib->strtab + sym->st_name;
      // A weak undefined symbol resolves to 0.
      if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) {
        rs->address = nullptr;
        rs->found = true;
        return true;
      }
      // An unresolved function: a stub that reports the call, so imports the
      // object never calls do not stop it loading.
      if (lib->stub_unresolved &&
          (type == R_X86_64_JUMP_SLOT || ELF64_ST_TYPE(sym->st_info) == STT_FUNC)) {
        rs->address = MakeUnresolvedStub(lib, name);
        rs->found = rs->address != nullptr;
        if (rs->found) {
          NoteLoad(lib, "gesher elf: %s: '%s' is not implemented (stubbed)\n",
                   lib->name.c_str(), name);
          return true;
        }
      }
      // An unresolved data object: an inaccessible placeholder (above).
      if (lib->stub_unresolved && (type == R_X86_64_GLOB_DAT || type == R_X86_64_64)) {
        rs->address = MakeUnresolvedData(lib, name);
        rs->found = rs->address != nullptr;
        if (rs->found) {
          NoteLoad(lib,
                   "gesher elf: %s: data '%s' is not provided (a placeholder that faults "
                   "if used)\n",
                   lib->name.c_str(), name);
          return true;
        }
      }
      Fail(error, lib->name + ": unresolved symbol '" + name + "'");
      return false;
    }
    return true;
  };

  switch (type) {
    case R_X86_64_RELATIVE:
    case R_X86_64_RELATIVE64:
      *where = reinterpret_cast<uint64_t>(lib->load_bias) + r.r_addend;
      break;
    case R_X86_64_GLOB_DAT:
    case R_X86_64_JUMP_SLOT: {
      ResolvedSymbol rs;
      if (!resolve(&rs)) return false;
      *where = reinterpret_cast<uint64_t>(rs.address) + r.r_addend;
      break;
    }
    case R_X86_64_64: {
      ResolvedSymbol rs;
      if (!resolve(&rs)) return false;
      *where = reinterpret_cast<uint64_t>(rs.address) + r.r_addend;
      break;
    }
    case R_X86_64_IRELATIVE: {
      void* addr = ResolveIfunc(lib->load_bias + r.r_addend);
      *where = reinterpret_cast<uint64_t>(addr);
      break;
    }
    case R_X86_64_DTPMOD64: {
      // Dynamic TLS: module id of the defining object.
      if (sym_index == 0) {
        *where = lib->tls.module_id;
      } else {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        *where = rs.lib ? const_cast<Library*>(rs.lib)->tls.module_id : lib->tls.module_id;
      }
      break;
    }
    case R_X86_64_DTPOFF64: {
      // DTPMOD64 and DTPOFF64 must describe the same defining object's TLS.
      // An importing symbol has st_value zero even when its definition has
      // a nonzero offset in the dependency's private initialization image.
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        sym_value = rs.sym ? rs.sym->st_value : 0;
      }
      *where = sym_value + r.r_addend;
      break;
    }
    case R_X86_64_TPOFF64: {
      // Initial-exec: offset from the thread pointer (negative, variant II).
      const Library* def = lib;
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        ResolvedSymbol rs;
        if (!resolve(&rs)) return false;
        if (rs.lib) def = rs.lib;
        sym_value = rs.sym ? rs.sym->st_value : 0;
      }
      if (!def->tls.is_static) {
        Fail(error, lib->name + ": initial-exec TLS of " + def->name +
                        ", whose TLS did not fit the static TLS reserve");
        return false;
      }
      int64_t tp_off = TlsTpOffset(def->tls) + static_cast<int64_t>(sym_value) + r.r_addend;
      *where = static_cast<uint64_t>(tp_off);
      break;
    }
    default:
      Fail(error, lib->name + ": unsupported relocation type " + std::to_string(type));
      return false;
  }
  return true;
}

// Applies one RELA relocation for a guest aarch64 object. A function symbol
// that resolves to a host (shim) address is bound to a guest trampoline so the
// guest's call crosses the ABI boundary (ADR 0047); data and guest-internal
// symbols keep their real (shared-address-space) address.
bool ApplyRelaAarch64(Library* lib, const Elf64_Rela& r, std::string* error) {
  uint32_t type = ELF64_R_TYPE(r.r_info);
  uint32_t sym_index = ELF64_R_SYM(r.r_info);
  uint64_t* where = reinterpret_cast<uint64_t*>(lib->load_bias + r.r_offset);
  if (!EnsureWritable(lib, where,
                      type == R_AARCH64_TLSDESC ? 2 * sizeof(*where) : sizeof(*where))) {
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  }
#ifdef GESHER_ELF_NATIVE_ARM64
  // Relocation stores to MAP_JIT pages run under the write toggle;
  // guest code (IFUNC resolvers) runs outside it.
  JitWriteScope jit_write(lib, reinterpret_cast<uintptr_t>(where),
                          type == R_AARCH64_TLSDESC ? 2 * sizeof(*where) : sizeof(*where));
#endif

  auto resolve_value = [&](bool as_function, uint64_t* out) -> bool {
    const Elf64_Sym* sym = &lib->symtab[sym_index];
    const char* name = lib->strtab + sym->st_name;
    // Resolution can run guest code: SymbolAddress calls the resolver for
    // STT_GNU_IFUNC symbols. Guest code on MAP_JIT pages cannot execute in
    // WRITE mode, so resolve outside the store scope and re-enter for the
    // store. (Stub creation inside resolution does its own balanced
    // Unseal/Seal pair and is safe at depth 0.)
#ifdef GESHER_ELF_NATIVE_ARM64
    jit_write.Exit();
#endif
    ResolvedSymbol rs = ResolveForReloc(lib, sym);
#ifdef GESHER_ELF_NATIVE_ARM64
    jit_write.Enter();
#endif
    if (!rs.found || rs.lib == nullptr) {
      // A libc interface whose host (shim) version has an x86-64-specific
      // layout or numbering (struct stat, epoll_event, syscall, setjmp...):
      // the translator's guest definition (ADR 0047).
      if (void* g = guest_arm64::GuestSymbol(name)) {
        *out = reinterpret_cast<uint64_t>(g);
        return true;
      }
    }
    if (!rs.found) {
      if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) { *out = 0; return true; }
      if (lib->stub_unresolved) {
        // An unresolved import: a host stub that reports the call, bound to a
        // guest trampoline so the guest can call it.
        void* stub = MakeUnresolvedStub(lib, name);
        void* bound = stub ? guest_arm64::BindHostFunction(stub) : nullptr;
        if (bound == nullptr) {
          Fail(error, lib->name + ": cannot allocate unresolved import '" + name + "'");
          return false;
        }
        *out = reinterpret_cast<uint64_t>(bound);
        NoteLoad(lib, "gesher elf: %s: '%s' is not implemented (stubbed)\n",
                 lib->name.c_str(), name);
        return true;
      }
      Fail(error, lib->name + ": unresolved symbol '" + name + "'");
      return false;
    }
    bool is_func = as_function || ELF64_ST_TYPE(sym->st_info) == STT_FUNC ||
                   ELF64_ST_TYPE(sym->st_info) == STT_GNU_IFUNC;
    if (is_func && rs.lib == nullptr) {
      // A host function: bind a guest trampoline the guest calls (SVC bridge).
      *out = reinterpret_cast<uint64_t>(guest_arm64::BindHostFunction(rs.address));
      if (*out == 0) {
        Fail(error, lib->name + ": cannot bind host import '" + name + "'");
        return false;
      }
    } else {
      // A guest function, or any data object (shared address space).
      *out = reinterpret_cast<uint64_t>(rs.address);
    }
    return true;
  };

  switch (type) {
    case R_AARCH64_RELATIVE:
      *where = reinterpret_cast<uint64_t>(lib->load_bias) + r.r_addend;
      break;
    case R_AARCH64_JUMP_SLOT: {
      uint64_t v;
      if (!resolve_value(true, &v)) return false;
      *where = v;
      break;
    }
    case R_AARCH64_GLOB_DAT: {
      // bionic does not add the addend for GLOB_DAT (linker_relocate.cpp);
      // lld emits zero addends here, but keep the quirk for parity.
      uint64_t v;
      if (!resolve_value(false, &v)) return false;
      *where = v;
      break;
    }
    case R_AARCH64_ABS64: {
      uint64_t v;
      if (!resolve_value(false, &v)) return false;
      *where = v + r.r_addend;
      break;
    }
    case R_AARCH64_IRELATIVE: {
      // The resolver is guest code; it returns the resolved guest address.
      // It runs in EXEC mode, outside the write toggle.
#ifdef GESHER_ELF_NATIVE_ARM64
      jit_write.Exit();
      uint64_t resolved = guest_arm64::CallIfuncResolver(lib->load_bias + r.r_addend);
      jit_write.Enter();
          std::fprintf(stderr, "gesher-trace: IRELATIVE where=%p value=%llx\n",
                     static_cast<void*>(where),
                     static_cast<unsigned long long>(resolved));
      *where = resolved;
#else
      *where = guest_arm64::CallIfuncResolver(lib->load_bias + r.r_addend);
#endif
      break;
    }
    case R_AARCH64_COPY: {
      // A main executable's copy of a shared object's data symbol: copy the
      // defining object's bytes (the smaller of the two symbol sizes, as
      // the static linker sized the copy) into this object's slot.
      const Elf64_Sym* sym = &lib->symtab[sym_index];
#ifdef GESHER_ELF_NATIVE_ARM64
      jit_write.Exit();  // resolution may run an IFUNC resolver (guest code)
#endif
      ResolvedSymbol rs = ResolveForReloc(lib, sym);
#ifdef GESHER_ELF_NATIVE_ARM64
      jit_write.Enter();
#endif
      if (!rs.found) {
        if (ELF64_ST_BIND(sym->st_info) == STB_WEAK) break;
        Fail(error, lib->name + ": unresolved COPY symbol '" + (lib->strtab + sym->st_name) + "'");
        return false;
      }
      // A shim symbol has no Elf64_Sym; the copy takes the reference's size.
      size_t n = static_cast<size_t>(rs.sym != nullptr ? std::min(sym->st_size, rs.sym->st_size)
                                                       : sym->st_size);
      if (!EnsureWritable(lib, where, n)) {
        Fail(error, lib->name + ": cannot make a COPY destination writable");
        return false;
      }
#ifdef GESHER_ELF_NATIVE_ARM64
      JitWriteScope copy_write(lib, reinterpret_cast<uintptr_t>(where), n);
#endif
      std::memcpy(where, rs.address, n);
      break;
    }
    case R_AARCH64_TLS_DTPMOD64:
    case R_AARCH64_TLS_DTPOFF64: {
      // General-dynamic TLS: __tls_get_addr(module, offset) resolves the
      // pair at runtime. DTPMOD64 is the defining module's id; DTPOFF64
      // the symbol's offset within it.
      const Library* def = lib;
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        const Elf64_Sym* sym = &lib->symtab[sym_index];
        if (sym->st_shndx != SHN_UNDEF) {
          sym_value = sym->st_value;
        } else {
#ifdef GESHER_ELF_NATIVE_ARM64
          jit_write.Exit();  // resolution may run an IFUNC resolver (guest code)
#endif
          ResolvedSymbol rs = ResolveForReloc(lib, sym);
#ifdef GESHER_ELF_NATIVE_ARM64
          jit_write.Enter();
#endif
          if (!rs.found || rs.lib == nullptr || rs.sym == nullptr) {
            Fail(error, lib->name + ": unresolved TLS symbol '" + (lib->strtab + sym->st_name) + "'");
            return false;
          }
          def = rs.lib;
          sym_value = rs.sym->st_value;
        }
      }
      if (!def->tls.present || def->tls.module_id == 0) {
        Fail(error, lib->name + ": TLS relocation against a module without TLS");
        return false;
      }
      *where = type == R_AARCH64_TLS_DTPMOD64
                   ? static_cast<uint64_t>(def->tls.module_id)
                   : sym_value + r.r_addend;
      break;
    }
    case R_AARCH64_TLS_TPREL64:
    case R_AARCH64_TLSDESC: {
      // Initial-exec (TPREL: the offset from the thread pointer, TPIDR_EL0) and
      // TLSDESC (general dynamic, what -fPIC code uses on arm64): both resolve
      // to a static offset, since every guest TLS module is in the static
      // area; a TLSDESC's resolver returns its second word.
      const Library* def = lib;
      uint64_t sym_value = 0;
      if (sym_index != 0) {
        const Elf64_Sym* sym = &lib->symtab[sym_index];
        if (sym->st_shndx != SHN_UNDEF) {
          sym_value = sym->st_value;
        } else {
#ifdef GESHER_ELF_NATIVE_ARM64
          jit_write.Exit();  // resolution may run an IFUNC resolver (guest code)
#endif
          ResolvedSymbol rs = ResolveForReloc(lib, sym);
#ifdef GESHER_ELF_NATIVE_ARM64
          jit_write.Enter();
#endif
          if (!rs.found || rs.lib == nullptr || rs.sym == nullptr) {
            Fail(error, lib->name + ": unresolved TLS symbol '" + (lib->strtab + sym->st_name) + "'");
            return false;
          }
          def = rs.lib;
          sym_value = rs.sym->st_value;
        }
      }
      if (!def->tls.present || !def->tls.is_static) {
        Fail(error, lib->name + ": TLS relocation against a module without static TLS");
        return false;
      }
      uint64_t offset = static_cast<uint64_t>(def->tls.tp_offset) + sym_value + r.r_addend;
      if (type == R_AARCH64_TLSDESC) {
        where[0] = reinterpret_cast<uint64_t>(guest_arm64::TlsDescStatic());
        where[1] = offset;
      } else {
        *where = offset;
      }
      break;
    }
    default:
      Fail(error, lib->name + ": unsupported aarch64 relocation type " + std::to_string(type));
      return false;
  }
  return true;
}

bool ApplyRelr(Library* lib, std::string* error) {
  // DT_RELR: a compact encoding of R_X86_64_RELATIVE relocations.
  uint64_t* where = nullptr;
  auto writable = [&](uint64_t* w) {
    if (EnsureWritable(lib, w, sizeof(*w))) return true;
    Fail(error, lib->name + ": cannot make a relocated page writable");
    return false;
  };
  for (size_t i = 0; i < lib->relr_count; ++i) {
    Elf64_Relr entry = lib->relr[i];
    if ((entry & 1) == 0) {
      where = reinterpret_cast<uint64_t*>(lib->load_bias + entry);
      if (!writable(where)) return false;
#ifdef GESHER_ELF_NATIVE_ARM64
      // A RELR target can sit on a MAP_JIT page (data bytes sharing a
      // host page with code): the store runs under the write toggle,
      // like the RELA stores in ApplyRelaAarch64.
      JitWriteScope relr_write(lib, reinterpret_cast<uintptr_t>(where), sizeof(*where));
#endif
      *where += reinterpret_cast<uint64_t>(lib->load_bias);
      ++where;
    } else {
      // A bitmap of the next 63 words.
      uint64_t bits = entry >> 1;
      for (uint64_t* w = where; bits != 0; bits >>= 1, ++w) {
        if (bits & 1) {
          if (!writable(w)) return false;
#ifdef GESHER_ELF_NATIVE_ARM64
          JitWriteScope relr_write(lib, reinterpret_cast<uintptr_t>(w), sizeof(*w));
#endif
          *w += reinterpret_cast<uint64_t>(lib->load_bias);
        }
      }
      where += 63;
    }
  }
  return true;
}

// DT_ANDROID_RELA: "APS2", then SLEB128s: the count, the first r_offset, and
// groups (size, flags, the fields the flags say the group shares, then each
// relocation's own fields). bionic's linker/linker_reloc_iterators.h. NDK
// libraries linked with --pack-dyn-relocs=android carry all their non-PLT
// relocations here (libwaze.so: 281843; their GOT, .init_array and
// .data.rel.ro are zeros in the file until these are applied).
// Validation checks every group and encoded field without materializing its
// relocations. The application pass may only consume that same owned, validated
// snapshot; it reconstructs values once and calls the visitor in wire order.
bool PackedSegmentExtent(const Library* lib, const Elf64_Phdr& ph, uintptr_t first_vaddr,
                         size_t& start, size_t& end) {
  if (ph.p_type != PT_LOAD || ph.p_vaddr < first_vaddr) return false;
  const uint64_t offset = ph.p_vaddr - first_vaddr;
  if (offset > lib->map_size || ph.p_memsz > lib->map_size - offset) return false;
  start = offset;
  end = offset + ph.p_memsz;
  return true;
}

bool PackedProtectionReadable(const Library* lib, uint32_t flags) {
  // Writable mappings are readable on Windows. LoadProt also grants read
  // access to guest code that the translator reads as data.
  return (LoadProt(lib, flags) & (PROT_READ | PROT_WRITE)) != 0;
}

bool PackedPageReadable(const Library* lib, uintptr_t base, uintptr_t first_vaddr, size_t page) {
  if (lib->made_writable.count(base + page) != 0) return true;
  // ProtectSegments applies headers in file order, so the last owner controls
  // a copied page shared by overlapping PT_LOAD segments.
  for (uint16_t i = lib->file_phnum; i > 0; --i) {
    const Elf64_Phdr& ph = lib->file_phdr[i - 1];
    size_t start, end;
    if (PackedSegmentExtent(lib, ph, first_vaddr, start, end) &&
        PageDown(start) <= page && page < PageUp(end)) {
      return PackedProtectionReadable(lib, ph.p_flags);
    }
  }
  return false;
}

bool ReadablePackedRange(const Library* lib, const uint8_t* data, size_t size) {
  const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
  uintptr_t cursor = reinterpret_cast<uintptr_t>(data);
  if (lib->base == nullptr || lib->map_size > UINTPTR_MAX - base ||
      cursor < base || cursor - base > lib->map_size ||
      size > lib->map_size - (cursor - base) || size > UINTPTR_MAX - cursor) return false;
  const uintptr_t end = cursor + size;
  // Work relative to the reservation, including nonzero ELF virtual bases
  // whose load bias is represented by unsigned address subtraction.
  const uintptr_t first_vaddr = base - reinterpret_cast<uintptr_t>(lib->load_bias);
  while (cursor < end) {
    uintptr_t covered = cursor;
    // Keep writable mappings and declared readable byte extents as coverage
    // sources. The unassigned gaps in a reservation supply no coverage.
    for (const auto& range : lib->writable) {
      if (range.first <= cursor && cursor < range.second) covered = std::max(covered, range.second);
    }
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      size_t start, limit;
      if (PackedSegmentExtent(lib, ph, first_vaddr, start, limit) &&
          base + start <= cursor && cursor < base + limit && PackedProtectionReadable(lib, ph.p_flags)) {
        covered = std::max(covered, base + limit);
      }
    }
    // A reservation alone does not make gaps between file views readable.
    if (covered == cursor) return false;
    if (lib->overlapping_load_pages) {
      const size_t page = PageDown(cursor - base);
      if (!PackedPageReadable(lib, base, first_vaddr, page)) return false;
      const size_t page_remaining = kPageSize - (cursor - base - page);
      covered = cursor + std::min<uintptr_t>(covered - cursor, page_remaining);
    }
    cursor = std::min(covered, end);
  }
  return true;
}

template <bool ValidateOnly, typename Visit>
bool DecodeAndroidRela(const uint8_t* p, size_t size, Visit&& visit, std::string* error) {
  if (size < 4 || std::memcmp(p, "APS2", 4) != 0) {
    Fail(error, "DT_ANDROID_RELA is not APS2-packed");
    return false;
  }
  const uint8_t* end = p + size;
  p += 4;
  bool ok = true;
  auto sleb = [&]() -> uint64_t {
    uint64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    do {
      if constexpr (ValidateOnly) {
        if (p >= end) {
          ok = false;
          return 0;
        }
      }
      byte = *p++;
      if (shift < 64) value |= static_cast<uint64_t>(byte & 0x7f) << shift;
      shift += 7;
    } while (byte & 0x80);
    if (shift < 64 && (byte & 0x40)) value |= ~uint64_t{0} << shift;
    return value;
  };
  constexpr uint64_t kGroupedByInfo = 1, kGroupedByOffsetDelta = 2, kGroupedByAddend = 4,
                     kGroupHasAddend = 8;
  const uint64_t count = sleb();
  Elf64_Rela r{};
  r.r_offset = sleb();
  uint64_t decoded = 0;
  while (ok && decoded < count) {
    const uint64_t group_size = sleb();
    const uint64_t flags = sleb();
    if (!ok || group_size == 0 || group_size > count - decoded) {
      ok = false;
      break;
    }
    const uint64_t delta = (flags & kGroupedByOffsetDelta) ? sleb() : 0;
    if (flags & kGroupedByInfo) r.r_info = sleb();
    if ((flags & kGroupHasAddend) && (flags & kGroupedByAddend)) {
      r.r_addend = static_cast<int64_t>(static_cast<uint64_t>(r.r_addend) + sleb());
    } else if (!(flags & kGroupHasAddend)) {
      r.r_addend = 0;
    }
    if constexpr (ValidateOnly) {
      // Each member has the same number of ungrouped SLEB128 fields. Only
      // their terminating bytes matter to validation: no offsets or addends
      // need to be decoded twice. Fully grouped members have no encoded
      // fields, so even a large group is validated in constant work.
      const uint64_t fields = !(flags & kGroupedByOffsetDelta) +
                              !(flags & kGroupedByInfo) +
                              ((flags & kGroupHasAddend) && !(flags & kGroupedByAddend));
      if (fields != 0) {
        if (group_size > static_cast<uint64_t>(end - p) / fields) {
          ok = false;
          break;
        }
        uint64_t left = group_size * fields;
        while (left != 0 && p < end) left -= (*p++ & 0x80) == 0;
        if (left != 0) {
          ok = false;
          break;
        }
      }
      decoded += group_size;
      continue;
    }
    for (uint64_t i = 0; ok && i < group_size; ++i) {
      r.r_offset += (flags & kGroupedByOffsetDelta) ? delta : sleb();
      if (!(flags & kGroupedByInfo)) r.r_info = sleb();
      if ((flags & kGroupHasAddend) && !(flags & kGroupedByAddend)) {
        r.r_addend = static_cast<int64_t>(static_cast<uint64_t>(r.r_addend) + sleb());
      }
      if (ok && !visit(r)) return false;
    }
    decoded += group_size;
  }
  if (!ok) {
    Fail(error, "malformed DT_ANDROID_RELA (APS2) relocations");
    return false;
  }
  return true;
}

bool RelocateObject(Library* lib, std::string* error, bool second_pass);

// The definition ResolveForReloc would pick for `reference`, found
// without resolving: SymbolAddress runs an IFUNC resolver, so deciding
// deferral must never call it. The search mirrors ResolveForReloc's
// order exactly (local/non-default-visibility definition, symbolic
// self, relocation globals, pending globals, self, dependencies, the
// loaded set, the load scope); the shim fallback defines no guest
// IFUNC and never defers.
struct RelocDefinition {
  const Library* lib = nullptr;
  const Elf64_Sym* sym = nullptr;
};

RelocDefinition FindDefinitionForReloc(Library* lib, const Elf64_Sym* reference) {
  if (reference->st_shndx != SHN_UNDEF &&
      (ELF64_ST_BIND(reference->st_info) == STB_LOCAL ||
       ELF64_ST_VISIBILITY(reference->st_other) != STV_DEFAULT)) {
    return {lib, reference};
  }
  const char* name = lib->strtab + reference->st_name;
  const uint32_t gh = GnuHash(name), sh = SysvHash(name);
  auto lookup = [&](Library* candidate) -> RelocDefinition {
    if (candidate->is_closed || candidate->is_closing ||
        candidate->is_aarch64 != lib->is_aarch64) return {};
    const Elf64_Sym* symbol = FindDefinedSymbol(candidate, name, gh, sh);
    if (symbol == nullptr || ELF64_ST_BIND(symbol->st_info) == STB_LOCAL) return {};
    return {candidate, symbol};
  };
  if (lib->symbolic_lookup) {
    if (auto self = lookup(lib); self.sym != nullptr) return self;
  }
  for (Library* candidate : RelocationGlobals()) {
    if (auto result = lookup(candidate); result.sym != nullptr) return result;
  }
  if (lib->pending_globals != nullptr) {
    for (Library* candidate : *lib->pending_globals) {
      if (auto result = lookup(candidate); result.sym != nullptr) return result;
    }
  }
  if (auto self = lookup(lib); self.sym != nullptr) return self;
  for (Library* dependency : lib->dependencies) {
    if (auto result = lookup(dependency); result.sym != nullptr) return result;
  }
  for (Library* candidate : Loaded()) {
    if (auto result = lookup(candidate); result.sym != nullptr) return result;
  }
  if (lib->load_scope != nullptr) {
    for (Library* candidate : *lib->load_scope) {
      if (auto result = lookup(candidate); result.sym != nullptr) return result;
    }
  }
  return {};
}

// A relocation belongs to the second pass when applying it can run an
// IFUNC resolver: IRELATIVE relocations call the resolver at
// load_bias + addend in this object, and symbol resolution calls the
// resolver of the STT_GNU_IFUNC definition it picks. The hazard is
// the TLS a resolver reads, not the module it lives in: a resolver in
// an already-loaded module can read this graph's TLS (through a
// TLSDESC or __tls_get_addr) and retry on the unprepared zero read,
// so every IFUNC definition defers, published or not. Resolvers may
// read TLS, so they must run only after that TLS is prepared from
// the relocated init image. LinkPrepare prepares every module's TLS
// before LinkFinish runs any second pass, so a deferred resolver
// always sees prepared TLS — including across dependency cycles,
// where the old single pass could run a cyclic dependency's resolver
// before its TLS existed. The check is type-agnostic and sits in the
// shared apply step, so TLSDESC, TLS_DTPMOD64, TLS_DTPOFF64,
// JUMP_SLOT, GLOB_DAT, ABS64 and COPY defer whenever their
// resolution picks an IFUNC, across the RELA loop, the packed APS2
// stream and jmprel alike. RELATIVE and RELR run no guest code and
// stay in the first pass. The deferred set is identical in both
// passes: the decision depends only on the definition the search
// picks, and nothing in either pass changes that search.
bool DeferToSecondPass(Library* lib, const Elf64_Rela& r) {
  const uint32_t type = ELF64_R_TYPE(r.r_info);
  if (type == (lib->is_aarch64 ? R_AARCH64_IRELATIVE : R_X86_64_IRELATIVE))
    return true;
  const uint32_t sym_index = ELF64_R_SYM(r.r_info);
  if (sym_index == 0 || lib->symtab == nullptr) return false;
  const RelocDefinition definition =
      FindDefinitionForReloc(lib, &lib->symtab[sym_index]);
  return definition.sym != nullptr &&
         ELF64_ST_TYPE(definition.sym->st_info) == STT_GNU_IFUNC;
}

// Watches relocation writes into this object's TLS segment
// [tls_vaddr, tls_vaddr + total_size) in both passes.
//
// Second pass: fails the load on any write into the TLS segment.
// A .tdata write cannot be served: deferred resolvers run during
// the second pass, before any refresh could copy the write into
// the prepared thread block, so a resolver ordered after the
// write would read the stale prepare-time value — and ordering
// writes before reads is undecidable in general, since writes
// depend on resolver results. A .tbss write (or one straddling
// the init image's end) would be silently lost: preparation and
// publication propagate only the init image. Failing loudly beats
// both outcomes; no module in the current train writes TLS from a
// deferred relocation.
//
// First pass: writes into the init image need no record —
// LinkPrepare prepares TLS from the image after the first pass, so
// they are copied with it. But a first-pass write into this
// module's TLS after its TLS was prepared would leave a stale
// cached block that preparation will not re-copy. With every IFUNC
// deferred the first pass runs no guest code and this module is
// unprepared throughout its own first pass, so the guard cannot
// fire today; it exists so a future deferral regression (a
// relocation type bypassing the shared apply step) fails the load
// instead of silently serving stale TLS.
bool NoteTlsWrite(Library* lib, const Elf64_Rela& r, bool second_pass,
                  std::string* error) {
  if (!lib->tls.present || lib->tls_mapped_init_image == nullptr) {
    return true;
  }
  const uint8_t* target = lib->load_bias + r.r_offset;
  if (target < lib->tls_mapped_init_image ||
      target >= lib->tls_mapped_init_image + lib->tls.total_size) {
    return true;
  }
  const uint32_t type = ELF64_R_TYPE(r.r_info);
  size_t size = 8;  // ABS64/GLOB_DAT/JUMP_SLOT/IRELATIVE/64 all write 8
  if (type == (lib->is_aarch64 ? R_AARCH64_COPY : R_X86_64_COPY)) {
    const uint32_t sym_index = ELF64_R_SYM(r.r_info);
    if (sym_index != 0 && lib->symtab != nullptr) {
      const RelocDefinition definition =
          FindDefinitionForReloc(lib, &lib->symtab[sym_index]);
      if (definition.sym != nullptr) size = definition.sym->st_size;
    }
  }
  const size_t offset = static_cast<size_t>(target - lib->tls_mapped_init_image);
  if (!second_pass) {
    if (lib->tls_prepared) {
      Fail(error, lib->name +
                      ": first-pass relocation writes TLS after preparation "
                      "(deferral regression)");
      return false;
    }
    return true;
  }
  if (offset + size > lib->tls.init_size) {
    Fail(error, lib->name +
                    ": second-pass relocation writes TLS outside the init "
                    "image (.tbss); the write would be lost");
    return false;
  }
  // A deferred resolver runs during the second pass and reads the
  // prepare-time copy of the init image, so it can never see a
  // second-pass .tdata write; ordering writes before reads is
  // undecidable in general (writes depend on resolver results).
  // Fail loudly instead of serving the stale prepare-time value.
  Fail(error, lib->name +
                  ": deferred relocation targets .tdata; a resolver "
                  "would read the stale prepare-time value");
  return false;
}

// The unresolved-import notes of one object's relocation go out in one write:
// a write to the log can take tens of milliseconds (a process's stderr is a
// file shared by the app's processes), and libxul.so has some forty.
bool Relocate(Library* lib, std::string* error, bool second_pass) {
  const bool ok = RelocateObject(lib, error, second_pass);
#ifdef GESHER_ELF_NATIVE_ARM64
  // Relocations write into the mapped image, executable segments
  // included (text relocations write into .text); on Apple Silicon
  // the instruction cache is not coherent with those writes, so
  // invalidate it over each executable segment's file bytes, plus
  // the stub island, before Link runs any guest code (IRELATIVE
  // resolvers, constructors). Per segment, never the whole span:
  // ProtectGaps leaves gap pages PROT_NONE, and cache maintenance
  // on them can fault at EL0.
  if (ok) {
    for (uint16_t i = 0; i < lib->file_phnum; ++i) {
      const Elf64_Phdr& ph = lib->file_phdr[i];
      if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X) || ph.p_filesz == 0) continue;
      FlushInstructionCache(lib->load_bias + ph.p_vaddr,
                            static_cast<size_t>(ph.p_filesz));
    }
    if (lib->island_size > 0)
      FlushInstructionCache(lib->base + lib->island_offset, lib->island_size);
  }
#endif
  if (!lib->load_notes.empty()) {
    std::fwrite(lib->load_notes.data(), 1, lib->load_notes.size(), stderr);
    std::fflush(stderr);
    std::string().swap(lib->load_notes);
  }
  return ok;
}

// Takes the APS2 snapshot both relocation passes decode, with the
// original validate-before-apply semantics. A regular RELA, packed
// relocation or IFUNC may overwrite mapped APS2 metadata, and a
// resolver may reenter this loader, so the snapshot is taken once,
// before the first pass writes anything, and shared by both passes.
// Own only its compact bytes for this load; do not retain an expanded
// 24-byte record for every relocation.
bool SnapshotPackedRela(Library* lib, std::string* error) {
  std::vector<uint8_t>& packed = lib->packed_rela_snapshot;
  packed.clear();
  if (lib->android_rela != nullptr) {
    // Preserve the old header-only rejection: an invalid signature must not
    // make us copy or inspect the rest of the claimed section.
    if (lib->android_rela_size < 4) {
      Fail(error, "DT_ANDROID_RELA is not APS2-packed");
      return false;
    }
    if (!ReadablePackedRange(lib, lib->android_rela, 4)) {
      Fail(error, "DT_ANDROID_RELA header is outside readable load segments");
      return false;
    }
    if (std::memcmp(lib->android_rela, "APS2", 4) != 0) {
      Fail(error, "DT_ANDROID_RELA is not APS2-packed");
      return false;
    }
    if (!ReadablePackedRange(lib, lib->android_rela, lib->android_rela_size)) {
      Fail(error, "DT_ANDROID_RELA is outside readable load segments");
      return false;
    }
    packed.assign(lib->android_rela, lib->android_rela + lib->android_rela_size);
    if (!DecodeAndroidRela<true>(packed.data(), packed.size(),
                                [](const Elf64_Rela&) { return true; }, error)) return false;
  }
  return true;
}

bool RelocateObject(Library* lib, std::string* error, bool second_pass) {
  // DT_RELR is arch-neutral (load-bias add) and runs no guest code:
  // first pass only. Running it again in the second pass would add
  // the load bias twice.
  if (!second_pass && lib->relr && !ApplyRelr(lib, error)) return false;
  const std::vector<uint8_t>& packed = lib->packed_rela_snapshot;
  // The pass filter sits in the apply step of every source (RELA loop,
  // packed stream, jmprel): the packed decode itself is never skipped,
  // because its offset deltas chain across entries. Each pass starts a
  // fresh decode of the shared snapshot.
  auto apply_aarch64 = [&](const Elf64_Rela& r) {
    if (DeferToSecondPass(lib, r) != second_pass) return true;
    if (!NoteTlsWrite(lib, r, second_pass, error)) return false;
    return ApplyRelaAarch64(lib, r, error);
  };
  auto apply_x86 = [&](const Elf64_Rela& r) {
    if (DeferToSecondPass(lib, r) != second_pass) return true;
    if (!NoteTlsWrite(lib, r, second_pass, error)) return false;
    return ApplyRela(lib, r, error);
  };
  if (lib->is_aarch64) {
    for (size_t i = 0; i < lib->rela_count; ++i) {
      if (!apply_aarch64(lib->rela[i])) return false;
    }
    if (!packed.empty() &&
        !DecodeAndroidRela<false>(packed.data(), packed.size(), apply_aarch64,
                                 error)) return false;
    for (size_t i = 0; i < lib->jmprel_count; ++i) {
      if (!apply_aarch64(lib->jmprel[i])) return false;
    }
    return true;
  }
  for (size_t i = 0; i < lib->rela_count; ++i) {
    if (!apply_x86(lib->rela[i])) return false;
  }
  if (!packed.empty() &&
      !DecodeAndroidRela<false>(packed.data(), packed.size(), apply_x86,
                               error)) return false;
  for (size_t i = 0; i < lib->jmprel_count; ++i) {
    if (!apply_x86(lib->jmprel[i])) return false;
  }
  return true;
}

// What init functions get (SetInitArguments): bionic's linker calls them as
// (argc, argv, envp). Under g_mutex for writes; read when running init.
int g_init_argc = 0;
char** g_init_argv = nullptr;
char** g_init_envp = nullptr;

using InitFn = void (SYSV*)(int, char**, char**);

void CallInit(void (SYSV* f)()) {
  if (f == nullptr || f == reinterpret_cast<void (SYSV*)()>(-1)) return;
  LoaderMutex::AppCode app(g_mutex);
  reinterpret_cast<InitFn>(f)(g_init_argc, g_init_argv, g_init_envp);
}

void RunInit(Library* lib) {
  if (lib->init_done) return;
  lib->init_done = true;
  if (lib->is_aarch64) {
    // Init functions are guest code: run them through the translator with the
    // same (argc, argv, envp) arguments.
    uint64_t args[3] = {static_cast<uint64_t>(g_init_argc), reinterpret_cast<uint64_t>(g_init_argv),
                        reinterpret_cast<uint64_t>(g_init_envp)};
    auto guest_init = [&](void (SYSV* f)()) {
      if (f == nullptr || f == reinterpret_cast<void (SYSV*)()>(-1)) return;
      LoaderMutex::AppCode app(g_mutex);
      guest_arm64::Call(reinterpret_cast<void*>(f), args, 3);
    };
    for (size_t i = 0; i < lib->preinit_array_count; ++i) guest_init(lib->preinit_array[i]);
    for (Library* dep : lib->dependencies) RunInit(dep);
    guest_init(lib->init_func);
    for (size_t i = 0; i < lib->init_array_count; ++i) guest_init(lib->init_array[i]);
    lib->init_order = ++g_init_order;
    return;
  }
  // An executable's DT_PREINIT_ARRAY runs before its other initializers.
  for (size_t i = 0; i < lib->preinit_array_count; ++i) CallInit(lib->preinit_array[i]);
  for (Library* dep : lib->dependencies) RunInit(dep);
  if (lib->init_func) CallInit(lib->init_func);
  for (size_t i = 0; i < lib->init_array_count; ++i) CallInit(lib->init_array[i]);
  lib->init_order = ++g_init_order;
}

// The caller owns a reference before a constructor may re-enter the loader.
Library* OpenReferenceLocked(Library* lib, bool keep_resident) {
  if (lib == nullptr || lib->is_closing) return nullptr;
  ++lib->open_references;
  lib->keep_resident |= keep_resident;
  RunInit(lib);
  return lib;
}

void ReleaseUnresolvedImports(Library* lib) {
  for (void* stub : lib->unresolved_functions) {
    if (lib->is_aarch64) guest_arm64::UnbindHostFunction(stub);
  }
  for (uint8_t* page : lib->unresolved_pages) FreeStubPage(page, StubPageSize());
  if (lib->unresolved_data != nullptr) {
    {
      std::lock_guard<std::mutex> lock(g_data_mutex);
      g_data_owners.erase(std::remove(g_data_owners.begin(), g_data_owners.end(), lib),
                          g_data_owners.end());
    }
    FreeRegion(lib->unresolved_data, kDataRegionSize);
  }
}

// A pending image has never been returned to application code. Withdraw every
// consumer of its storage before unmapping it; committed libraries retain their
// existing process lifetime (successful dlclose/unload is a separate concern).
void DiscardLibrary(Library* lib) {
  if (lib == nullptr) return;
  if (lib->guest_code_registered) guest_arm64::RemoveCode(lib->base, lib->map_size);
  if (lib->tls.present) {
#ifdef GESHER_ELF_NATIVE_ARM64
    if (lib->tls.module_id != 0) TlsRollbackModule(&lib->tls);
#else
    if (lib->is_aarch64) {
      if (lib->tls.is_static) gesher::arm64::TlsRollback(lib->tls.tp_offset, lib->tls.total_size);
    } else if (lib->tls.module_id != 0) {
      TlsRollbackModule(&lib->tls);
    }
#endif
  }
  lib->rewrite_registration.reset();
  ReleaseUnresolvedImports(lib);
  if (lib->mapped_by_caller) {
    // The caller's reservation (android_dlopen_ext): what was mapped over it
    // becomes PROT_NONE again and stays the caller's.
    GiveBackCallerRanges(lib);
  } else if (lib->base != nullptr) {
    munmap(lib->base, lib->map_size);
  }
  delete lib;
}

using PendingLibrary = std::unique_ptr<Library, decltype(&DiscardLibrary)>;

// Nested IFUNC loads may load independent objects. A request for a still-pending
// outer object gets a diagnostic instead of an incomplete public handle. This
// is not a claim of Android's exact error behavior: the pinned Bionic path
// reaches an unread ElfReader precondition. See docs/native-load-transactions.md.
thread_local std::vector<const std::vector<Library*>*> g_pending_scopes;

bool IsPending(const std::string& name, const std::optional<ImageIdentity>& id) {
  for (const auto* scope : g_pending_scopes) {
    if (id) {
      if (FindFile(*scope, *id)) return true;
      continue;
    }
    for (Library* lib : *scope) {
      if (lib->name == name || lib->soname == name) return true;
    }
  }
  return false;
}

bool ExpandRunpathDirectory(std::string& directory, std::string_view origin) {
  const std::pair<std::string_view, std::string_view> tokens[] = {
      {"${ORIGIN}", origin}, {"$ORIGIN", origin}, {"${LIB}", "lib64"}, {"$LIB", "lib64"}};
  for (size_t pos = 0; (pos = directory.find('$', pos)) != std::string::npos;) {
    const auto suffix = std::string_view(directory).substr(pos);
    const auto* token = std::find_if(std::begin(tokens), std::end(tokens),
                                    [&](const auto& item) { return suffix.starts_with(item.first); });
    if (token == std::end(tokens)) {
      ++pos;
      continue;
    }
    if (token->second.empty()) return false;
    auto replacement = token->second;
    // "$ORIGIN/foo" at the filesystem root is "/foo". A double leading
    // slash would request UNC on Windows.
    if (replacement.ends_with('/') && suffix.substr(token->first.size()).starts_with('/')) {
      replacement.remove_suffix(1);
    }
    directory.replace(pos, token->first.size(), replacement);
    pos += replacement.size();
  }
  return true;
}

// Expand after splitting so a drive colon in the Windows location of the
// object remains in its path. Both supported guest ABIs use lib64.
std::vector<std::string> RunpathDirectories(std::string_view runpath, std::string_view origin) {
  std::vector<std::string> result;
  while (!runpath.empty()) {
    const size_t separator = runpath.find(':');
    std::string directory(runpath.substr(0, separator));
    if (!directory.empty() && ExpandRunpathDirectory(directory, origin)) {
      result.push_back(std::move(directory));
    }
    if (separator == std::string_view::npos) break;
    runpath.remove_prefix(separator + 1);
  }
  return result;
}

std::string FindDependencyPath(const std::string& name, const LoadOptions& options,
                               const std::vector<std::string>& runpaths) {
  for (const auto* paths : {&options.environment_search_paths, &runpaths, &options.search_paths}) {
    for (const auto& directory : *paths) {
      std::string candidate = directory + (directory.ends_with('/') ? "" : "/") + name;
      struct stat st {};
      if (stat(candidate.c_str(), &st) == 0) return candidate;
    }
  }
  return {};
}

class LoadTransaction {
 public:
  LoadTransaction() { g_pending_scopes.push_back(&scope_); }
  ~LoadTransaction() {
    // Registrations are withdrawn while their FileImages and other graph nodes
    // still exist. No finalizers run for objects whose constructors never ran.
    for (auto it = nodes_.rbegin(); it != nodes_.rend(); ++it) (*it)->library.reset();
    g_pending_scopes.pop_back();
    CollectClosedGroups();
  }

  // `path`: the root's file (null for an object loaded from memory).
  Library* Load(const char* name, const char* path, const FileImage* file,
                const uint8_t* data, size_t size,
                const LoadOptions& options, std::string* error) {
    Library* root = Stage(name, path, file, data, size, options, error, nullptr);
    if (root == nullptr) return nullptr;
    for (const auto& node : nodes_) {
      if (!Prepare(*node, error)) return nullptr;
    }
    CollectPendingGlobals(root);
#ifdef GESHER_ELF_NATIVE_ARM64
    // Before Link: IFUNC resolvers run during Link and may themselves execute
    // mrs/msr tpidr_el0 (XNU owns that register, so unrewritten sites read garbage).
    for (const auto& node : nodes_) {
      if (!RewriteThreadPointerAccess(node->library.get(), error)) return nullptr;
    }
#endif
    // Two link phases: prepare every module (first relocation pass,
    // then its TLS image), then finish every module (second pass).
    // Preparing the whole graph first is what lets a deferred IFUNC
    // resolver run only after its own module's TLS exists, even when
    // the resolver's module sits across a dependency cycle.
    for (const auto& node : nodes_) {
      if (!LinkPrepare(node->library.get(), error)) return nullptr;
    }
    // Build this thread's TLS arena now, while failure is still a clean
    // load error. Every module is prepared, so the arena copies the same
    // prepared images the lazy path would copy at a resolver's first TP
    // read; the only change is the failure mode. Without this, an arena
    // build failure (e.g. mmap OOM) surfaces inside an IFUNC resolver as
    // a fault at TP=0+offset instead of failing the load here.
    if (!SetupThreadTls()) {
      if (error) *error = "TLS arena setup failed before IFUNC resolution";
      return nullptr;
    }
    // Finish in reverse staging order: Stage pushes a module before
    // staging its dependencies, so later nodes are deeper in the
    // dependency graph. Finishing dependencies first matches the old
    // single-pass Link recursion and keeps a resolver from calling a
    // dependency's not-yet-finished IFUNC through an unresolved GOT
    // entry.
    for (auto it = nodes_.rbegin(); it != nodes_.rend(); ++it) {
      if (!LinkFinish((*it)->library.get(), error)) return nullptr;
    }
    for (const auto& node : nodes_) {
      Library* lib = node->library.get();
      if (!ProtectSegments(lib, node->data, error)) return nullptr;
#ifndef GESHER_ELF_NATIVE_ARM64
      if (!lib->is_aarch64 && lib->fs.self_unpacking &&
          !DeferUnpackedCode(lib->name.c_str(), node->data, lib->load_bias, error)) return nullptr;
#endif
    }
    // Reserve before publication: there is no remaining recoverable operation
    // after TLS images become available to existing/new threads.
    Loaded().reserve(Loaded().size() + nodes_.size());
    auto& global_group = RelocationGlobals();
    global_group.reserve(global_group.size() + pending_globals_.size());
    for (const auto& node : nodes_) {
      Library* lib = node->library.get();
      if (lib->tls.present) {
#ifdef GESHER_ELF_NATIVE_ARM64
        TlsPublishModule(&lib->tls);
#else
        if (lib->is_aarch64) {
          if (lib->tls.is_static) {
            gesher::arm64::TlsPublish(lib->tls.tp_offset, lib->tls.init_image,
                                     lib->tls.init_size, lib->tls.total_size);
          }
          lib->tls.ready = true;
        } else {
          TlsPublishModule(&lib->tls);
        }
#endif
      }
      lib->load_group_root = root;
      lib->load_scope = nullptr;
      lib->pending_globals = nullptr;
      lib->writable = {};
      lib->made_writable.clear();
      lib->file_phdr = nullptr;
      lib->file_phnum = 0;
      Loaded().push_back(lib);
      ++g_load_count;
      // An object in a caller's reservation is one munmap and MAP_FIXED look
      // for before its constructors run: a fork from another thread while
      // they run (LoaderMutex::AppCode) copies the complete tables.
      if (lib->mapped_by_caller) {
        std::lock_guard<std::mutex> lock(g_reserved_mutex);
        g_reserved_objects.push_back(lib);
        ++g_reserved_count;
      }
    }
    global_group.insert(global_group.end(), pending_globals_.begin(), pending_globals_.end());
    // The graph is complete before a constructor can re-enter the loader.
    for (const auto& node : nodes_) node->library.release();
    return OpenReferenceLocked(root, options.main_executable || options.keep_resident);
  }

 private:
  enum class State { kMapped, kPrepared, kLinking, kTlsReady, kLinked };
  struct Node {
    PendingLibrary library{nullptr, DiscardLibrary};
    std::unique_ptr<FileImage> image;
    const uint8_t* data = nullptr;
    size_t size = 0;
    LoadOptions options;
    State state = State::kMapped;
  };
  std::vector<std::unique_ptr<Node>> nodes_;
  std::vector<Library*> scope_;
  std::vector<Library*> pending_globals_;

  void CollectPendingGlobals(Library* root) {
    if (std::none_of(scope_.begin(), scope_.end(),
                     [](const Library* lib) { return lib->relocation_global; })) return;
    std::vector<Library*> pending{root};
    std::set<Library*> seen{root};
    for (size_t i = 0; i < pending.size(); ++i) {
      Library* library = pending[i];
      if (library->relocation_global) pending_globals_.push_back(library);
      for (Library* dependency : library->dependencies) {
        if (dependency->load_scope == &scope_ && seen.insert(dependency).second) {
          pending.push_back(dependency);
        }
      }
    }
  }

  // `file`: the object's file, or a range of one (file->offset: where `data`
  // starts in it, LoadFileRange); null for an object loaded from memory.
  Library* Stage(const char* name, const char* path, const FileImage* file,
                 const uint8_t* data, size_t size,
                 const LoadOptions& options, std::string* error,
                 std::unique_ptr<FileImage> image) {
    const auto id = file ? file->id : std::nullopt;
    if (IsPending(name, id)) {
      Fail(error, std::string(name) + ": recursive load while relocation is unfinished");
      return nullptr;
    }
    if (size < sizeof(Elf64_Ehdr)) {
      Fail(error, std::string(name) + ": too small to be ELF");
      return nullptr;
    }
    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
    if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 || ehdr->e_ident[EI_DATA] != ELFDATA2LSB ||
        (ehdr->e_machine != EM_X86_64 && ehdr->e_machine != EM_AARCH64) ||
        ehdr->e_type != ET_DYN) {
      Fail(error, std::string(name) + ": not an ELF64 little-endian x86-64 or aarch64 shared object");
      return nullptr;
    }
    bool aarch64 = ehdr->e_machine == EM_AARCH64;
#ifdef GESHER_ELF_NATIVE_ARM64
    if (!aarch64) {
      Fail(error, std::string(name) + ": x86-64 objects are not supported on macOS");
      return nullptr;
    }
#endif
    if (aarch64 && !guest_arm64::EnsureLoaded()) {
      Fail(error, std::string(name) + ": arm64 translator is not available");
      return nullptr;
    }
    auto node = std::make_unique<Node>();
    node->library.reset(new Library());
    Library* lib = node->library.get();
    lib->name = name;
    lib->path = path != nullptr ? AbsolutePath(path) : std::string(name);
    lib->file_id = id;
    lib->is_aarch64 = aarch64;
    // A file without a path of its own: a range of one (LoadFileRange).
    lib->from_file_range = path == nullptr && file != nullptr;
    lib->stub_unresolved = options.stub_unresolved_functions;
    lib->load_scope = &scope_;
    lib->pending_globals = &pending_globals_;
    lib->relocation_global = options.main_executable;
    node->data = data;
    node->size = size;
    node->options = options;
    node->image = std::move(image);
    if (!MapSegments(lib, data, size, file ? file->fd : -1, file ? file->offset : 0,
                     options, error)) return nullptr;
    std::string_view runpath;
    if (!ParseDynamic(lib, data, options.main_executable, &runpath, error)) return nullptr;
    std::string_view origin;
    if (path != nullptr) {
      const size_t slash = lib->path.find_last_of("/\\");
      if (slash != std::string::npos) origin = std::string_view(lib->path).substr(0, slash == 0 ? 1 : slash);
    }
    const auto runpaths = RunpathDirectories(runpath, origin);
    TraceMapping(*lib);
    nodes_.push_back(std::move(node));
    scope_.push_back(lib);
    // Discover every dependency before allocating TLS, rewriting code or
    // running any resolver. A cycle finds its already-mapped private node.
    for (const std::string& soname : lib->needed) {
      const bool by_name = soname.find_first_of("/\\") == std::string::npos;
      Library* dep = by_name ? FindSoname(Loaded(), soname) : nullptr;
      if (dep == nullptr && by_name) dep = FindSoname(scope_, soname);
      if (dep == nullptr) {
        const std::string found = by_name ? FindDependencyPath(soname, options, runpaths) : soname;
        if (found.empty()) {
          if (options.allow_shimmed_needed) continue;
          Fail(error, lib->name + ": cannot find needed library " + soname);
          return nullptr;
        }
        auto child_image = std::make_unique<FileImage>();
        if (!OpenImage(found.c_str(), child_image.get(), error)) return nullptr;
        if (child_image->id) {
          dep = FindFile(scope_, *child_image->id);
          if (dep == nullptr) dep = FindFile(Loaded(), *child_image->id);
        }
        if (dep != nullptr) {
          if (dep->is_closing) {
            Fail(error, lib->name + ": dependency is being unloaded: " + soname);
            return nullptr;
          }
          lib->dependencies.push_back(dep);
          continue;
        }
        if (!MapImage(found.c_str(), child_image.get(), error)) return nullptr;
        FileImage* source = child_image.get();
        LoadOptions child_options = options;
        child_options.main_executable = false;
        // The caller's reservation is the named object's alone
        // (ANDROID_DLEXT_RESERVED_ADDRESS_RECURSIVE is not supported).
        child_options.use_reserved = false;
        child_options.reserved_addr = nullptr;
        child_options.reserved_size = 0;
        child_options.reserved_hint = false;
        dep = Stage(soname.c_str(), found.c_str(), source, source->data, source->size,
                    child_options, error, std::move(child_image));
        if (dep == nullptr) return nullptr;
      }
      if (dep->is_closing) {
        Fail(error, lib->name + ": dependency is being unloaded: " + soname);
        return nullptr;
      }
      lib->dependencies.push_back(dep);
    }
    return lib;
  }

  bool Prepare(Node& node, std::string* error) {
    Library* lib = node.library.get();
    size_t executable_tls_size = 0;
    if (lib->tls.present) {
#ifdef GESHER_ELF_NATIVE_ARM64
      bool executable = node.options.main_executable && lib->has_interp;
      if ((executable && lib->text_relocations) || !TlsAssignModule(&lib->tls, executable)) {
        Fail(error, lib->name + ": incompatible TLS layout or text relocations");
        return false;
      }
      if (executable) executable_tls_size = static_cast<size_t>(-lib->tls.tp_offset);
#else
      if (lib->is_aarch64) {
        lib->tls.tp_offset = gesher::arm64::TlsRegister(lib->tls.total_size, lib->tls.align);
        lib->tls.is_static = lib->tls.tp_offset != gesher::arm64::kTlsRegisterFailed;
        if (!lib->tls.is_static) {
          Fail(error, lib->name + ": cannot reserve static ARM64 TLS");
          return false;
        }
      } else {
        bool executable = node.options.main_executable && lib->has_interp;
        if ((executable && lib->text_relocations) || !TlsAssignModule(&lib->tls, executable)) {
          Fail(error, lib->name + ": incompatible TLS layout or text relocations");
          return false;
        }
        if (executable) executable_tls_size = static_cast<size_t>(-lib->tls.tp_offset);
      }
#endif
    }
#ifdef GESHER_ELF_NATIVE_ARM64
    (void)executable_tls_size;  // only the %fs rewrite consumes it
#endif
    if (lib->is_aarch64) {
      lib->guest_code_registered = true;
      RegisterGuestCode(lib, node.data);
#ifndef GESHER_ELF_NATIVE_ARM64
    } else if (!RewriteFsAccesses(lib->name.c_str(), node.data,
                                  node.size, lib->load_bias,
                                  lib->base, lib->map_size, &lib->fs, error,
                                  executable_tls_size, &lib->rewrite_registration)) {
      return false;
#endif
    }
    node.state = State::kPrepared;
    return true;
  }

  // First link phase: dependencies first, the first relocation pass
  // (every relocation that cannot run an IFUNC resolver), then this
  // module's TLS image is prepared
  // from the relocated init image. The second pass runs in LinkFinish,
  // after every module in the graph is prepared.
  bool LinkPrepare(Library* lib, std::string* error) {
    Node* node = nullptr;
    for (const auto& candidate : nodes_) {
      if (candidate->library.get() == lib) { node = candidate.get(); break; }
    }
    if (node == nullptr || node->state == State::kLinked ||
        node->state == State::kTlsReady || node->state == State::kLinking)
      return true;  // a committed dependency or an edge closing a cycle
    node->state = State::kLinking;
    for (Library* dep : lib->dependencies) if (!LinkPrepare(dep, error)) return false;
    if (!SnapshotPackedRela(lib, error)) return false;
    lib->tls_mapped_init_image =
        static_cast<const uint8_t*>(lib->tls.init_image);
    if (!Relocate(lib, error, false)) return false;
    if (lib->tls.present && lib->mapped_by_caller && lib->tls.init_size != 0) {
      // The caller may unmap its reservation while the library is loaded
      // (ForgetReservedMappings); its TLS module, which stays registered,
      // must not initialize new threads from those pages. A loader-owned
      // copy of the relocated image, aligned as the image is.
      const size_t align = lib->tls.align > 1 ? lib->tls.align : 1;
      lib->tls_image_copy.reset(new (std::nothrow) uint8_t[lib->tls.init_size + align]);
      if (lib->tls_image_copy == nullptr) {
        Fail(error, lib->name + ": cannot copy its TLS initialization image");
        return false;
      }
      auto at = reinterpret_cast<uintptr_t>(lib->tls_image_copy.get());
      at = (at + align - 1) & ~(uintptr_t{align} - 1);
      std::memcpy(reinterpret_cast<void*>(at), lib->tls.init_image, lib->tls.init_size);
      lib->tls.init_image = reinterpret_cast<const void*>(at);
    }
    if (lib->tls.present) {
#ifdef GESHER_ELF_NATIVE_ARM64
      const bool prepared = TlsPrepareModule(&lib->tls);
#else
      const bool prepared = lib->is_aarch64
          ? gesher::arm64::TlsPrepare(lib->tls.tp_offset, lib->tls.init_image,
                                     lib->tls.init_size, lib->tls.total_size)
          : TlsPrepareModule(&lib->tls);
#endif
      if (!prepared) {
        Fail(error, lib->name + ": cannot prepare relocated TLS image");
        return false;
      }
      lib->tls_prepared = true;
    }
    node->state = State::kTlsReady;
    return true;
  }

  // Second link phase: the deferred relocations run their IFUNC
  // resolvers now that every module's TLS is prepared. A second-pass
  // relocation writing into this module's TLS fails the load in
  // NoteTlsWrite (a resolver running during the pass could never
  // see the write), so nothing needs refreshing afterwards.
  bool LinkFinish(Library* lib, std::string* error) {
    Node* node = nullptr;
    for (const auto& candidate : nodes_) {
      if (candidate->library.get() == lib) { node = candidate.get(); break; }
    }
    if (node == nullptr || node->state == State::kLinked) return true;
    if (node->state != State::kTlsReady) {
      Fail(error, lib->name + ": link finished before its TLS was prepared");
      return false;
    }
    if (!Relocate(lib, error, true)) return false;
    lib->packed_rela_snapshot.clear();
    lib->packed_rela_snapshot.shrink_to_fit();
    node->state = State::kLinked;
    return true;
  }

};

Library* LoadCommon(const char* name, const char* path, const FileImage* file,
                    const uint8_t* data, size_t size,
                    std::string* error, const LoadOptions& options) {
  LoadTransaction transaction;
  return transaction.Load(name, path, file, data, size, options, error);
}

}  // namespace

void SetUnresolvedHandler(UnresolvedHandler handler) { g_unresolved_handler = handler; }
void SetUnloadObserver(UnloadObserver observer) { g_unload_observer.store(observer); }

int ForEachLoaded(const std::function<int(const PhdrInfo&)>& fn) {
  std::vector<std::pair<PhdrInfo, const Library*>> infos;
  {
    std::lock_guard<LoaderMutex> lock(g_mutex);
    for (Library* lib : Loaded()) {
      if (lib->is_closed || lib->phdr == nullptr) continue;
      PhdrInfo info;
      info.addr = reinterpret_cast<uintptr_t>(lib->load_bias);
      info.name = (lib->soname.empty() ? lib->name : lib->soname).c_str();
      info.path = lib->path.c_str();
      info.phdr = lib->phdr;
      info.phnum = lib->phnum;
      info.tls_modid = lib->tls.present ? lib->tls.module_id : 0;
      info.adds = g_load_count;
      info.subs = g_unload_count;
      infos.emplace_back(info, lib);
    }
  }
  // The callback may re-enter the loader. The retirement flag excludes an
  // image withdrawn after this snapshot, and the callback pin keeps the
  // mapped headers live through a concurrent ordinary close.
  // Undone when the callback returns or is unwound through this frame's
  // destructors. A longjmp out of the callback skips them (gesher's longjmp
  // runs no host cleanups) and leaves the count raised (docs/native-libs.md).
  struct CallbackScope {
    Library* lib;
    bool listed = false;
    explicit CallbackScope(Library* l) : lib(l) {
      ++t_callback_depth;
      if (lib == nullptr) return;
      if (t_callback_libs_count > 0 && t_callback_libs[t_callback_libs_count - 1].lib == lib) {
        ++t_callback_libs[t_callback_libs_count - 1].count;
        listed = true;
      } else if (t_callback_libs_count < kCallbackStack) {
        t_callback_libs[t_callback_libs_count++] = {lib, 1};
        listed = true;
      }
    }
    ~CallbackScope() {
      --t_callback_depth;
      if (listed && --t_callback_libs[t_callback_libs_count - 1].count == 0) --t_callback_libs_count;
      if (lib == nullptr) return;
      {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        // Never below zero (an unlisted callback in a forked child).
        int n = lib->in_callback.load();
        while (n > 0 && !lib->in_callback.compare_exchange_weak(n, n - 1)) {
        }
      }
      g_callbacks_cv.notify_all();
      if (lib->retired.load()) {
        std::lock_guard<LoaderMutex> lock(g_mutex);
        ReclaimRetiredImage(lib);
      }
    }
  };
  for (const auto& entry : infos) {
    Library* lib = const_cast<Library*>(entry.second);
    if (lib != nullptr) {
      // Counted before the check, so ForgetReservedMappings either sees this
      // callback (and may wait for it before the pages go) or this sees
      // retired.
      lib->in_callback.fetch_add(1);
    }
    CallbackScope scope(lib);
    if (lib != nullptr && lib->retired.load()) continue;
    if (int r = fn(entry.first)) return r;
  }
  return 0;
}

bool FindAddress(const void* addr, AddressInfo* info) {
  auto a = reinterpret_cast<const uint8_t*>(addr);
  std::lock_guard<LoaderMutex> lock(g_mutex);
  for (Library* lib : Loaded()) {
    if (a < lib->base || a >= lib->base + lib->map_size) continue;
    info->soname = lib->soname.c_str();
    info->path = lib->path.c_str();
    info->base = lib->base;
    info->symbol = nullptr;
    info->symbol_addr = nullptr;
    // The symbol count: SysV hash's nchain, else scan the GNU hash chains.
    size_t count = lib->has_sysv_hash ? lib->sysv_nchain : 0;
    if (count == 0 && lib->has_gnu_hash) {
      uint32_t last = 0;
      for (uint32_t b = 0; b < lib->gnu_nbucket; ++b) last = std::max(last, lib->gnu_buckets[b]);
      if (last >= lib->gnu_symndx) {
        while ((lib->gnu_chain[last - lib->gnu_symndx] & 1) == 0) ++last;
      }
      count = last + 1;
    }
    const uint8_t* best = nullptr;
    for (size_t i = 1; i < count; ++i) {
      const Elf64_Sym* sym = &lib->symtab[i];
      if (sym->st_shndx == SHN_UNDEF || sym->st_value == 0) continue;
      int t = ELF64_ST_TYPE(sym->st_info);
      if (t != STT_FUNC && t != STT_OBJECT && t != STT_GNU_IFUNC) continue;
      const uint8_t* s = lib->load_bias + sym->st_value;
      if (s <= a && (a < s + std::max<uint64_t>(sym->st_size, 1) || sym->st_size == 0) &&
          (best == nullptr || s > best)) {
        best = s;
        info->symbol = lib->strtab + sym->st_name;
        info->symbol_addr = const_cast<uint8_t*>(s);
      }
    }
    return true;
  }
  return false;
}

void SetBionicResolver(SymbolResolver resolver) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_resolver = std::move(resolver);
}

// Gesher's ELF loader under Android's name, /system/bin/linker64
// (compat/posix/src/system_linker.cc, ADR 0096): an ELF64 file whose PT_NOTE
// holds a "Gesher" note of type 1. It is this process's dynamic linker, not a
// library: it has no code and no symbols, so dlopen refuses it instead of
// returning an empty object.
bool IsGesherLinkerImage(const uint8_t* data, size_t size) {
  if (size < sizeof(Elf64_Ehdr)) return false;
  const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(data);
  if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr->e_phentsize != sizeof(Elf64_Phdr) || ehdr->e_phoff > size ||
      ehdr->e_phnum > (size - ehdr->e_phoff) / sizeof(Elf64_Phdr)) {
    return false;
  }
  const auto* phdr = reinterpret_cast<const Elf64_Phdr*>(data + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_NOTE || phdr[i].p_offset > size || phdr[i].p_filesz < 20 ||
        phdr[i].p_filesz > size - phdr[i].p_offset) {
      continue;
    }
    const uint8_t* note = data + phdr[i].p_offset;
    uint32_t namesz, type;
    std::memcpy(&namesz, note, 4);
    std::memcpy(&type, note + 8, 4);
    if (namesz == 7 && type == 1 && std::memcmp(note + 12, "Gesher", 7) == 0) return true;
  }
  return false;
}

Library* Load(const char* path, std::string* error, const LoadOptions& options) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  // Name the object by its file base name.
  const char* slash = std::strrchr(path, '/');
  const char* bslash = std::strrchr(path, '\\');
  const char* base = slash && (!bslash || slash > bslash) ? slash : bslash;
  std::string name = base ? base + 1 : path;
  FileImage image;
  if (!OpenImage(path, &image, error)) return nullptr;
  if (image.id && !(options.no_load && options.reject_loaded_file)) {
    if (Library* existing = FindFile(Loaded(), *image.id)) {
      if (options.reject_loaded_file) {
        Fail(error, "ANDROID_DLEXT_FORCE_LOAD of an already loaded file is not supported");
        return nullptr;
      }
      if (existing->is_closing) {
        Fail(error, std::string(path) + " is being unloaded");
        return nullptr;
      }
      return OpenReferenceLocked(existing, options.keep_resident);
    }
  }
  if (options.no_load) {
    Fail(error, std::string("library \"") + path + "\" wasn't loaded and RTLD_NOLOAD prevented it");
    return nullptr;
  }
  if (!MapImage(path, &image, error)) return nullptr;
  if (IsGesherLinkerImage(image.data, image.size)) {
    Fail(error, std::string(path) +
                    " is Gesher's ELF loader (/system/bin/linker64): the process's own dynamic "
                    "linker, not a library to load");
    return nullptr;
  }
  return LoadCommon(name.c_str(), path, &image, image.data, image.size, error, options);
}

Library* LoadFromMemory(const char* name, const void* data, size_t size, std::string* error,
                        const LoadOptions& options) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  if (Library* existing = FindLocked(name)) {
    if (existing->is_closing) {
      Fail(error, std::string(name) + " is being unloaded");
      return nullptr;
    }
    return OpenReferenceLocked(existing, options.keep_resident);
  }
  return LoadCommon(name, nullptr, nullptr, static_cast<const uint8_t*>(data), size, error, options);
}

Library* FindFileRange(const char* path) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  // Known by the realpath-based path string (bionic matches the file's
  // device, inode and offset instead).
  for (Library* lib : Loaded()) {
    if (lib->from_file_range && lib->name == path) return lib;
  }
  return nullptr;
}

Library* LoadFileRange(const char* path, int fd, uint64_t offset, uint64_t size,
                       std::string* error, const LoadOptions& options, bool* was_loaded) {
  std::lock_guard<LoaderMutex> operation(g_mutex);
  // Already loaded from this path: the same object, with another reference
  // (checked and loaded under one hold of the loader's lock).
  if (was_loaded != nullptr) *was_loaded = false;
  if (Library* existing = FindFileRange(path)) {
    if (was_loaded != nullptr) *was_loaded = true;
    if (options.reject_loaded_file) {
      Fail(error, "ANDROID_DLEXT_FORCE_LOAD of an already loaded file is not supported");
      return nullptr;
    }
    if (existing->is_closing) {
      Fail(error, std::string(path) + " is being unloaded");
      return nullptr;
    }
    return OpenReferenceLocked(existing, options.keep_resident);
  }
  if (options.no_load) {
    Fail(error, std::string("library \"") + path + "\" wasn't loaded and RTLD_NOLOAD prevented it");
    return nullptr;
  }
  if (offset % kPageSize != 0 || size == 0) {
    Fail(error, std::string(path) + ": not a page-aligned range of its file");
    return nullptr;
  }
  FileImage image;
  if (!OpenImage(path, &image, error, offset, size, fd)) return nullptr;
  if (!MapImage(path, &image, error)) return nullptr;
  if (IsGesherLinkerImage(image.data, image.size)) {
    Fail(error, std::string(path) +
                    " is Gesher's ELF loader (/system/bin/linker64): the process's own dynamic "
                    "linker, not a library to load");
    return nullptr;
  }
  // Named by the whole path, which is also what it reports (dladdr,
  // dl_iterate_phdr) and, without a DT_SONAME, its soname: no bare name
  // finds it, as bionic finds no library without DT_SONAME by a bare name.
  return LoadCommon(path, nullptr, &image, image.data, image.size, error, options);
}

void* Lookup(Library* library, const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (library == nullptr || name == nullptr || library->retired) return nullptr;
  uint32_t gh = GnuHash(name), sh = SysvHash(name);
  const Elf64_Sym* sym = FindDefinedSymbol(library, name, gh, sh);
  if (sym != nullptr) return SymbolAddress(library, sym);
  // Bionic searches the complete DT_NEEDED graph breadth first: a direct
  // dependency wins over a grandchild even when that child's parent was
  // loaded first. A shared descendant or dependency cycle is visited once.
  // Most handles have a small dependency graph. Keep its queue and visited
  // identities on this invocation's stack; nothing is cached across lookups
  // or IFUNC callbacks. Larger graphs retain the vector/set traversal below.
  constexpr size_t kInlineDependencies = 16;
  Library* inline_pending[kInlineDependencies];
  size_t inline_count = 0;
  std::vector<Library*> pending;
  std::set<Library*> seen;  // empty until the inline queue overflows
  auto enqueue = [&](Library* owner) {
    for (Library* dep : owner->dependencies) {
      if (seen.empty()) {
        if (dep == library || std::find(inline_pending, inline_pending + inline_count, dep) !=
                                  inline_pending + inline_count) continue;
        if (inline_count < kInlineDependencies) {
          inline_pending[inline_count++] = dep;
          continue;
        }
        seen.insert(library);
        seen.insert(inline_pending, inline_pending + inline_count);
        pending.assign(inline_pending, inline_pending + inline_count);
      }
      if (seen.insert(dep).second) pending.push_back(dep);
    }
  };
  enqueue(library);
  for (size_t i = 0; i < (seen.empty() ? inline_count : pending.size()); ++i) {
    Library* dep = seen.empty() ? inline_pending[i] : pending[i];
    const Elf64_Sym* s = FindDefinedSymbol(dep, name, gh, sh);
    if (s != nullptr) return SymbolAddress(dep, s);
    enqueue(dep);
  }
  return nullptr;
}

void* LookupGlobal(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return LookupGlobalLocked(name, nullptr, nullptr);
}

bool IsAarch64(Library* library) { return library != nullptr && library->is_aarch64; }

void* ResolveBionic(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return g_resolver ? g_resolver(name) : nullptr;
}

Library* OpenLoaded(const char* name, bool keep_resident) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return OpenReferenceLocked(FindSoname(Loaded(), name), keep_resident);
}

Library* Find(const char* name) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  return FindLocked(name);
}

const char* Soname(Library* library) { return library ? library->soname.c_str() : ""; }

namespace {

void RunFinalizers(Library* library) {
  auto finish = [library](void (SYSV* function)()) {
    if (function == nullptr || function == reinterpret_cast<void (SYSV*)()>(-1)) return;
    LoaderMutex::AppCode app(g_mutex);
    if (library->is_aarch64) {
      guest_arm64::Call(reinterpret_cast<void*>(function), nullptr, 0);
    } else {
      function();
    }
  };
  for (size_t i = library->fini_array_count; i-- > 0;) {
    finish(library->fini_array[i]);
  }
  finish(library->fini_func);
}

// Withdraw lookup and code registrations after ordinary finalization, or
// before the caller replaces a reserved mapping. For a reserved mapping,
// keep the registered TLS image and import diagnostics as before.
void RetireLocked(Library* library) {
  library->retired = true;  // first: ForEachLoaded's snapshots check it
  // No cache keyed by one of its code addresses may serve what is mapped
  // there next (the JNI entry stubs: a recycled or other-architecture entry).
  if (UnloadObserver observer = g_unload_observer.load()) {
    observer(library->base, library->map_size);
  }
  ++g_unload_count;
  auto& loaded = Loaded();
  loaded.erase(std::remove(loaded.begin(), loaded.end(), library), loaded.end());
  auto& global_group = RelocationGlobals();
  global_group.erase(std::remove(global_group.begin(), global_group.end(), library), global_group.end());
  if (library->guest_code_registered) {
    guest_arm64::RemoveCode(library->base, library->map_size);
    library->guest_code_registered = false;
  }
  library->rewrite_registration.reset();
  // The handle stays valid memory (the app may still hold it) but names
  // nothing: Lookup finds nothing in it, and it is in no list.
  library->is_closed = true;
  library->symtab = nullptr;
  library->phdr = nullptr;
  library->caller_ranges.clear();
}

void ReclaimRetiredImage(Library* library) {
  // A finalizer may have pinned its own library (a thread_local destructor
  // registered while it ran): the code stays mapped until that pin is released.
  if (!library->reclaim_when_idle || library->in_callback.load() != 0 ||
      library->lifetime_pins != 0) return;
  library->reclaim_when_idle = false;
  if (munmap(library->base, library->map_size) != 0) {
    // The pages are still there. Keep the record that describes them, so
    // nothing takes the range for free, and say so.
    std::fprintf(stderr, "gesher dl: %s: its image could not be unmapped (errno %d); it stays "
                         "mapped\n", library->name.c_str(), errno);
    return;
  }
  ReleaseUnresolvedImports(library);
  // Drop auxiliary allocations while preserving the opaque handle's identity
  // and names already returned by dladdr or an iteration snapshot.
  library->base = nullptr;
  library->needed = std::vector<std::string>();
  library->dependencies = std::vector<Library*>();
  library->relocation_dependencies = std::vector<Library*>();
  library->unresolved_functions = std::vector<void*>();
  library->unresolved_pages = std::vector<uint8_t*>();
  library->unresolved_data_names = std::vector<const char*>();
  library->load_notes = std::string();
}

Library* LibraryForAddressLocked(const void* address) {
  const uintptr_t value = reinterpret_cast<uintptr_t>(address);
  for (Library* lib : Loaded()) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(lib->base);
    if (value >= base && value - base < lib->map_size) return lib;
  }
  return nullptr;
}

// Under the loader lock, before a collection decides what is live.
void ApplyResidentAddressesLocked() {
  std::vector<const void*> addresses;
  {
    std::lock_guard<std::mutex> lock(g_resident_mutex);
    addresses.swap(g_resident_addresses);
  }
  for (const void* address : addresses) {
    // An address whose library is no longer in Loaded() (already retired, or
    // never a loaded object's) is dropped: there is nothing left to keep.
    if (Library* owner = LibraryForAddressLocked(address)) owner->keep_resident = true;
  }
}

// Only one collection runs under the recursive loader lock. Pending objects
// can take new bindings while their IFUNCs call dlclose, so collection waits
// until their complete relocation transaction has published or rolled back.
bool g_collecting_closes = false;
void CollectClosedGroups() {
  if (!g_closes_pending || g_collecting_closes || !g_pending_scopes.empty()) return;
  g_collecting_closes = true;
  ApplyResidentAddressesLocked();
  while (g_closes_pending) {
    g_closes_pending = false;
    std::set<Library*> live;
    std::vector<Library*> queue;
    auto visit = [&](Library* lib) {
      if (lib != nullptr && !lib->retired && live.insert(lib).second) queue.push_back(lib);
    };
    for (Library* lib : Loaded()) {
      // Committed TLS registration and reservations currently require stable
      // backing. A close releases the explicit handle without reclaiming them.
      if (lib->open_references || lib->lifetime_pins || lib->keep_resident ||
          lib->tls.present || lib->mapped_by_caller) visit(lib);
    }
    for (size_t i = 0; i < queue.size(); ++i) {
      Library* lib = queue[i];
      visit(lib->load_group_root);
      for (Library* dep : lib->dependencies) visit(dep);
      for (Library* dep : lib->relocation_dependencies) visit(dep);
    }
    std::vector<Library*> retired;
    for (Library* lib : Loaded()) {
      if (!live.contains(lib)) retired.push_back(lib);
    }
    if (retired.empty()) break;
    std::sort(retired.begin(), retired.end(), [](Library* a, Library* b) {
      return a->init_order > b->init_order;
    });
    for (Library* lib : retired) lib->is_closing = true;
    for (Library* lib : retired) {
      if (lib->init_done && !lib->retired) RunFinalizers(lib);
    }
    for (Library* lib : retired) {
      if (lib->retired) continue;
      RetireLocked(lib);
      lib->reclaim_when_idle = true;
      ReclaimRetiredImage(lib);
    }
  }
  g_collecting_closes = false;
}

}  // namespace

bool Close(Library* library) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (library == nullptr ||
      std::find(Loaded().begin(), Loaded().end(), library) == Loaded().end() ||
      library->open_references == 0) return false;
  if (--library->open_references == 0) {
    g_closes_pending = true;
    CollectClosedGroups();
  }
  return true;
}

Library* RetainForAddress(const void* address) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  Library* owner = LibraryForAddressLocked(address);
  if (owner != nullptr) ++owner->lifetime_pins;
  return owner;
}

void ReleaseLifetimePin(Library* library) {
  if (library == nullptr) return;
  std::lock_guard<LoaderMutex> lock(g_mutex);
  if (--library->lifetime_pins == 0) {
    // Already retired while pinned: only its image was waiting for this.
    if (library->retired) {
      ReclaimRetiredImage(library);
      return;
    }
    g_closes_pending = true;
    CollectClosedGroups();
  }
}

void KeepResidentForAddress(const void* address) {
  if (address == nullptr) return;
  // Not the loader lock: atexit and atfork registrations come from any thread,
  // including one a constructor is waiting for. The next collection applies it.
  std::lock_guard<std::mutex> lock(g_resident_mutex);
  if (g_resident_addresses.empty() || g_resident_addresses.back() != address) {
    g_resident_addresses.push_back(address);
  }
}

void ForgetReservedMappings(const void* addr, size_t length) {
  if (g_reserved_count.load() == 0 || length == 0) return;
  const auto begin = reinterpret_cast<uintptr_t>(addr);
  const uintptr_t end = length > UINTPTR_MAX - begin ? UINTPTR_MAX : begin + length;
  std::vector<Library*> hit;
  {
    std::lock_guard<std::mutex> lock(g_reserved_mutex);
    for (Library* lib : g_reserved_objects) {
      const auto base = reinterpret_cast<uintptr_t>(lib->base);
      if (base < end && begin < base + lib->map_size) hit.push_back(lib);
    }
  }
  if (hit.empty()) return;
  {
    std::lock_guard<LoaderMutex> operation(g_mutex);
    for (Library* lib : hit) {
      if (lib->retired) continue;
      if (std::getenv("GESHER_TRACE_DL") != nullptr) {
        std::fprintf(stderr,
                     "gesher dl: %s: its reservation was unmapped or mapped over; it is no "
                     "longer looked up (none of its code runs)\n",
                     lib->name.c_str());
      }
      RetireLocked(lib);
      ForgetReservedObject(lib);
    }
  }
  // No dl_iterate_phdr callback starts for these objects now; one already
  // running on another thread may still read their program headers. As
  // bionic's dl_iterate_phdr holds the loader lock while dlclose unmaps, the
  // pages go only once those callbacks are done - waited for without
  // g_mutex, since a callback may look symbols up. Not when this thread is
  // itself inside a dl_iterate_phdr callback or holds g_mutex (a constructor,
  // an IFUNC resolver): waiting there could deadlock with a callback that
  // unmaps in turn or needs g_mutex, where bionic's single lock serializes
  // them. Then the pages go at once, and a callback still running on another
  // thread for that object may read them afterwards (a fault in it).
  if (t_callback_depth > 0 || LoaderMutex::HeldByThisThread()) return;
  std::unique_lock<std::mutex> lock(g_callbacks_mutex);
  for (Library* lib : hit) {
    g_callbacks_cv.wait(lock, [lib] { return lib->in_callback.load() == 0; });
  }
}

bool SetupThreadTls() { return TlsSetupThread(); }


bool GetExecutableInfo(Library* library, ExecutableInfo* info) {
  if (library == nullptr || info == nullptr) return false;
  info->entry = library->entry;
  info->phdr = library->phdr;
  info->phnum = library->phnum;
  info->base = library->base;
  info->has_interp = library->has_interp;
  info->aarch64 = library->is_aarch64;
  return true;
}

void SetInitArguments(int argc, char** argv, char** envp) {
  std::lock_guard<LoaderMutex> lock(g_mutex);
  g_init_argc = argc;
  g_init_argv = argv;
  g_init_envp = envp;
}

FsRewriteCounts FsRewrites(Library* library) {
  FsRewriteCounts c;
  if (library == nullptr) return c;
  c.stack_guard = library->fs.stack_guard;
  c.thread_pointer = library->fs.thread_ptr;
  c.stubbed = library->fs.stubbed;
  c.trapped = library->fs.trapped;
  c.decode_errors = library->fs.decode_errors;
  c.bytes_decoded = library->fs.bytes_decoded;
  c.used_unwind_info = library->fs.used_fdes;
  c.syscalls = library->fs.syscalls;
  c.self_unpacking = library->fs.self_unpacking;
  return c;
}

}  // namespace gesher::elf

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): the list of loaded objects is complete in a forked
// child. The set holds the loader's tables (LoaderMutex's busy lock), not a
// whole operation: another thread's constructor may be waiting for this fork.
// A fork from a library constructor holds the recursive lock in outer
// frames: the child's thread is given it at that depth.
namespace gesher {
template <>
struct ForkLockTraits<elf::LoaderMutex> {
  static bool TryLock(void* l) { return static_cast<elf::LoaderMutex*>(l)->TryForFork(); }
  static void Unlock(void* l) { static_cast<elf::LoaderMutex*>(l)->UnlockForFork(); }
  static void Child(void* l) { static_cast<elf::LoaderMutex*>(l)->ChildAfterFork(); }
};
}  // namespace gesher
GESHER_FORK_LOCK(gesher::kForkOrderLoader, gesher::elf::LoaderMutex, gesher::elf::g_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_data_mutex);
// Objects in a caller's reservation (munmap and MAP_FIXED look them up), and
// the wait for their callbacks.
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_reserved_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLoader, std::mutex, gesher::elf::g_callbacks_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderLeaf, std::condition_variable, gesher::elf::g_callbacks_cv);
// In a forked child only the forking thread exists: each reserved object's
// count of running dl_iterate_phdr callbacks becomes this thread's own (the
// other threads' callbacks will never end, and an unmap of the reservation
// would wait for them for ever).
namespace {
bool ElfForkTry(void*) { return true; }
void ElfForkUnlock(void*) {}
void ElfForkChild(void*) {
  using namespace gesher::elf;
  auto own = [](Library* lib) {
    int n = 0;
    for (int i = 0; i < t_callback_libs_count; ++i) {
      if (t_callback_libs[i].lib == lib) n += t_callback_libs[i].count;
    }
    return n;
  };
  for (Library* lib : Loaded()) lib->in_callback.store(own(lib));
  for (Library* lib : g_reserved_objects) lib->in_callback.store(own(lib));
}
const gesher::ForkLockOps kElfForkOps = {&ElfForkTry, &ElfForkUnlock, &ElfForkChild};
int g_elf_fork_anchor = 0;
const gesher::ForkLockRegistration g_fork_elf_callbacks(gesher::kForkOrderLeaf, "ELF callback counts",
                                                        []() -> void* { return &g_elf_fork_anchor; },
                                                        &kElfForkOps);
}  // namespace
#endif
