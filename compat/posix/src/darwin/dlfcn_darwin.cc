// gesher-base: dlopen/dlsym on Darwin. Builtin libraries and ELF
// handles work as on Win32 (the ELF loader registers its ops); anything
// else goes to the host dynamic linker with flags translated.
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdint.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../internal.h"
#include "../ofd_internal.h"
#include "host_libc.h"

#include <gesher/builtin_library.h>
#include <gesher/elf_dlopen.h>

namespace gesher {
namespace {

constexpr int kHostRtldLazy = 0x1;
constexpr int kHostRtldNow = 0x2;
constexpr int kHostRtldLocal = 0x4;
constexpr int kHostRtldGlobal = 0x8;
constexpr int kHostRtldNoload = 0x10;
constexpr int kHostRtldNodelete = 0x80;

struct BuiltinLibrary {
  std::string name;
  const gesher_builtin_symbol* symbols;
  size_t count;
};

std::mutex g_builtins_mutex;
std::vector<BuiltinLibrary*>& Builtins() {
  static std::vector<BuiltinLibrary*> builtins;
  return builtins;
}

std::mutex g_elf_mutex;
std::unordered_map<void*, size_t>& ElfHandles() {
  static std::unordered_map<void*, size_t> handles;
  return handles;
}

std::atomic<const gesher_elf_dlopen_ops*> g_elf_ops{nullptr};

thread_local std::string g_last_error;
thread_local bool g_has_error = false;

void SetError(const char* what, const char* name) {
  g_last_error = std::string(what) + " " + (name != nullptr ? name : "") + ": " +
                 strerror(errno);
  g_has_error = true;
}

std::string_view BaseName(std::string_view path) {
  size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

BuiltinLibrary* FindBuiltin(const char* filename) {
  std::lock_guard<std::mutex> lock(g_builtins_mutex);
  std::string_view base = BaseName(filename);
  for (BuiltinLibrary* library : Builtins()) {
    if (BaseName(library->name) == base) return library;
  }
  return nullptr;
}

BuiltinLibrary* AsBuiltin(void* handle) {
  std::lock_guard<std::mutex> lock(g_builtins_mutex);
  for (BuiltinLibrary* library : Builtins()) {
    if (library == handle) return library;
  }
  return nullptr;
}

bool IsElfFile(const char* path) {
  HostPath host;
  if (!DiskPath(path, &host, ENOENT)) return false;
  int fd = host::open()(host.c_str(), O_RDONLY);
  if (fd < 0) return false;
  unsigned char magic[4]{};
  ssize_t n = host::read()(fd, magic, sizeof(magic));
  host::close()(fd);
  return n == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
}

void* OpenElf(const char* filename, int flags) {
  const gesher_elf_dlopen_ops* ops = g_elf_ops.load();
  if (ops == nullptr || ops->open == nullptr) {
    errno = ENOENT;
    SetError("dlopen", filename);
    return nullptr;
  }
  char error[512]{};
  void* handle = ops->open(filename, flags, error, sizeof(error));
  if (handle == nullptr) {
    g_last_error = error[0] != '\0' ? error : "dlopen: ELF load failed";
    g_has_error = true;
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(g_elf_mutex);
  ++ElfHandles()[handle];
  return handle;
}

bool IsElfHandle(void* handle) {
  std::lock_guard<std::mutex> lock(g_elf_mutex);
  return ElfHandles().count(handle) != 0;
}

int HostFlags(int flags) {
  int host = 0;
  if (flags & RTLD_NOW) {
    host |= kHostRtldNow;
  } else {
    host |= kHostRtldLazy;
  }
  if (flags & RTLD_GLOBAL) {
    host |= kHostRtldGlobal;
  } else {
    host |= kHostRtldLocal;
  }
  if (flags & RTLD_NOLOAD) host |= kHostRtldNoload;
  if (flags & RTLD_NODELETE) host |= kHostRtldNodelete;
  return host;
}

// ---------------------------------------------------------------------------
// Host dlsym bootstrap.
//
// gesher defines dlsym/dlopen/... in this file, so host::Resolve cannot
// reach libSystem by calling dlsym: the unqualified call binds to the
// definition below, whose host pointer used to be a function-local static
// initialised by Resolve("dlsym") -- Resolve called gesher dlsym, which
// re-entered its own in-progress static initialisation and aborted in
// __cxa_guard_acquire (base_smoke exit 134, probe 115). Every host::
// Resolve in the backend funnelled through that cycle.
//
// The bootstrap below finds libSystem's _dlsym without calling any gesher
// symbol: it scans dyld's loaded-image list (mach-o/dyld.h) for
// libdyld.dylib (where _dlsym is defined; libSystem.B.dylib re-exports
// it) and walks that image's Mach-O export trie. Publication is
// lock-free (atomics only -- no call_once, no locks, no allocation, no
// Resolve): the scan is pure, so any caller that finds the slot empty
// runs it and publishes with a CAS. There is deliberately no spin-wait
// for another thread's bootstrap: a host signal handler can call
// Resolve on the very thread that is mid-bootstrap, and waiting for
// that thread would deadlock; re-running the pure scan nested is safe
// and returns the same pointer. No __cxa_guard sits anywhere on the
// bootstrap path. The host dlopen/dlclose/dladdr/dlerror pointers are
// derived from the bootstrapped dlsym the same way, one atomic slot
// each.
//
// RTLD_NEXT from the bootstrapped dlsym rests on the static link:
// gesher_posix is STATIC and linked into the executable, so the caller
// image is the executable and RTLD_NEXT finds libSystem. If this code
// were ever built as a dylib loaded after libSystem, RTLD_NEXT would
// skip libSystem and the lookups below would need a different handle.

constexpr uint64_t kExportFlagReexport = 0x02;
constexpr uint64_t kExportFlagStubAndResolver = 0x10;
constexpr uint64_t kExportFlagThreadLocal = 0x80;

bool ReadUleb128(const uint8_t** cursor, const uint8_t* end, uint64_t* value) {
  uint64_t result = 0;
  unsigned shift = 0;
  while (*cursor < end) {
    uint8_t byte = **cursor;
    ++(*cursor);
    uint64_t low = static_cast<uint64_t>(byte & 0x7f);
    if (shift >= 64 || (shift == 63 && low > 1)) return false;
    result |= low << shift;
    if ((byte & 0x80) == 0) {
      *value = result;
      return true;
    }
    shift += 7;
  }
  return false;
}

struct TrieSymbol {
  bool found = false;
  bool reexport = false;
  uint64_t address = 0;       // symbol vmaddr (stub vmaddr for stub+resolver)
  uint64_t ordinal = 0;       // reexport only
  std::string_view imported;  // reexport only; empty means same name
};

bool ParseTrieTerminal(const uint8_t* p, const uint8_t* terminal_end, TrieSymbol* out) {
  uint64_t flags = 0;
  if (!ReadUleb128(&p, terminal_end, &flags)) return false;
  if ((flags & kExportFlagThreadLocal) != 0) return false;
  if ((flags & kExportFlagReexport) != 0) {
    if (!ReadUleb128(&p, terminal_end, &out->ordinal)) return false;
    const uint8_t* nul = p;
    while (nul < terminal_end && *nul != 0) ++nul;
    if (nul >= terminal_end) return false;
    out->imported =
        std::string_view(reinterpret_cast<const char*>(p), static_cast<size_t>(nul - p));
    out->reexport = true;
    out->found = true;
    return true;
  }
  if ((flags & kExportFlagStubAndResolver) != 0) {
    uint64_t stub = 0;
    uint64_t resolver = 0;
    if (!ReadUleb128(&p, terminal_end, &stub) || !ReadUleb128(&p, terminal_end, &resolver)) {
      return false;
    }
    (void)resolver;
    // The stub is a callable jump stub in __TEXT; dyld binds it on use.
    out->address = stub;
    out->found = true;
    return true;
  }
  if (!ReadUleb128(&p, terminal_end, &out->address)) return false;
  out->found = true;
  return true;
}

bool LookupExportTrie(const uint8_t* trie, size_t trie_size, std::string_view symbol,
                      TrieSymbol* out) {
  const uint8_t* end = trie + trie_size;
  size_t node_offset = 0;
  std::string_view remaining = symbol;
  for (int steps = 0; steps < 512; ++steps) {
    if (node_offset >= trie_size) return false;
    const uint8_t* p = trie + node_offset;
    uint64_t terminal_size = 0;
    if (!ReadUleb128(&p, end, &terminal_size)) return false;
    if (terminal_size > static_cast<uint64_t>(end - p)) return false;
    const uint8_t* terminal_end = p + static_cast<size_t>(terminal_size);
    if (remaining.empty()) {
      if (terminal_size == 0) return false;
      return ParseTrieTerminal(p, terminal_end, out);
    }
    p = terminal_end;
    if (p >= end) return false;
    uint8_t child_count = *p++;
    bool descended = false;
    for (uint8_t i = 0; i < child_count; ++i) {
      const uint8_t* label_start = p;
      while (p < end && *p != 0) ++p;
      if (p >= end) return false;
      std::string_view label(reinterpret_cast<const char*>(label_start),
                             static_cast<size_t>(p - label_start));
      ++p;  // label NUL
      uint64_t child_offset = 0;
      if (!ReadUleb128(&p, end, &child_offset)) return false;
      if (label.size() <= remaining.size() && remaining.substr(0, label.size()) == label) {
        if (child_offset >= trie_size) return false;
        node_offset = static_cast<size_t>(child_offset);
        remaining.remove_prefix(label.size());
        descended = true;
        break;
      }
    }
    if (!descended) return false;
  }
  return false;
}

struct ImageExports {
  const uint8_t* trie = nullptr;
  size_t trie_size = 0;
  const mach_header_64* header = nullptr;
};

// Segment names are fixed 16-byte NUL-padded fields. Compared by hand:
// the bootstrap path calls no libc function that could bind to a gesher
// definition.
bool SegmentNameIs(const char segname[16], const char* name) {
  for (size_t i = 0; i < 16; ++i) {
    if (segname[i] != name[i]) return false;
    if (name[i] == '\0') return true;
  }
  return name[16] == '\0';
}

// Locates an image's export trie in memory. Export-trie offsets in the
// load commands are file offsets; the __LINKEDIT segment's vmaddr/fileoff
// delta plus the image slide converts them to runtime addresses. This
// holds for dyld-shared-cache images (libdyld/libSystem) as well as
// standalone dylibs: the cache builder keeps vmaddr/fileoff consistent
// with the cache mapping, and slide is the cache slide.
bool GetImageExports(uint32_t index, ImageExports* out) {
  const mach_header_64* header =
      reinterpret_cast<const mach_header_64*>(_dyld_get_image_header(index));
  if (header == nullptr || header->magic != MH_MAGIC_64) return false;
  uint32_t export_off = 0;
  uint32_t export_size = 0;
  uint64_t linkedit_vmaddr = 0;
  uint64_t linkedit_fileoff = 0;
  bool have_linkedit = false;
  const uint8_t* lc = reinterpret_cast<const uint8_t*>(header) + sizeof(mach_header_64);
  const uint8_t* lc_end = lc + header->sizeofcmds;
  for (uint32_t i = 0; i < header->ncmds; ++i) {
    if (lc + sizeof(load_command) > lc_end) return false;
    const load_command* cmd = reinterpret_cast<const load_command*>(lc);
    if (cmd->cmdsize < sizeof(load_command) || lc + cmd->cmdsize > lc_end) return false;
    if (cmd->cmd == LC_DYLD_EXPORTS_TRIE && cmd->cmdsize >= sizeof(linkedit_data_command)) {
      const linkedit_data_command* data = reinterpret_cast<const linkedit_data_command*>(lc);
      export_off = data->dataoff;
      export_size = data->datasize;
    } else if ((cmd->cmd == LC_DYLD_INFO || cmd->cmd == LC_DYLD_INFO_ONLY) &&
               export_size == 0 && cmd->cmdsize >= sizeof(dyld_info_command)) {
      const dyld_info_command* info = reinterpret_cast<const dyld_info_command*>(lc);
      export_off = info->export_off;
      export_size = info->export_size;
    } else if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(segment_command_64)) {
      const segment_command_64* seg = reinterpret_cast<const segment_command_64*>(lc);
      if (SegmentNameIs(seg->segname, "__LINKEDIT")) {
        linkedit_vmaddr = seg->vmaddr;
        linkedit_fileoff = seg->fileoff;
        have_linkedit = true;
      }
    }
    lc += cmd->cmdsize;
  }
  if (!have_linkedit || export_size == 0 || linkedit_vmaddr < linkedit_fileoff) return false;
  uintptr_t trie_addr = static_cast<uintptr_t>(_dyld_get_image_vmaddr_slide(index)) +
                        static_cast<uintptr_t>(linkedit_vmaddr - linkedit_fileoff) + export_off;
  out->trie = reinterpret_cast<const uint8_t*>(trie_addr);
  out->trie_size = export_size;
  out->header = header;
  return true;
}

// Reexport ordinals count the dylib load commands (1-based, in order).
bool DylibNameForOrdinal(const mach_header_64* header, uint64_t ordinal,
                         std::string_view* basename) {
  if (ordinal == 0) return false;
  uint64_t current = 0;
  const uint8_t* lc = reinterpret_cast<const uint8_t*>(header) + sizeof(mach_header_64);
  const uint8_t* lc_end = lc + header->sizeofcmds;
  for (uint32_t i = 0; i < header->ncmds; ++i) {
    if (lc + sizeof(load_command) > lc_end) return false;
    const load_command* cmd = reinterpret_cast<const load_command*>(lc);
    if (cmd->cmdsize < sizeof(load_command) || lc + cmd->cmdsize > lc_end) return false;
    if (cmd->cmd == LC_LOAD_DYLIB || cmd->cmd == LC_LOAD_WEAK_DYLIB ||
        cmd->cmd == LC_REEXPORT_DYLIB || cmd->cmd == LC_LOAD_UPWARD_DYLIB ||
        cmd->cmd == LC_LAZY_LOAD_DYLIB) {
      ++current;
      if (current == ordinal) {
        if (cmd->cmdsize < sizeof(dylib_command)) return false;
        const dylib_command* dylib = reinterpret_cast<const dylib_command*>(lc);
        uint32_t name_offset = dylib->dylib.name.offset;
        if (name_offset >= cmd->cmdsize) return false;
        const char* name = reinterpret_cast<const char*>(lc + name_offset);
        const char* cmd_end = reinterpret_cast<const char*>(lc + cmd->cmdsize);
        const char* nul = name;
        while (nul < cmd_end && *nul != 0) ++nul;
        if (nul >= cmd_end) return false;
        *basename = BaseName(std::string_view(name, static_cast<size_t>(nul - name)));
        return true;
      }
    }
    lc += cmd->cmdsize;
  }
  return false;
}

bool FindImageByBasename(std::string_view basename, uint32_t* index) {
  // Snapshot the image count once: a concurrent dlopen can grow the
  // list mid-scan, and indices below the snapshot stay valid (dyld
  // appends; libdyld/libSystem never unload), while a half-added image
  // beyond it is never read.
  uint32_t count = _dyld_image_count();
  for (uint32_t i = 0; i < count; ++i) {
    const char* name = _dyld_get_image_name(i);
    if (name != nullptr && BaseName(std::string_view(name)) == basename) {
      *index = i;
      return true;
    }
  }
  return false;
}

void* FindSymbolInImage(uint32_t index, std::string_view symbol, int depth) {
  if (depth > 4) return nullptr;
  ImageExports exports;
  if (!GetImageExports(index, &exports)) return nullptr;
  TrieSymbol found;
  if (!LookupExportTrie(exports.trie, exports.trie_size, symbol, &found)) return nullptr;
  if (!found.reexport) {
    // Trie terminal addresses (stub offsets included) are offsets from
    // the mach header, not vmaddrs: dyld computes the runtime address
    // as header + offset. The header pointer _dyld_get_image_header
    // returns is already the runtime address (slide and base vmaddr
    // included), so this is correct for standalone dylibs (__TEXT
    // vmaddr 0) and shared-cache images alike; slide + offset alone
    // would miss the cache base vmaddr.
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(exports.header) +
                                   static_cast<uintptr_t>(found.address));
  }
  std::string_view library;
  if (!DylibNameForOrdinal(exports.header, found.ordinal, &library)) return nullptr;
  uint32_t target = 0;
  if (!FindImageByBasename(library, &target)) return nullptr;
  std::string_view imported = found.imported.empty() ? symbol : found.imported;
  return FindSymbolInImage(target, imported, depth + 1);
}

host::DlsymFn BootstrapHostDlsym() {
  // libdyld defines _dlsym; libSystem.B re-exports it (followed above).
  const char* candidates[] = {"libdyld.dylib", "libSystem.B.dylib"};
  for (const char* candidate : candidates) {
    uint32_t index = 0;
    if (!FindImageByBasename(candidate, &index)) continue;
    void* address = FindSymbolInImage(index, "_dlsym", 0);
    if (address != nullptr) return reinterpret_cast<host::DlsymFn>(address);
  }
  return nullptr;
}

// Lock-free publication: one atomic slot per host pointer. A caller
// that finds a slot empty computes the pointer (the pure scan above,
// or one bootstrapped-dlsym lookup) and publishes with a CAS; the
// first store wins and every caller returns the published value.
// Concurrent first callers, static initialisers, and host signal
// handlers interrupting a bootstrap all take the same path -- nothing
// waits on another thread, so nothing can deadlock. A failed host-dlsym
// bootstrap traps in HostDlsym (F-B3-1) rather than caching or
// returning null. (libdyld/libSystem are
// registered before any initializer runs, so failure is a
// cannot-happen guard; base_smoke's dl.* lines are the proof, and a
// parse inconsistency returns null, never a guessed address.)
std::atomic<host::DlsymFn> g_host_dlsym{nullptr};

struct HostDlInfo {
  const char* dli_fname;
  void* dli_fbase;
  const char* dli_sname;
  void* dli_saddr;
};

using HostDlopenFn = void* (*)(const char*, int);
using HostDlcloseFn = int (*)(void*);
using HostDladdrFn = int (*)(const void*, HostDlInfo*);
using HostDlerrorFn = char* (*)();

std::atomic<HostDlopenFn> g_host_dlopen{nullptr};
std::atomic<HostDlcloseFn> g_host_dlclose{nullptr};
std::atomic<HostDladdrFn> g_host_dladdr{nullptr};
std::atomic<HostDlerrorFn> g_host_dlerror{nullptr};

static_assert(std::atomic<host::DlsymFn>::is_always_lock_free);
static_assert(std::atomic<HostDlopenFn>::is_always_lock_free);
static_assert(std::atomic<HostDlcloseFn>::is_always_lock_free);
static_assert(std::atomic<HostDladdrFn>::is_always_lock_free);
static_assert(std::atomic<HostDlerrorFn>::is_always_lock_free);

template <typename Fn>
Fn HostDlFn(std::atomic<Fn>& slot, const char* name) {
  Fn fn = slot.load(std::memory_order_acquire);
  if (fn != nullptr) return fn;
  host::DlsymFn host_dlsym = host::HostDlsym();
  if (host_dlsym == nullptr) return nullptr;
  // Darwin RTLD_NEXT is -1, spelled out as in host::Resolve.
  Fn found = reinterpret_cast<Fn>(host_dlsym(reinterpret_cast<void*>(-1), name));
  if (found == nullptr) return nullptr;
  Fn expected = nullptr;
  slot.compare_exchange_strong(expected, found, std::memory_order_acq_rel,
                               std::memory_order_acquire);
  return slot.load(std::memory_order_acquire);
}

HostDlopenFn HostDlopen() { return HostDlFn(g_host_dlopen, "dlopen"); }
HostDlcloseFn HostDlclose() { return HostDlFn(g_host_dlclose, "dlclose"); }
HostDladdrFn HostDladdr() { return HostDlFn(g_host_dladdr, "dladdr"); }
HostDlerrorFn HostDlerror() { return HostDlFn(g_host_dlerror, "dlerror"); }

const char* HostDlError(const char* fallback) {
  HostDlerrorFn fn = HostDlerror();
  const char* error = fn != nullptr ? fn() : nullptr;
  return error != nullptr ? error : fallback;
}

}  // namespace

namespace host {

DlsymFn HostDlsym() {
  DlsymFn fn = g_host_dlsym.load(std::memory_order_acquire);
  if (fn != nullptr) return fn;
  DlsymFn found = BootstrapHostDlsym();
  if (found == nullptr) {  // F-B3-1: cannot-happen guard; fail loudly, never call through null.
    // No diagnostic write: gesher defines write() in this library, and
    // its path reaches host::write() -> Resolve -> HostDlsym, so a
    // ::write(2, ...) here would re-enter this failed bootstrap and
    // recurse to stack exhaustion instead of failing cleanly (F75-4).
    // F75-3: trap, never ::abort() -- abort binds to gesher's own abort,
    // whose TerminateWithSignal path Resolve()s "raise" and would re-enter
    // this failed bootstrap through a static initialiser (the __cxa_guard
    // recursion F66 eliminates), after guest SIGABRT handlers ran. brk
    // needs no libc, no Resolve, and no handlers; still loud.
    __builtin_trap();
  }
  DlsymFn expected = nullptr;
  g_host_dlsym.compare_exchange_strong(expected, found, std::memory_order_acq_rel,
                                       std::memory_order_acquire);
  return g_host_dlsym.load(std::memory_order_acquire);
}

}  // namespace host
}  // namespace gesher

