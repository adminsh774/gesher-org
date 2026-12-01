// gesher-base: dlopen/dlsym on Darwin. Builtin libraries and ELF
// handles work as on Win32 (the ELF loader registers its ops); anything
// else goes to the host dynamic linker with flags translated.
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

}  // namespace
}  // namespace gesher

extern "C" {

void gesher_set_elf_dlopen(const gesher_elf_dlopen_ops* ops) { gesher::g_elf_ops.store(ops); }

void gesher_register_builtin_library(const char* name, const gesher_builtin_symbol* symbols,
                                     size_t count) {
  std::lock_guard<std::mutex> lock(gesher::g_builtins_mutex);
  gesher::Builtins().push_back(new gesher::BuiltinLibrary{name, symbols, count});
}

void* dlopen(const char* filename, int flags) {
  using Fn = void* (*)(const char*, int);
  static Fn fn = gesher::host::Resolve<Fn>("dlopen");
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
    using ErrorFn = char* (*)();
    static ErrorFn error_fn = gesher::host::Resolve<ErrorFn>("dlerror");
    const char* host_error = error_fn();
    gesher::g_last_error = host_error != nullptr ? host_error : "dlopen failed";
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
  using Fn = void* (*)(void*, const char*);
  static Fn fn = gesher::host::Resolve<Fn>("dlsym");
  void* host_handle = handle;
  if (handle == RTLD_DEFAULT) {
    host_handle = reinterpret_cast<void*>(-2);  // Darwin RTLD_DEFAULT
  } else if (handle == RTLD_NEXT) {
    host_handle = reinterpret_cast<void*>(-1);  // Darwin RTLD_NEXT
  }
  void* address = fn(host_handle, symbol);
  if (address == nullptr) {
    using ErrorFn = char* (*)();
    static ErrorFn error_fn = gesher::host::Resolve<ErrorFn>("dlerror");
    const char* host_error = error_fn();
    gesher::g_last_error = host_error != nullptr ? host_error : "dlsym failed";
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
  using Fn = int (*)(void*);
  static Fn fn = gesher::host::Resolve<Fn>("dlclose");
  int result = fn(handle);
  if (result != 0) {
    using ErrorFn = char* (*)();
    static ErrorFn error_fn = gesher::host::Resolve<ErrorFn>("dlerror");
    const char* host_error = error_fn();
    gesher::g_last_error = host_error != nullptr ? host_error : "dlclose failed";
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
  struct HostDlInfo {
    const char* dli_fname;
    void* dli_fbase;
    const char* dli_sname;
    void* dli_saddr;
  };
  using Fn = int (*)(const void*, HostDlInfo*);
  static Fn fn = gesher::host::Resolve<Fn>("dladdr");
  HostDlInfo host{};
  int result = fn(addr, &host);
  if (result == 0) return 0;
  info->dli_fname = host.dli_fname;
  info->dli_fbase = host.dli_fbase;
  info->dli_sname = host.dli_sname;
  info->dli_saddr = host.dli_saddr;
  return result;
}

}  // extern "C"