extern "C" {

void gesher_set_elf_dlopen(const gesher_elf_dlopen_ops* ops) { gesher::g_elf_ops.store(ops); }

void gesher_register_builtin_library(const char* name, const gesher_builtin_symbol* symbols,
                                     size_t count) {
  std::lock_guard<std::mutex> lock(gesher::g_builtins_mutex);
  gesher::Builtins().push_back(new gesher::BuiltinLibrary{name, symbols, count});
}

void* dlopen(const char* filename, int flags) {
  gesher::HostDlopenFn fn = gesher::HostDlopen();
  if (fn == nullptr) {
    errno = ENOSYS;
    gesher::SetError("dlopen", filename);
    return nullptr;
  }
  if (filename == nullptr) return fn(nullptr, gesher::HostFlags(flags));
  if (gesher::BuiltinLibrary* library = gesher::FindBuiltin(filename)) return library;
  if (gesher::IsElfFile(filename)) return gesher::OpenElf(filename, flags);
  if (strstr(filename, "!/") != nullptr && gesher::g_elf_ops.load() != nullptr &&
      access(filename, F_OK) != 0) {
    return gesher::OpenElf(filename, flags);
  }
  gesher::HostPath host;
  const char* open_name = filename;
  std::string host_storage;
  if (strchr(filename, '/') != nullptr && gesher::DiskPath(filename, &host, ENOENT)) {
    host_storage = host;
    open_name = host_storage.c_str();
  }
  void* handle = fn(open_name, gesher::HostFlags(flags));
  if (handle == nullptr) {
    gesher::g_last_error = gesher::HostDlError("dlopen failed");
    gesher::g_has_error = true;
  }
  return handle;
}

void* dlsym(void* handle, const char* symbol) {
  if (gesher::BuiltinLibrary* library = gesher::AsBuiltin(handle)) {
    for (size_t i = 0; i < library->count; ++i) {
      if (strcmp(library->symbols[i].name, symbol) == 0) return library->symbols[i].address;
    }
    gesher::g_last_error = "dlsym " + std::string(symbol) + ": not in " + library->name;
    gesher::g_has_error = true;
    return nullptr;
  }
  if (handle != RTLD_DEFAULT && handle != RTLD_NEXT && gesher::IsElfHandle(handle)) {
    const gesher_elf_dlopen_ops* ops = gesher::g_elf_ops.load();
    if (ops != nullptr && ops->sym != nullptr) {
      void* address = ops->sym(handle, symbol);
      if (address == nullptr) {
        gesher::g_last_error = "dlsym " + std::string(symbol) + ": symbol not found";
        gesher::g_has_error = true;
      }
      return address;
    }
  }
  gesher::host::DlsymFn fn = gesher::host::HostDlsym();
  if (fn == nullptr) {
    gesher::g_last_error = "dlsym: host dynamic linker unavailable";
    gesher::g_has_error = true;
    return nullptr;
  }
  void* host_handle = handle;
  if (handle == RTLD_DEFAULT) {
    host_handle = reinterpret_cast<void*>(-2);  // Darwin RTLD_DEFAULT
  } else if (handle == RTLD_NEXT) {
    host_handle = reinterpret_cast<void*>(-1);  // Darwin RTLD_NEXT
  }
  void* address = fn(host_handle, symbol);
  if (address == nullptr) {
    gesher::g_last_error = gesher::HostDlError("dlsym failed");
    gesher::g_has_error = true;
  }
  return address;
}

void* dlvsym(void* handle, const char* symbol, const char* version) {
  (void)version;
  return dlsym(handle, symbol);
}

int dlclose(void* handle) {
  if (gesher::AsBuiltin(handle) != nullptr) return 0;
  if (gesher::IsElfHandle(handle)) {
    bool last = false;
    {
      std::lock_guard<std::mutex> lock(gesher::g_elf_mutex);
      auto it = gesher::ElfHandles().find(handle);
      if (it != gesher::ElfHandles().end() && --it->second == 0) {
        gesher::ElfHandles().erase(it);
        last = true;
      }
    }
    if (last) {
      const gesher_elf_dlopen_ops* ops = gesher::g_elf_ops.load();
      if (ops != nullptr && ops->close != nullptr) ops->close(handle);
    }
    return 0;
  }
  gesher::HostDlcloseFn fn = gesher::HostDlclose();
  if (fn == nullptr) {
    gesher::g_last_error = "dlclose: host dynamic linker unavailable";
    gesher::g_has_error = true;
    return -1;
  }
  int result = fn(handle);
  if (result != 0) {
    gesher::g_last_error = gesher::HostDlError("dlclose failed");
    gesher::g_has_error = true;
  }
  return result;
}

char* dlerror(void) {
  if (!gesher::g_has_error) return nullptr;
  gesher::g_has_error = false;
  return gesher::g_last_error.data();
}

int dladdr(const void* addr, Dl_info* info) {
  gesher::HostDladdrFn fn = gesher::HostDladdr();
  if (fn == nullptr) return 0;
  gesher::HostDlInfo host{};
  int result = fn(addr, &host);
  if (result == 0) return 0;
  info->dli_fname = host.dli_fname;
  info->dli_fbase = host.dli_fbase;
  info->dli_sname = host.dli_sname;
  info->dli_saddr = host.dli_saddr;
  return result;
}

}  // extern "C"
