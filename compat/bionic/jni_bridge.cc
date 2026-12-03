// gesher: JNI for the Android .so files the ELF loader loads (phase 6).
//
// ART's host path for System.loadLibrary / System.load is libnativeloader's
// OpenNativeLibrary, which calls plain dlopen, then dlsym for JNI_OnLoad and
// for each Java_* native (art/libnativeloader/native_loader.cpp,
// art/runtime/jni/java_vm_ext.cc). gesher-base's dlopen hands ELF files to the
// loader registered here (<gesher/elf_dlopen.h>), which loads them with
// compat/elf and the bionic shim. Everything ART gets back from dlsym is
// bridged:
//
//  - JNI_OnLoad / JNI_OnUnload: ART calls them with the Microsoft ABI (as for
//    its built-in libraries, docs/decisions/0011); a small stub calls the
//    .so's System V function, passing it the proxy JavaVM below.
//  - Java_*: ART enters natives with the System V ABI already (JNICALL,
//    docs/decisions/0006), so the .so's function is called as it is, through
//    a stub that swaps the JNIEnv* argument for the proxy JNIEnv below and
//    sets the thread up for loaded code first (SetupThreadTls, ADR 0014).
//    Functions the .so registers with RegisterNatives get the same stub.
//
// The .so calls back through the JNIEnv and JavaVM function tables with the
// System V ABI, but ART's tables are Microsoft ABI (built by the same compiler
// as their Gesher callers, docs/decisions/0011). So the .so never sees ART's
// JNIEnv: it gets a per-thread proxy whose table holds System V functions that
// forward to the real JNIEnv's table, and a proxy JavaVM likewise. The
// variadic Call*Method/NewObject entry points are assembly trampolines on
// x86-64 (native va_list forms on Darwin arm64) that build a System V
// va_list (shim_internal.h) and call the va_list forms; those
// read the arguments by the method's parameter types (recorded from
// GetMethodID's signature, else found by reflection) into a jvalue array and
// call ART's Call*MethodA.
//
// A @CriticalNative method gets no JNIEnv; the entry stub only replaces its
// first argument when that is this thread's JNIEnv.

#include "jni_bridge.h"
#include "extra_bionic.h"
#include "shim_internal.h"

#include <gesher/arm64_runtime.h>
#include <gesher/art_shim.h>
#include <gesher/art_symbol_layer.h>
#include <gesher/bionic_shim.h>
#include <gesher/elf_dlopen.h>
#include <gesher/elf_loader.h>
#include <dlfcn.h>
#include <elf.h>

#include <jni.h>
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>
#endif
#if defined(__APPLE__) && defined(__aarch64__)
#include "jit_toggle.h"  // F32 toggle service + stub arena registration
#endif

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>
// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif

namespace elf = gesher::elf;

// ART's LoadClass hook (runtime/class_linker.cc, patches/art/0800): the
// stand-in libart.so's LoadClass once an app's packer needs it (ADR 0086).
extern "C" std::atomic<void*> gesher_art_load_class_hook;
// ART's JNIEnv table and its override (runtime/jni/jni_env_ext.cc,
// patches/art/0801).
extern "C" const JNINativeInterface* gesher_art_jni_function_table();
extern "C" void gesher_art_set_jni_table_override(const JNINativeInterface* table);
// Runtime's verifier controls and OatHeader::kOatVersion (runtime/runtime.cc,
// patches/art/0802) for the arm64 stand-in's functions. They act only on this
// process's Runtime: false or -1 for any other pointer.
extern "C" bool gesher_art_runtime_disable_verifier(void* runtime);
extern "C" int gesher_art_runtime_verification(const void* runtime);
extern "C" const uint8_t* gesher_art_oat_version();
extern "C" void* gesher_art_runtime_current();
// ART's DexFileLoader::OpenCommon hook and the function itself, System V
// (libdexfile/dex/dex_file_loader.cc, patches/art/0803).
extern "C" std::atomic<void*> gesher_art_open_common_hook;
#if defined(__x86_64__)
#define ART_OPEN_COMMON_ABI __attribute__((sysv_abi))
#else
#define ART_OPEN_COMMON_ABI
#endif
extern "C" ART_OPEN_COMMON_ABI void gesher_art_dex_file_loader_open_common(
    void* result, void* container, const uint8_t* base, size_t size, const void* location,
    uint64_t location_checksum, const void* oat_dex_file, uint64_t verify, uint64_t verify_checksum,
    void* error_msg, void* error_code);
using gesher::bionic::NextFp;
using gesher::bionic::NextGp;
using gesher::bionic::SysvVaList;

#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#elif defined(__aarch64__)
#define SYSV
#else
#define SYSV
#endif

extern "C" {
// Assembly, below.
void gesher_jni_native_entry();
// The guest (arm64) native entry: like gesher_jni_native_entry but sets the
// thread's guest mode first (ADR 0047).
void gesher_jni_native_entry_guest();
// Called by gesher_jni_native_entry (Microsoft ABI): the JNIEnv* to pass on.
JNIEnv* gesher_jni_enter(JNIEnv* env);
// Called by gesher_jni_native_entry_guest: sets guest mode, then as above.
JNIEnv* gesher_jni_enter_guest(JNIEnv* env);
// JNI_OnLoad / JNI_OnUnload as ART calls them, plus the .so's function.
jint gesher_jni_onload_bridge(JavaVM* vm, void* reserved, void* target);
// The guest JNI_OnLoad bridge: sets guest mode and passes the guest JavaVM.
jint gesher_jni_onload_bridge_guest(JavaVM* vm, void* reserved, void* target);
}

namespace {

// --- the proxies -------------------------------------------------------------

constexpr size_t kEnvSlots = sizeof(JNINativeInterface) / sizeof(void*);
constexpr size_t kVmSlots = sizeof(JNIInvokeInterface) / sizeof(void*);
void* g_env_table[kEnvSlots];
void* g_vm_table[kVmSlots];

// Laid out like JNIEnv and JavaVM: the function table first.
//
// A proxy is known by its identity, not by its table. JNIEnv's table is the
// app's to read and, as on Android, to replace: a library that hooks JNI
// copies `functions`, patches some entries and stores the copy back into the
// JNIEnv it was given. The copy's other entries are still the proxy's, which
// are called with the same JNIEnv and must still reach the real one (Opera's
// copy sent every forwarded call back to itself until the stack overflowed).
// `tag` is the proxy's own address mixed with a constant: a real JNIEnv (ART's
// JNIEnvExt, larger than a ProxyEnv) holds its runtime pointers there.
struct ProxyEnv {
  static constexpr uintptr_t kTagKey = 0x6745736865724a4eull;  // "NJreheSg"
  ProxyEnv(void* const* table, bool is_guest)
      : functions(table), real(nullptr),
        tag(reinterpret_cast<uintptr_t>(this) ^ kTagKey), guest(is_guest) {}
  ProxyEnv(const ProxyEnv&) = delete;
  ProxyEnv& operator=(const ProxyEnv&) = delete;
  void* const* functions;
  JNIEnv* real;
  const uintptr_t tag;
  const bool guest;
};

// Whether `env` is one of this layer's proxies (of any thread), whatever table
// it holds now.
bool IsProxy(JNIEnv* env) {
  auto* proxy = reinterpret_cast<ProxyEnv*>(env);
  return env != nullptr && proxy->tag == (reinterpret_cast<uintptr_t>(env) ^ ProxyEnv::kTagKey);
}
struct ProxyVm {
  void* const* functions;
};

ProxyVm g_vm{g_vm_table};
std::atomic<JavaVM*> g_real_vm{nullptr};
thread_local ProxyEnv t_env{g_env_table, false};

// --- guest (arm64) proxy tables (ADR 0047) -----------------------------------
// A guest .so calls through its JNIEnv/JavaVM function tables with AAPCS64, and
// executes the entries as guest code; so a guest gets tables whose every slot is
// a guest trampoline (gesher::arm64::BindHostFunction) into the same System V
// host entries an x86-64 .so calls directly. A guest is handed its own proxies,
// t_env_guest and g_vm_guest, whose tables are the guest ones; both proxies
// wrap the same real JNIEnv, so a thread can serve guest and host natives in
// any nesting. The host entries tell which one called them from the proxy
// they get (IsGuestEnv / IsGuestVm). x86-64 libraries' path is unchanged.
void* g_env_table_guest[kEnvSlots];
void* g_vm_table_guest[kVmSlots];
ProxyVm g_vm_guest{g_vm_table_guest};
thread_local ProxyEnv t_env_guest{g_env_table_guest, true};
// Whether this thread last entered a guest (only for JNI_GetCreatedJavaVMs,
// which has no proxy argument to tell by).
thread_local bool t_guest_mode = false;
std::once_flag g_guest_tables_once;
bool g_guest_tables_ok = false;

bool IsGuestEnv(JNIEnv* env) {
  return IsProxy(env) && reinterpret_cast<ProxyEnv*>(env)->guest;
}
bool IsGuestVm(JavaVM* vm) { return vm == reinterpret_cast<JavaVM*>(&g_vm_guest); }

// The JNIEnv slots that take a va_list (below, after GESHER_JNI_TYPES).
void RegisterVaListSlots();

void BuildGuestTables() {
  std::call_once(g_guest_tables_once, [] {
    if (!gesher::arm64::EnsureLoaded()) return;
    RegisterVaListSlots();
    for (size_t i = 0; i < kEnvSlots; ++i) {
      g_env_table_guest[i] =
          g_env_table[i] ? gesher::arm64::BindHostFunction(g_env_table[i]) : nullptr;
    }
    for (size_t i = 0; i < kVmSlots; ++i) {
      g_vm_table_guest[i] =
          g_vm_table[i] ? gesher::arm64::BindHostFunction(g_vm_table[i]) : nullptr;
    }
    g_guest_tables_ok = true;
  });
}

JavaVM* ProxyVmPtr() { return reinterpret_cast<JavaVM*>(&g_vm); }

JavaVM* GuestVmPtr() {
  BuildGuestTables();
  return g_guest_tables_ok ? reinterpret_cast<JavaVM*>(&g_vm_guest) : ProxyVmPtr();
}

// The proxy JavaVM for the side `guest` says.
JavaVM* VmFor(bool guest) { return guest ? GuestVmPtr() : ProxyVmPtr(); }

JavaVM* RealVm() {
  JavaVM* vm = g_real_vm.load(std::memory_order_acquire);
  if (vm == nullptr) {
    jsize n = 0;
    if (JNI_GetCreatedJavaVMs(&vm, 1, &n) != JNI_OK || n < 1) return nullptr;
    g_real_vm.store(vm, std::memory_order_release);
  }
  return vm;
}

// Loaded code may use initial-exec TLS through %fs:0 (ADR 0014): the thread
// needs its bionic TLS block before it enters the .so.
void EnsureThread() {
  gesher::bionic::EnterLoadedCode();
}

JNIEnv* Wrap(JNIEnv* real) {
  if (real == nullptr) return nullptr;
  // A proxy never wraps a proxy (its own forwarding would reach itself).
  if (IsProxy(real)) real = reinterpret_cast<ProxyEnv*>(real)->real;
  t_env.real = real;
  return reinterpret_cast<JNIEnv*>(&t_env);
}

// The guest's proxy for `real`: the same real JNIEnv behind the guest table.
JNIEnv* WrapGuest(JNIEnv* real) {
  if (real == nullptr) return nullptr;
  BuildGuestTables();
  if (!g_guest_tables_ok) return Wrap(real);
  if (IsProxy(real)) real = reinterpret_cast<ProxyEnv*>(real)->real;
  t_env.real = real;
  t_env_guest.real = real;
  return reinterpret_cast<JNIEnv*>(&t_env_guest);
}

JNIEnv* WrapFor(bool guest, JNIEnv* real) { return guest ? WrapGuest(real) : Wrap(real); }

// The real JNIEnv of a proxy; ART's own JNIEnv as it is (a packer's loaded code
// calls ART's table with it, through InstallCallerAbiJniTable's stubs).
inline JNIEnv* Real(JNIEnv* env) {
  return IsProxy(env) ? reinterpret_cast<ProxyEnv*>(env)->real : env;
}

// --- stubs ---------------------------------------------------------------------

std::mutex g_stub_mutex;
uint8_t* g_stub_page = nullptr;
size_t g_stub_used = 0;
constexpr size_t kStubSize = 32;
#if !(defined(__APPLE__) && defined(__aarch64__))
constexpr size_t kStubPageSize = 0x10000;  // the stub-page path; Apple silicon uses the arena below
#endif
#if defined(__APPLE__) && defined(__aarch64__)
// Apple silicon grants executable anonymous memory only through MAP_JIT, and
// an allow-jit process may hold a single MAP_JIT region, so the stubs live
// in one arena mapped once and bump-allocated (16 MiB = 524288 stubs;
// untouched pages stay uncommitted). The region is execute-only except
// inside a write section of the F32 toggle service (gesher::ScopedJitWrite),
// which owns the per-thread pthread_jit_write_protect_np toggle for every
// MAP_JIT region in the process; other threads keep executing stubs safely.
// The arena registers with the mman layer's mapping registry at creation
// (gesher_register_jit_region) so the service's live-region count includes
// it even in a process with no ART JIT region.
// Slots are never reclaimed on library unload (a stub may be executing on
// another thread; reclaim would need quiescence tracking) - the cap is
// cumulative, with high-water logs at 75% and 90%.
//
// COEXISTENCE: ART's JIT code cache is a second MAP_JIT region in this
// process (the mman shim turns ART's RWX request into one). The F28
// probe passed on unentitled CI (both regions, both orders, cross-thread,
// real stub), so coexistence is settled; whether macOS enforces one
// MAP_JIT region per process on a signed build is carried to the
// signed-build check under F32. If that check shows enforcement, the fix
// is a shared arena service both components allocate from - not a
// stub-local change. Until then the errno log below makes a second-region
// failure diagnosable instead of silently breaking every JNI native.
constexpr size_t kStubArenaSize = 16 * 1024 * 1024;
#endif
std::unordered_map<void*, void*> g_native_stubs;  // under g_stub_mutex
std::unordered_map<void*, void*> g_onload_stubs;  // under g_stub_mutex

// `mov <reg>, imm64(ctx); mov rax, imm64(entry); jmp rax`. `rex` and `op`
// encode `mov <reg>, imm64`: 49 BB is r11, 49 B8 is r8. On Apple silicon the
// stubs live in the MAP_JIT arena above: the slot fill and the icache flush
// run inside a gesher::ScopedJitWrite section of the F32 toggle service, so
// no thread can execute a half-written slot and an emit nested inside ART's
// code-cache write section cannot restore EXECUTE under it.
void* EmitStubLocked(uint8_t rex, uint8_t op, void* ctx, void* entry) {
#if defined(__APPLE__) && defined(__aarch64__)
  if (g_stub_page == nullptr) {
    void* arena = mmap(nullptr, kStubArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    if (arena == MAP_FAILED) {
      std::fprintf(stderr, "gesher: JNI stub MAP_JIT arena mmap failed: %s\n",
                   std::strerror(errno));
      return nullptr;
    }
    // Register the arena with the mman layer's registry (idempotent:
    // the shim's mmap registers RWX anonymous mappings already). The
    // toggle service's live-region count syncs from that registry, so
    // this - not a bare count bump - is what keeps the arena counted
    // in a process with no ART JIT region. An unregistered arena's
    // stub writes would fault, so fail the emit instead.
    if (gesher_register_jit_region(arena, kStubArenaSize) != 0) {
      std::fprintf(stderr, "gesher: JNI stub arena registration failed: %s\n",
                   std::strerror(errno));
      munmap(arena, kStubArenaSize);
      return nullptr;
    }
    g_stub_page = static_cast<uint8_t*>(arena);
    g_stub_used = 0;
  }
  if (g_stub_used + kStubSize > kStubArenaSize) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      std::fprintf(stderr, "gesher: JNI stub arena exhausted (%zu stubs)\n",
                   kStubArenaSize / kStubSize);
    }
    return nullptr;
  }
  uint8_t* p = g_stub_page + g_stub_used;
  uint64_t c = reinterpret_cast<uint64_t>(ctx), e = reinterpret_cast<uint64_t>(entry);
  (void)rex;
  uint32_t insns[4];
  if (op == 0xB8) {
    // OnLoad stub: pass ctx in x2 (3rd arg for gesher_jni_onload_bridge)
    insns[0] = 0x58000082u;  // ldr x2, [pc, #16] -> ctx
    insns[1] = 0x580000B0u;  // ldr x16, [pc, #20] -> entry
    insns[2] = 0xD61F0200u;  // br x16
    insns[3] = 0xD503201Fu;  // nop
  } else {
    // Native stub: pass ctx in x16 for gesher_jni_native_entry
    insns[0] = 0x58000090u;  // ldr x16, [pc, #16] -> ctx
    insns[1] = 0x580000B1u;  // ldr x17, [pc, #20] -> entry
    insns[2] = 0xD61F0220u;  // br x17
    insns[3] = 0xD503201Fu;  // nop
  }
  {
    // Depth-counted through the one toggle service: only the outermost
    // section flips this thread's MAP_JIT regions, so an emit inside
    // ART's open code-cache section leaves it writable. The icache
    // flush stays inside the section, before EXECUTE is restored.
    gesher::ScopedJitWrite write;
    std::memcpy(p, insns, sizeof(insns));
    std::memcpy(p + 16, &c, 8);
    std::memcpy(p + 24, &e, 8);
    sys_icache_invalidate(p, kStubSize);
  }
  g_stub_used += kStubSize;
  const size_t stub_count = g_stub_used / kStubSize;
  const size_t stub_capacity = kStubArenaSize / kStubSize;
  const size_t threshold_pct =
      stub_count == stub_capacity * 9 / 10 ? 90 : stub_count == stub_capacity * 3 / 4 ? 75 : 0;
  if (threshold_pct != 0) {
    std::fprintf(stderr, "gesher: JNI stub arena at %zu%% (%zu stubs)\n", threshold_pct,
                 g_stub_used / kStubSize);
  }
  return p;
#else
  if (g_stub_page == nullptr || g_stub_used + kStubSize > kStubPageSize) {
#if defined(_WIN32)
    g_stub_page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kStubPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#else
    void* page = mmap(nullptr, kStubPageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_stub_page = page == MAP_FAILED ? nullptr : static_cast<uint8_t*>(page);
#endif
    if (g_stub_page == nullptr) {
      std::fprintf(stderr, "gesher: JNI stub page allocation failed\n");
      return nullptr;
    }
    g_stub_used = 0;
  }
#if defined(__APPLE__)
  // Intel Mac only (Apple silicon takes the MAP_JIT arena branch above;
  // Intel is unsupported - Apple Silicon only - but keep the pre-L10
  // write-enable toggle so this path does not silently regress).
  if (mprotect(g_stub_page, kStubPageSize, PROT_READ | PROT_WRITE) != 0) {
    std::fprintf(stderr, "gesher: JNI stub page write-enable failed: %s\n",
                 std::strerror(errno));
    return nullptr;
  }
#endif
  uint8_t* p = g_stub_page + g_stub_used;
  uint64_t c = reinterpret_cast<uint64_t>(ctx), e = reinterpret_cast<uint64_t>(entry);
#if defined(__x86_64__)
  p[0] = rex;
  p[1] = op;
  std::memcpy(p + 2, &c, 8);
  p[10] = 0x48;
  p[11] = 0xB8;  // mov rax, imm64
  std::memcpy(p + 12, &e, 8);
  p[20] = 0xFF;
  p[21] = 0xE0;  // jmp rax
#elif defined(__aarch64__)
  (void)rex;
  uint32_t insns[4];
  if (op == 0xB8) {
    // OnLoad stub: pass ctx in x2 (3rd arg for gesher_jni_onload_bridge)
    insns[0] = 0x58000082u;  // ldr x2, [pc, #16] -> ctx
    insns[1] = 0x580000B0u;  // ldr x16, [pc, #20] -> entry
    insns[2] = 0xD61F0200u;  // br x16
    insns[3] = 0xD503201Fu;  // nop
  } else {
    // Native stub: pass ctx in x16 for gesher_jni_native_entry
    insns[0] = 0x58000090u;  // ldr x16, [pc, #16] -> ctx
    insns[1] = 0x580000B1u;  // ldr x17, [pc, #20] -> entry
    insns[2] = 0xD61F0220u;  // br x17
    insns[3] = 0xD503201Fu;  // nop
  }
  std::memcpy(p, insns, sizeof(insns));
  std::memcpy(p + 16, &c, 8);
  std::memcpy(p + 24, &e, 8);
#endif
#if defined(_WIN32)
  FlushInstructionCache(GetCurrentProcess(), p, kStubSize);
#elif defined(__APPLE__)
  sys_icache_invalidate(p, kStubSize);
#else
  __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + kStubSize));
#endif
#if defined(__APPLE__)
  if (mprotect(g_stub_page, kStubPageSize, PROT_READ | PROT_EXEC) != 0) {
    std::fprintf(stderr, "gesher: JNI stub page execute-restore failed: %s\n",
                 std::strerror(errno));
    return nullptr;
  }
#endif
  g_stub_used += kStubSize;
  return p;
#endif
}

// The System V entry ART calls for the .so's native `fn`. For a guest (arm64)
// native, the entry sets the thread's guest mode, swaps ART's JNIEnv for the
// guest proxy, and enters the guest through a host_entry stub (ADR 0047).
void* NativeEntry(void* fn) {
  if (fn == nullptr) return nullptr;
  std::lock_guard<std::mutex> lock(g_stub_mutex);
  void*& stub = g_native_stubs[fn];
  if (stub == nullptr) {
    if (gesher::arm64::IsGuestCode(fn)) {
      void* he = gesher::arm64::HostEntry(fn);
      stub = EmitStubLocked(0x49, 0xBB, he, reinterpret_cast<void*>(&gesher_jni_native_entry_guest));
    } else {
      stub = EmitStubLocked(0x49, 0xBB, fn, reinterpret_cast<void*>(&gesher_jni_native_entry));
    }
  }
  return stub;
}

// The Microsoft ABI JNI_OnLoad (or JNI_OnUnload) ART calls for the .so's `fn`.
void* OnLoadEntry(void* fn) {
  std::lock_guard<std::mutex> lock(g_stub_mutex);
  void*& stub = g_onload_stubs[fn];
  if (stub == nullptr) {
    if (gesher::arm64::IsGuestCode(fn)) {
      void* he = gesher::arm64::HostEntry(fn);
      stub = EmitStubLocked(0x49, 0xB8, he,
                            reinterpret_cast<void*>(&gesher_jni_onload_bridge_guest));
    } else {
      stub = EmitStubLocked(0x49, 0xB8, fn, reinterpret_cast<void*>(&gesher_jni_onload_bridge));
    }
  }
  return stub;
}

// A library's code was withdrawn (the loader's unload observer, under its
// lock). No stub may outlive the function address it was made for: the entry
// a guest stub jumps to is recycled with the library's translation, and the
// next library mapped there may be of the other architecture. The stub bytes
// stay (ART may still hold a pointer it will never call again); only the
// lookup forgets them.
void ForgetCodeStubs(const void* base, size_t size) {
  const uintptr_t first = reinterpret_cast<uintptr_t>(base);
  std::lock_guard<std::mutex> lock(g_stub_mutex);
  for (auto* stubs : {&g_native_stubs, &g_onload_stubs}) {
    std::erase_if(*stubs, [first, size](const auto& entry) {
      return reinterpret_cast<uintptr_t>(entry.first) - first < size;
    });
  }
}

// --- parameter types, for the va_list forms ------------------------------------

// One character per parameter: Z B C S I J F D, or L for a reference.
std::shared_mutex g_kinds_mutex;
std::unordered_map<jmethodID, std::string> g_kinds;

std::string KindsOfSignature(const char* sig) {
  std::string out;
  if (sig == nullptr || *sig != '(') return out;
  for (const char* p = sig + 1; *p != '\0' && *p != ')'; ++p) {
    if (*p == '[' || *p == 'L') {
      while (*p == '[') ++p;
      if (*p == 'L') {
        while (*p != '\0' && *p != ';') ++p;
      }
      if (*p == '\0') break;
      out += 'L';
    } else {
      out += *p;
    }
  }
  return out;
}

void Remember(jmethodID mid, const char* sig) {
  if (mid == nullptr) return;
  std::string kinds = KindsOfSignature(sig);
  std::unique_lock<std::shared_mutex> lock(g_kinds_mutex);
  g_kinds[mid] = std::move(kinds);
}

// For a jmethodID that did not come through the proxy's GetMethodID (from
// FromReflectedMethod, say): Executable.getParameterTypes().
std::string KindsByReflection(JNIEnv* r, jmethodID mid, jclass cls, jobject obj,
                              bool is_static) {
  std::string out;
  jclass own = nullptr;
  if (cls == nullptr && obj != nullptr) cls = own = r->GetObjectClass(obj);
  jobject method = r->ToReflectedMethod(cls, mid, is_static ? JNI_TRUE : JNI_FALSE);
  jclass executable = r->FindClass("java/lang/reflect/Executable");
  jclass klass = r->FindClass("java/lang/Class");
  if (method != nullptr && executable != nullptr && klass != nullptr) {
    jmethodID get_types =
        r->GetMethodID(executable, "getParameterTypes", "()[Ljava/lang/Class;");
    jmethodID get_name = r->GetMethodID(klass, "getName", "()Ljava/lang/String;");
    auto types = static_cast<jobjectArray>(r->CallObjectMethodA(method, get_types, nullptr));
    jsize n = types != nullptr ? r->GetArrayLength(types) : 0;
    for (jsize i = 0; i < n; ++i) {
      jobject type = r->GetObjectArrayElement(types, i);
      auto name = static_cast<jstring>(r->CallObjectMethodA(type, get_name, nullptr));
      const char* s = name != nullptr ? r->GetStringUTFChars(name, nullptr) : nullptr;
      char kind = 'L';
      if (s != nullptr) {
        static const struct {
          const char* name;
          char kind;
        } kPrimitives[] = {{"boolean", 'Z'}, {"byte", 'B'}, {"char", 'C'}, {"short", 'S'},
                           {"int", 'I'},     {"long", 'J'}, {"float", 'F'}, {"double", 'D'}};
        for (const auto& p : kPrimitives) {
          if (std::strcmp(s, p.name) == 0) kind = p.kind;
        }
        r->ReleaseStringUTFChars(name, s);
      }
      out += kind;
      r->DeleteLocalRef(name);
      r->DeleteLocalRef(type);
    }
    r->DeleteLocalRef(types);
  }
  if (r->ExceptionCheck()) {
    std::fprintf(stderr, "gesher jni: cannot find the parameter types of a jmethodID\n");
    r->ExceptionDescribe();
    r->ExceptionClear();
  }
  r->DeleteLocalRef(method);
  r->DeleteLocalRef(executable);
  r->DeleteLocalRef(klass);
  r->DeleteLocalRef(own);
  return out;
}

std::string Kinds(JNIEnv* r, jmethodID mid, jclass cls, jobject obj, bool is_static) {
  {
    std::shared_lock<std::shared_mutex> lock(g_kinds_mutex);
    auto it = g_kinds.find(mid);
    if (it != g_kinds.end()) return it->second;
  }
  std::string kinds = KindsByReflection(r, mid, cls, obj, is_static);
  std::unique_lock<std::shared_mutex> lock(g_kinds_mutex);
  g_kinds[mid] = kinds;
  return kinds;
}

// The .so's variable arguments as a jvalue array.
class Args {
 public:
  Args(const std::string& kinds, SysvVaList* ap)
      : overflow_(kinds.size() > kInlineArguments ? kinds.size() + 1 : 0) {
    Walk(kinds, ap);
  }
#if defined(__APPLE__)
  // The guest passes its own AAPCS64 __va_list; convert it to the tagged
  // SysvVaList the walk consumes (shim_internal.h). The conversion storage
  // lives for this constructor only; the walk finishes here.
  Args(const std::string& kinds, gesher::bionic::Aapcs64VaList* ap_in)
      : overflow_(kinds.size() > kInlineArguments ? kinds.size() + 1 : 0) {
    GESHER_VA_PROLOGUE(ap_in);
    Walk(kinds, ap);
  }
#endif
  const jvalue* data() const { return overflow_.empty() ? inline_ : overflow_.data(); }

 private:
  void Walk(const std::string& kinds, SysvVaList* ap) {
    jvalue* values = Values(kinds);
    for (size_t i = 0; i < kinds.size(); ++i) {
      jvalue& v = values[i];
      switch (kinds[i]) {
        case 'Z': v.z = static_cast<jboolean>(NextGp(ap)); break;
        case 'B': v.b = static_cast<jbyte>(NextGp(ap)); break;
        case 'C': v.c = static_cast<jchar>(NextGp(ap)); break;
        case 'S': v.s = static_cast<jshort>(NextGp(ap)); break;
        case 'I': v.i = static_cast<jint>(NextGp(ap)); break;
        case 'J': v.j = static_cast<jlong>(NextGp(ap)); break;
        case 'F': v.f = static_cast<jfloat>(NextFp(ap)); break;  // promoted to double
        case 'D': v.d = NextFp(ap); break;
        default: v.l = reinterpret_cast<jobject>(NextGp(ap)); break;
      }
    }
  }

  // Keep small JNI callbacks' storage on this call's stack, so nested
  // Java/native callbacks cannot overwrite an outer call.
  // Retain the zeroed spare slot and union bytes of the vector-backed path.
  jvalue* Values(const std::string& kinds) {
    jvalue* values = overflow_.empty() ? inline_ : overflow_.data();
    if (overflow_.empty()) std::memset(values, 0, (kinds.size() + 1) * sizeof(jvalue));
    return values;
  }

  static constexpr size_t kInlineArguments = 16;
  jvalue inline_[kInlineArguments + 1];
  std::vector<jvalue> overflow_;
};

// --- the System V JNIEnv table ---------------------------------------------------

// A function with no varargs: forwarded as it is to the real JNIEnv.
template <auto M>
struct Fwd;
template <class R, class... A, R (*JNINativeInterface::*M)(JNIEnv*, A...)>
struct Fwd<M> {
  static R SYSV Call(JNIEnv* env, A... args) {
    JNIEnv* r = Real(env);
    return (r->functions->*M)(r, args...);
  }
};

jmethodID SYSV GetMethodIDSysv(JNIEnv* env, jclass c, const char* name, const char* sig) {
  JNIEnv* r = Real(env);
  jmethodID mid = r->functions->GetMethodID(r, c, name, sig);
  Remember(mid, sig);
  return mid;
}

jmethodID SYSV GetStaticMethodIDSysv(JNIEnv* env, jclass c, const char* name, const char* sig) {
  JNIEnv* r = Real(env);
  jmethodID mid = r->functions->GetStaticMethodID(r, c, name, sig);
  Remember(mid, sig);
  return mid;
}

jint SYSV GetJavaVMSysv(JNIEnv* env, JavaVM** vm) {
  JNIEnv* r = Real(env);
  JavaVM* real = nullptr;
  jint rc = r->functions->GetJavaVM(r, &real);
  if (rc == JNI_OK) {
    g_real_vm.store(real, std::memory_order_release);
    *vm = VmFor(IsGuestEnv(env));
  }
  return rc;
}

jint SYSV RegisterNativesSysv(JNIEnv* env, jclass c, const JNINativeMethod* methods, jint n) {
  JNIEnv* r = Real(env);
  std::vector<JNINativeMethod> entries(methods, methods + (n > 0 ? n : 0));
  for (JNINativeMethod& m : entries) m.fnPtr = NativeEntry(m.fnPtr);
  return r->functions->RegisterNatives(r, c, entries.data(), n);
}

// --- the System V JavaVM table ---------------------------------------------------

jint SYSV DestroyJavaVMSysv(JavaVM*) {
  JavaVM* vm = RealVm();
  return vm->functions->DestroyJavaVM(vm);
}

jint SYSV AttachCurrentThreadSysv(JavaVM* proxy, JNIEnv** penv, void* args) {
  EnsureThread();
  JavaVM* vm = RealVm();
  JNIEnv* env = nullptr;
  jint rc = vm->functions->AttachCurrentThread(vm, &env, args);
  if (penv != nullptr) *penv = rc == JNI_OK ? WrapFor(IsGuestVm(proxy), env) : nullptr;
  return rc;
}

jint SYSV AttachCurrentThreadAsDaemonSysv(JavaVM* proxy, JNIEnv** penv, void* args) {
  EnsureThread();
  JavaVM* vm = RealVm();
  JNIEnv* env = nullptr;
  jint rc = vm->functions->AttachCurrentThreadAsDaemon(vm, &env, args);
  if (penv != nullptr) *penv = rc == JNI_OK ? WrapFor(IsGuestVm(proxy), env) : nullptr;
  return rc;
}

jint SYSV DetachCurrentThreadSysv(JavaVM*) {
  JavaVM* vm = RealVm();
  jint rc = vm->functions->DetachCurrentThread(vm);
  if (rc == JNI_OK) {
    t_env.real = nullptr;
    t_env_guest.real = nullptr;
  }
  return rc;
}

jint SYSV GetEnvSysv(JavaVM* proxy, void** penv, jint version) {
  // Only the JNI 1.x family has a guest ABI bridge. Reject other interfaces
  // before calling the host: a successful JVMTI GetEnv creates an environment
  // that must be disposed, and its host function table is not guest-callable.
  // Leave validation of individual JNI 1.x versions to the host VM.
  if ((version & 0xffff0000) != 0x00010000) {
    if (penv != nullptr) *penv = nullptr;
    return JNI_EVERSION;
  }
  JavaVM* vm = RealVm();
  void* env = nullptr;
  jint rc = vm->functions->GetEnv(vm, &env, version);
  if (rc == JNI_OK) {
    env = WrapFor(IsGuestVm(proxy), static_cast<JNIEnv*>(env));
  }
  if (penv != nullptr) *penv = rc == JNI_OK ? env : nullptr;
  return rc;
}

// JNI_GetCreatedJavaVMs for the .so (libnativehelper's, API 31+).
jint SYSV GetCreatedJavaVMsSysv(JavaVM** vms, jsize size, jsize* count) {
  bool have = RealVm() != nullptr;
  if (have && size > 0 && vms != nullptr) vms[0] = VmFor(t_guest_mode);
  if (count != nullptr) *count = have ? 1 : 0;
  return JNI_OK;
}

}  // namespace

// --- the va_list and variadic forms -------------------------------------------

#define GESHER_JNI_TYPES(X) \
  X(Object, jobject)        \
  X(Boolean, jboolean)      \
  X(Byte, jbyte)            \
  X(Char, jchar)            \
  X(Short, jshort)          \
  X(Int, jint)              \
  X(Long, jlong)            \
  X(Float, jfloat)          \
  X(Double, jdouble)        \
  X(Void, void)

namespace {
// The JNIEnv slots that take a va_list (Call*MethodV, NewObjectV) and its
// argument index: the guest's AAPCS64 va_list is converted when it calls them.
void RegisterVaListSlots() {
#define VA_SLOT(name, index)                                                       \
  gesher::arm64::AddVaListFunction(g_env_table[offsetof(JNINativeInterface, name) / \
                                               sizeof(void*)],                     \
                                   index);
#define VA_SLOTS(Name, T)                   \
  VA_SLOT(Call##Name##MethodV, 3)           \
  VA_SLOT(CallNonvirtual##Name##MethodV, 4) \
  VA_SLOT(CallStatic##Name##MethodV, 3)
  GESHER_JNI_TYPES(VA_SLOTS)
  VA_SLOT(NewObjectV, 3)
#undef VA_SLOTS
#undef VA_SLOT
}
}  // namespace

extern "C" {

// The argument list the V forms take: the guest's own va_list — its
// AAPCS64 __va_list on Darwin, the translator's SysvVaList elsewhere
// (VaListArg, shim_internal.h). The variadic forms are the assembly
// trampolines below on every platform; they build that list over the
// caller's argument registers and stack.
#define GESHER_JNI_AP gesher::bionic::VaListArg*

#define GESHER_JNI_VARIADIC(Name, T)                                                       \
  void gesher_jni_Call##Name##Method();                                                    \
  void gesher_jni_CallNonvirtual##Name##Method();                                          \
  void gesher_jni_CallStatic##Name##Method();

#define GESHER_JNI_DEFINE_V(Name, T)                                                       \
  T SYSV gesher_jni_Call##Name##MethodV(JNIEnv* env, jobject obj, jmethodID mid,           \
                                        GESHER_JNI_AP ap) {                                \
    JNIEnv* r = Real(env);                                                                 \
    Args args(Kinds(r, mid, nullptr, obj, false), ap);                                     \
    return r->functions->Call##Name##MethodA(r, obj, mid, args.data());                    \
  }                                                                                        \
  T SYSV gesher_jni_CallNonvirtual##Name##MethodV(JNIEnv* env, jobject obj, jclass c,      \
                                                  jmethodID mid, GESHER_JNI_AP ap) {       \
    JNIEnv* r = Real(env);                                                                 \
    Args args(Kinds(r, mid, c, obj, false), ap);                                           \
    return r->functions->CallNonvirtual##Name##MethodA(r, obj, c, mid, args.data());       \
  }                                                                                        \
  T SYSV gesher_jni_CallStatic##Name##MethodV(JNIEnv* env, jclass c, jmethodID mid,        \
                                              GESHER_JNI_AP ap) {                          \
    JNIEnv* r = Real(env);                                                                 \
    Args args(Kinds(r, mid, c, nullptr, true), ap);                                        \
    return r->functions->CallStatic##Name##MethodA(r, c, mid, args.data());                \
  }                                                                                        \
  GESHER_JNI_VARIADIC(Name, T)
GESHER_JNI_TYPES(GESHER_JNI_DEFINE_V)

jobject SYSV gesher_jni_NewObjectV(JNIEnv* env, jclass c, jmethodID mid, GESHER_JNI_AP ap) {
  JNIEnv* r = Real(env);
  Args args(Kinds(r, mid, c, nullptr, false), ap);
  return r->functions->NewObjectA(r, c, mid, args.data());
}
void gesher_jni_NewObject();

JNIEnv* gesher_jni_enter(JNIEnv* env) {
  EnsureThread();
  t_guest_mode = false;
  if (env == nullptr) return env;
  if (t_env.real == env) return reinterpret_cast<JNIEnv*>(&t_env);
  // Is it this thread's JNIEnv? A @CriticalNative method's first argument is not.
  JavaVM* vm = RealVm();
  void* current = nullptr;
  if (vm != nullptr && vm->functions->GetEnv(vm, &current, JNI_VERSION_1_6) == JNI_OK &&
      current == env) {
    return Wrap(env);
  }
  return env;
}

jint gesher_jni_onload_bridge(JavaVM* vm, void* reserved, void* target) {
  g_real_vm.store(vm, std::memory_order_release);
  EnsureThread();
  return reinterpret_cast<jint(SYSV*)(JavaVM*, void*)>(target)(ProxyVmPtr(), reserved);
}

// The guest JNI_OnLoad bridge: `target` is a host_entry stub entering the guest
// JNI_OnLoad; the thread becomes guest-serving and gets the guest JavaVM proxy.
jint gesher_jni_onload_bridge_guest(JavaVM* vm, void* reserved, void* target) {
  t_guest_mode = true;
  g_real_vm.store(vm, std::memory_order_release);
  EnsureThread();
  return reinterpret_cast<jint(SYSV*)(JavaVM*, void*)>(target)(GuestVmPtr(), reserved);
}

// The guest native entry: as gesher_jni_enter, but hands the guest its proxy
// (the guest table over the same real JNIEnv).
JNIEnv* gesher_jni_enter_guest(JNIEnv* env) {
  EnsureThread();
  t_guest_mode = true;
  if (env == nullptr) return env;
  if (t_env.real == env || t_env_guest.real == env) return WrapGuest(env);
  JavaVM* vm = RealVm();
  void* current = nullptr;
  if (vm != nullptr && vm->functions->GetEnv(vm, &current, JNI_VERSION_1_6) == JNI_OK &&
      current == env) {
    return WrapGuest(env);
  }
  return env;
}

}  // extern "C"

// The variadic entry points: K fixed arguments (env, obj or class, [class,]
// method), the va_list as argument K+1. Call/CallStatic take three fixed GP
// arguments, CallNonvirtual four, NewObject three; the list pointer goes in
// the next GP register (x3/x4 on AAPCS64, %rcx/%r8 on System V).
#if defined(__APPLE__)
#define GESHER_JNI_TRAMPOLINES(Name, T)                                                    \
  GESHER_VA_TRAMPOLINE_AAPCS64("gesher_jni_Call" #Name "Method",                           \
                               "gesher_jni_Call" #Name "MethodV", "-40", "-128", "x3")    \
  GESHER_VA_TRAMPOLINE_AAPCS64("gesher_jni_CallNonvirtual" #Name "Method",                 \
                               "gesher_jni_CallNonvirtual" #Name "MethodV", "-32",        \
                               "-128", "x4")                                              \
  GESHER_VA_TRAMPOLINE_AAPCS64("gesher_jni_CallStatic" #Name "Method",                     \
                               "gesher_jni_CallStatic" #Name "MethodV", "-40", "-128",    \
                               "x3")
asm(".text\n" GESHER_JNI_TYPES(GESHER_JNI_TRAMPOLINES)
    GESHER_VA_TRAMPOLINE_AAPCS64("gesher_jni_NewObject", "gesher_jni_NewObjectV", "-40", "-128",
                                 "x3"));
#else
#define GESHER_JNI_TRAMPOLINES(Name, T)                                                    \
  GESHER_VA_TRAMPOLINE("gesher_jni_Call" #Name "Method", "gesher_jni_Call" #Name "MethodV", \
                       "24", "%rcx")                                                       \
  GESHER_VA_TRAMPOLINE("gesher_jni_CallNonvirtual" #Name "Method",                         \
                       "gesher_jni_CallNonvirtual" #Name "MethodV", "32", "%r8")           \
  GESHER_VA_TRAMPOLINE("gesher_jni_CallStatic" #Name "Method",                             \
                       "gesher_jni_CallStatic" #Name "MethodV", "24", "%rcx")
asm(".text\n"
    GESHER_JNI_TYPES(GESHER_JNI_TRAMPOLINES)
    GESHER_VA_TRAMPOLINE("gesher_jni_NewObject", "gesher_jni_NewObjectV", "24", "%rcx"));
#endif

// The entry of every native in a loaded .so: ART calls it (System V) through a
// stub that put the .so's function in %r11. The argument registers are saved,
// gesher_jni_enter (Microsoft ABI) sets the thread up and maps %rdi, ART's
// JNIEnv*, to the proxy; then the registers are restored and the .so's
// function is jumped to with the caller's stack arguments where they were.
// On entry %rsp is 8 mod 16; after the push and 224 bytes it is 16-aligned.
// The same body for the host entry (calls gesher_jni_enter) and the guest entry
// (calls gesher_jni_enter_guest, which sets the thread's guest mode).
// Mach-O prefixes C symbols with an underscore; ELF and PE do not.
#if defined(__APPLE__)
#define GESHER_ASM_SYM(name) "_" name
#else
#define GESHER_ASM_SYM(name) name
#endif
#if defined(__x86_64__)
#define GESHER_JNI_NATIVE_ENTRY(NAME, ENTER)                   \
  ".globl " GESHER_ASM_SYM(NAME) "\n"                          \
  ".p2align 4\n" GESHER_ASM_SYM(NAME) ":\n"                    \
  "  pushq %rbp\n"                                             \
  "  movq %rsp, %rbp\n"                                        \
  "  subq $224, %rsp\n"                                        \
  "  movq %rdi, 32(%rsp)\n"                                    \
  "  movq %rsi, 40(%rsp)\n"                                    \
  "  movq %rdx, 48(%rsp)\n"                                    \
  "  movq %rcx, 56(%rsp)\n"                                    \
  "  movq %r8, 64(%rsp)\n"                                     \
  "  movq %r9, 72(%rsp)\n"                                     \
  "  movq %r11, 80(%rsp)\n"                                    \
  "  movaps %xmm0, 96(%rsp)\n"                                 \
  "  movaps %xmm1, 112(%rsp)\n"                                \
  "  movaps %xmm2, 128(%rsp)\n"                                \
  "  movaps %xmm3, 144(%rsp)\n"                                \
  "  movaps %xmm4, 160(%rsp)\n"                                \
  "  movaps %xmm5, 176(%rsp)\n"                                \
  "  movaps %xmm6, 192(%rsp)\n"                                \
  "  movaps %xmm7, 208(%rsp)\n"                                \
  "  movq %rdi, %rcx\n"                                        \
  "  call " GESHER_ASM_SYM(ENTER) "\n"                         \
  "  movq %rax, %rdi\n"                                        \
  "  movq 40(%rsp), %rsi\n"                                    \
  "  movq 48(%rsp), %rdx\n"                                    \
  "  movq 56(%rsp), %rcx\n"                                    \
  "  movq 64(%rsp), %r8\n"                                     \
  "  movq 72(%rsp), %r9\n"                                     \
  "  movq 80(%rsp), %r11\n"                                    \
  "  movaps 96(%rsp), %xmm0\n"                                 \
  "  movaps 112(%rsp), %xmm1\n"                                \
  "  movaps 128(%rsp), %xmm2\n"                                \
  "  movaps 144(%rsp), %xmm3\n"                                \
  "  movaps 160(%rsp), %xmm4\n"                                \
  "  movaps 176(%rsp), %xmm5\n"                                \
  "  movaps 192(%rsp), %xmm6\n"                                \
  "  movaps 208(%rsp), %xmm7\n"                                \
  "  movq %rbp, %rsp\n"                                        \
  "  popq %rbp\n"                                              \
  "  jmpq *%r11\n"
#elif defined(__aarch64__)
#define GESHER_JNI_NATIVE_ENTRY(NAME, ENTER)                   \
  ".globl " GESHER_ASM_SYM(NAME) "\n"                          \
  ".p2align 4\n" GESHER_ASM_SYM(NAME) ":\n"                    \
  "  stp x29, x30, [sp, #-208]!\n"                             \
  "  mov x29, sp\n"                                            \
  "  stp x1, x2, [sp, #16]\n"                                  \
  "  stp x3, x4, [sp, #32]\n"                                  \
  "  stp x5, x6, [sp, #48]\n"                                  \
  "  stp x7, x16, [sp, #64]\n"                                 \
  "  stp q0, q1, [sp, #80]\n"                                  \
  "  stp q2, q3, [sp, #112]\n"                                 \
  "  stp q4, q5, [sp, #144]\n"                                 \
  "  stp q6, q7, [sp, #176]\n"                                 \
  "  bl " GESHER_ASM_SYM(ENTER) "\n"                           \
  "  ldp x1, x2, [sp, #16]\n"                                  \
  "  ldp x3, x4, [sp, #32]\n"                                  \
  "  ldp x5, x6, [sp, #48]\n"                                  \
  "  ldp x7, x16, [sp, #64]\n"                                 \
  "  ldp q0, q1, [sp, #80]\n"                                  \
  "  ldp q2, q3, [sp, #112]\n"                                 \
  "  ldp q4, q5, [sp, #144]\n"                                 \
  "  ldp q6, q7, [sp, #176]\n"                                 \
  "  ldp x29, x30, [sp], #208\n"                               \
  "  br x16\n"
#endif
asm(".text\n" GESHER_JNI_NATIVE_ENTRY("gesher_jni_native_entry", "gesher_jni_enter")
        GESHER_JNI_NATIVE_ENTRY("gesher_jni_native_entry_guest", "gesher_jni_enter_guest"));

namespace {

void SetEnvSlot(size_t offset, void* fn) { g_env_table[offset / sizeof(void*)] = fn; }
void SetVmSlot(size_t offset, void* fn) { g_vm_table[offset / sizeof(void*)] = fn; }

void FillTables() {
#define FWD(name) \
  SetEnvSlot(offsetof(JNINativeInterface, name), \
             reinterpret_cast<void*>(&Fwd<&JNINativeInterface::name>::Call));
  FWD(GetVersion) FWD(DefineClass) FWD(FindClass) FWD(FromReflectedMethod)
  FWD(FromReflectedField) FWD(ToReflectedMethod) FWD(GetSuperclass) FWD(IsAssignableFrom)
  FWD(ToReflectedField) FWD(Throw) FWD(ThrowNew) FWD(ExceptionOccurred) FWD(ExceptionDescribe)
  FWD(ExceptionClear) FWD(FatalError) FWD(PushLocalFrame) FWD(PopLocalFrame) FWD(NewGlobalRef)
  FWD(DeleteGlobalRef) FWD(DeleteLocalRef) FWD(IsSameObject) FWD(NewLocalRef)
  FWD(EnsureLocalCapacity) FWD(AllocObject) FWD(NewObjectA) FWD(GetObjectClass)
  FWD(IsInstanceOf)
  FWD(CallObjectMethodA) FWD(CallBooleanMethodA) FWD(CallByteMethodA) FWD(CallCharMethodA)
  FWD(CallShortMethodA) FWD(CallIntMethodA) FWD(CallLongMethodA) FWD(CallFloatMethodA)
  FWD(CallDoubleMethodA) FWD(CallVoidMethodA)
  FWD(CallNonvirtualObjectMethodA) FWD(CallNonvirtualBooleanMethodA)
  FWD(CallNonvirtualByteMethodA) FWD(CallNonvirtualCharMethodA) FWD(CallNonvirtualShortMethodA)
  FWD(CallNonvirtualIntMethodA) FWD(CallNonvirtualLongMethodA) FWD(CallNonvirtualFloatMethodA)
  FWD(CallNonvirtualDoubleMethodA) FWD(CallNonvirtualVoidMethodA)
  FWD(GetFieldID) FWD(GetObjectField) FWD(GetBooleanField) FWD(GetByteField) FWD(GetCharField)
  FWD(GetShortField) FWD(GetIntField) FWD(GetLongField) FWD(GetFloatField) FWD(GetDoubleField)
  FWD(SetObjectField) FWD(SetBooleanField) FWD(SetByteField) FWD(SetCharField)
  FWD(SetShortField) FWD(SetIntField) FWD(SetLongField) FWD(SetFloatField) FWD(SetDoubleField)
  FWD(CallStaticObjectMethodA) FWD(CallStaticBooleanMethodA) FWD(CallStaticByteMethodA)
  FWD(CallStaticCharMethodA) FWD(CallStaticShortMethodA) FWD(CallStaticIntMethodA)
  FWD(CallStaticLongMethodA) FWD(CallStaticFloatMethodA) FWD(CallStaticDoubleMethodA)
  FWD(CallStaticVoidMethodA)
  FWD(GetStaticFieldID) FWD(GetStaticObjectField) FWD(GetStaticBooleanField)
  FWD(GetStaticByteField) FWD(GetStaticCharField) FWD(GetStaticShortField)
  FWD(GetStaticIntField) FWD(GetStaticLongField) FWD(GetStaticFloatField)
  FWD(GetStaticDoubleField) FWD(SetStaticObjectField) FWD(SetStaticBooleanField)
  FWD(SetStaticByteField) FWD(SetStaticCharField) FWD(SetStaticShortField)
  FWD(SetStaticIntField) FWD(SetStaticLongField) FWD(SetStaticFloatField)
  FWD(SetStaticDoubleField)
  FWD(NewString) FWD(GetStringLength) FWD(GetStringChars) FWD(ReleaseStringChars)
  FWD(NewStringUTF) FWD(GetStringUTFLength) FWD(GetStringUTFChars) FWD(ReleaseStringUTFChars)
  FWD(GetArrayLength) FWD(NewObjectArray) FWD(GetObjectArrayElement) FWD(SetObjectArrayElement)
  FWD(NewBooleanArray) FWD(NewByteArray) FWD(NewCharArray) FWD(NewShortArray) FWD(NewIntArray)
  FWD(NewLongArray) FWD(NewFloatArray) FWD(NewDoubleArray)
  FWD(GetBooleanArrayElements) FWD(GetByteArrayElements) FWD(GetCharArrayElements)
  FWD(GetShortArrayElements) FWD(GetIntArrayElements) FWD(GetLongArrayElements)
  FWD(GetFloatArrayElements) FWD(GetDoubleArrayElements)
  FWD(ReleaseBooleanArrayElements) FWD(ReleaseByteArrayElements)
  FWD(ReleaseCharArrayElements) FWD(ReleaseShortArrayElements) FWD(ReleaseIntArrayElements)
  FWD(ReleaseLongArrayElements) FWD(ReleaseFloatArrayElements) FWD(ReleaseDoubleArrayElements)
  FWD(GetBooleanArrayRegion) FWD(GetByteArrayRegion) FWD(GetCharArrayRegion)
  FWD(GetShortArrayRegion) FWD(GetIntArrayRegion) FWD(GetLongArrayRegion)
  FWD(GetFloatArrayRegion) FWD(GetDoubleArrayRegion)
  FWD(SetBooleanArrayRegion) FWD(SetByteArrayRegion) FWD(SetCharArrayRegion)
  FWD(SetShortArrayRegion) FWD(SetIntArrayRegion) FWD(SetLongArrayRegion)
  FWD(SetFloatArrayRegion) FWD(SetDoubleArrayRegion)
  FWD(UnregisterNatives) FWD(MonitorEnter) FWD(MonitorExit) FWD(GetStringRegion)
  FWD(GetStringUTFRegion) FWD(GetPrimitiveArrayCritical) FWD(ReleasePrimitiveArrayCritical)
  FWD(GetStringCritical) FWD(ReleaseStringCritical) FWD(NewWeakGlobalRef)
  FWD(DeleteWeakGlobalRef) FWD(ExceptionCheck) FWD(NewDirectByteBuffer)
  FWD(GetDirectBufferAddress) FWD(GetDirectBufferCapacity) FWD(GetObjectRefType)
#undef FWD

#define SPECIAL(name, fn) \
  SetEnvSlot(offsetof(JNINativeInterface, name), reinterpret_cast<void*>(&fn));
  SPECIAL(GetMethodID, GetMethodIDSysv)
  SPECIAL(GetStaticMethodID, GetStaticMethodIDSysv)
  SPECIAL(GetJavaVM, GetJavaVMSysv)
  SPECIAL(RegisterNatives, RegisterNativesSysv)
  SPECIAL(NewObject, gesher_jni_NewObject)
  SPECIAL(NewObjectV, gesher_jni_NewObjectV)
#define VARARGS(Name, T)                                                   \
  SPECIAL(Call##Name##Method, gesher_jni_Call##Name##Method)               \
  SPECIAL(Call##Name##MethodV, gesher_jni_Call##Name##MethodV)             \
  SPECIAL(CallNonvirtual##Name##Method, gesher_jni_CallNonvirtual##Name##Method)   \
  SPECIAL(CallNonvirtual##Name##MethodV, gesher_jni_CallNonvirtual##Name##MethodV) \
  SPECIAL(CallStatic##Name##Method, gesher_jni_CallStatic##Name##Method)   \
  SPECIAL(CallStatic##Name##MethodV, gesher_jni_CallStatic##Name##MethodV)
  GESHER_JNI_TYPES(VARARGS)
#undef VARARGS
#undef SPECIAL

  SetVmSlot(offsetof(JNIInvokeInterface, DestroyJavaVM),
            reinterpret_cast<void*>(&DestroyJavaVMSysv));
  SetVmSlot(offsetof(JNIInvokeInterface, AttachCurrentThread),
            reinterpret_cast<void*>(&AttachCurrentThreadSysv));
  SetVmSlot(offsetof(JNIInvokeInterface, DetachCurrentThread),
            reinterpret_cast<void*>(&DetachCurrentThreadSysv));
  SetVmSlot(offsetof(JNIInvokeInterface, GetEnv), reinterpret_cast<void*>(&GetEnvSysv));
  SetVmSlot(offsetof(JNIInvokeInterface, AttachCurrentThreadAsDaemon),
            reinterpret_cast<void*>(&AttachCurrentThreadAsDaemonSysv));

  for (size_t i = 4; i < kEnvSlots; ++i) {
    if (g_env_table[i] == nullptr) {
      std::fprintf(stderr, "gesher jni: JNIEnv slot %zu has no System V entry\n", i);
      std::abort();
    }
  }
}

// --- gesher-base's dlopen of ELF files -----------------------------------------

std::once_flag g_install_once;

void Install() {
  std::call_once(g_install_once, [] {
    FillTables();
    gesher::bionic::InstallBionicShim();
    gesher::bionic::AddBionicSymbol("JNI_GetCreatedJavaVMs",
                                    reinterpret_cast<void*>(&GetCreatedJavaVMsSysv));
  });
}

// The arm64 stand-in's Runtime functions (gesher/art_shim.h): what
// art::Runtime's do, on this process's Runtime. A pointer that is not the
// Runtime is reported and left alone.
void SYSV RuntimeDisableVerifierSysv(void* runtime) {
  if (gesher_art_runtime_disable_verifier(runtime)) {
    std::fprintf(stderr, "gesher art: the app disabled ART's verifier (Runtime::DisableVerifier)\n");
  } else {
    std::fprintf(stderr, "gesher art: Runtime::DisableVerifier called on %p, not the Runtime: ignored\n",
                 runtime);
  }
}
int SYSV RuntimeVerificationBit(const void* runtime, int bit, const char* what) {
  const int state = gesher_art_runtime_verification(runtime);
  if (state < 0) {
    std::fprintf(stderr, "gesher art: Runtime::%s called on %p, not the Runtime: false\n", what,
                 runtime);
    return 0;
  }
  return (state & bit) != 0 ? 1 : 0;
}
int SYSV RuntimeIsVerificationEnabledSysv(const void* runtime) {
  return RuntimeVerificationBit(runtime, 1, "IsVerificationEnabled");
}
int SYSV RuntimeIsVerificationSoftFailSysv(const void* runtime) {
  return RuntimeVerificationBit(runtime, 2, "IsVerificationSoftFail");
}

// An arm64 shell (NetEase Yidun's libnesec.so): the arm64 stand-in, its
// Runtime functions bound to the host ones above, and ART's LoadClass calling
// its LoadClass through a host entry into the translator.
void LoadArtShimArm64For(const char* path, const std::string& dir) {
  if (!gesher::arm64::EnsureLoaded()) {
    std::fprintf(stderr, "gesher art: %s hooks ART by symbol, but arm64 translation is unavailable\n",
                 path);
    return;
  }
  const std::string version(reinterpret_cast<const char*>(gesher_art_oat_version()), 4);
  std::string shim, message;
  void* guest_open_common = nullptr;
  // The stand-ins' imports: bound to these while they load, and visible to no
  // other object or dlsym (gesher::bionic::ResolveArtShimImport).
  gesher::bionic::ArtShimArm64Imports imports;
  imports.disable_verifier = reinterpret_cast<void*>(&RuntimeDisableVerifierSysv);
  imports.is_verification_enabled = reinterpret_cast<void*>(&RuntimeIsVerificationEnabledSysv);
  imports.is_verification_soft_fail = reinterpret_cast<void*>(&RuntimeIsVerificationSoftFailSysv);
  imports.open_common = reinterpret_cast<void*>(&gesher_art_dex_file_loader_open_common);
  void* guest = gesher::bionic::LoadArtShimArm64(dir, version, gesher_art_runtime_current(), imports,
                                                 &guest_open_common, &shim, &message);
  void* entry = guest != nullptr ? gesher::arm64::HostEntry(guest) : nullptr;
  void* open_common = guest_open_common != nullptr ? gesher::arm64::HostEntry(guest_open_common)
                                                   : nullptr;
  if (entry == nullptr || open_common == nullptr) {
    std::fprintf(stderr, "gesher art: %s hooks ART by symbol, but no arm64 stand-in libart.so: %s\n",
                 path, message.c_str());
    return;
  }
  gesher_art_open_common_hook.store(open_common, std::memory_order_release);
  gesher_art_load_class_hook.store(entry, std::memory_order_release);
  std::fprintf(stderr,
               "gesher art: %s hooks ART by symbol: ClassLinker::LoadClass, "
               "DexFileLoader::OpenCommon and Runtime's verifier controls from an arm64 stand-in "
               "libart.so (%s)\n",
               path, shim.c_str());
}

// ART's own JNIEnv in loaded code (ADR 0086). Ijiami makes Java methods native by
// writing their ArtMethod (flags and JNI entry) instead of RegisterNatives, so ART
// calls its functions with its own JNIEnv, not the proxy the NativeEntry stub
// gives, and the shell calls that table with the System V ABI. Every entry of
// ART's table is replaced by a stub that looks at its return address: a caller
// in dalvikvm.exe (Gesher's own code, the proxy's functions) takes ART's
// Microsoft ABI function, any other (loaded ELF code) the System V one of the
// proxy table, which accepts ART's JNIEnv as well (Real()). r10 and r11 are the
// only registers it uses: scratch in both ABIs, and not %al, which holds the
// vector-register count of a System V variadic call.
//
// Each stub, with the image's bounds and both targets in its own data:
//   mov r11, [rsp]          ; the return address
//   mov r10, imm64          ; this stub's data
//   cmp r11, [r10]          ; below the image: System V
//   jb  sysv
//   cmp r11, [r10+8]        ; inside it: Microsoft
//   jb  ms
// sysv: jmp [r10+24]
// ms:   jmp [r10+16]
bool InstallCallerAbiJniTable() {
#if !defined(__x86_64__)
  // A single AAPCS64 calling convention: ART's table and the proxy table are
  // called the same way, and Real() accepts ART's own JNIEnv, so no
  // caller-ABI dispatch is needed (the Microsoft/System V split above is a
  // Windows x86-64 artifact).
  return true;
#else
  static std::mutex mutex;
  static bool installed = false;
  std::lock_guard<std::mutex> lock(mutex);
  if (installed) return true;
  const JNINativeInterface* real = gesher_art_jni_function_table();
  if (real == nullptr) return false;
  auto* image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
  const uint64_t lo = reinterpret_cast<uint64_t>(image);
  const uint64_t hi = lo + nt->OptionalHeader.SizeOfImage;

  constexpr size_t kStub = 80;    // code (33 bytes), then its data
  constexpr size_t kData = 40;    // lo, hi, Microsoft target, System V target
  auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, kEnvSlots * kStub,
                                                  MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  auto* table = static_cast<void**>(VirtualAlloc(nullptr, sizeof(JNINativeInterface),
                                                 MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  auto discard = [&] {
    if (code != nullptr) VirtualFree(code, 0, MEM_RELEASE);
    if (table != nullptr) VirtualFree(table, 0, MEM_RELEASE);
  };
  if (code == nullptr || table == nullptr) {
    discard();
    return false;
  }
  void* const* ms = reinterpret_cast<void* const*>(real);
  for (size_t i = 0; i < kEnvSlots; ++i) {
    if (ms[i] == nullptr || g_env_table[i] == nullptr) {
      table[i] = ms[i];
      continue;
    }
    uint8_t* p = code + i * kStub;
    uint8_t* data = p + kData;
    const uint8_t stub[] = {
        0x4c, 0x8b, 0x1c, 0x24,                          // mov r11, [rsp]
        0x49, 0xba, 0, 0, 0, 0, 0, 0, 0, 0,              // mov r10, imm64 (data)
        0x4d, 0x3b, 0x1a,                                // cmp r11, [r10]
        0x72, 0x06,                                      // jb sysv (+6)
        0x4d, 0x3b, 0x5a, 0x08,                          // cmp r11, [r10+8]
        0x72, 0x04,                                      // jb ms (+4)
        0x41, 0xff, 0x62, 0x18,                          // sysv: jmp [r10+24]
        0x41, 0xff, 0x62, 0x10,                          // ms: jmp [r10+16]
    };
    static_assert(sizeof(stub) <= kData && kData + 32 <= kStub, "stub layout");
    std::memcpy(p, stub, sizeof(stub));
    const uint64_t data_address = reinterpret_cast<uint64_t>(data);
    std::memcpy(p + 6, &data_address, 8);
    const uint64_t values[4] = {lo, hi, reinterpret_cast<uint64_t>(ms[i]),
                                reinterpret_cast<uint64_t>(g_env_table[i])};
    std::memcpy(data, values, sizeof(values));
    table[i] = p;
  }
  DWORD old = 0;
  if (!VirtualProtect(code, kEnvSlots * kStub, PAGE_EXECUTE_READ, &old) ||
      !VirtualProtect(table, sizeof(JNINativeInterface), PAGE_READONLY, &old) ||
      !FlushInstructionCache(GetCurrentProcess(), code, kEnvSlots * kStub)) {
    discard();
    return false;
  }
  gesher_art_set_jni_table_override(reinterpret_cast<const JNINativeInterface*>(table));
  installed = true;
  std::fprintf(stderr,
               "gesher art: ART's JNIEnv table chooses its ABI by caller (a packer calls it "
               "from loaded code)\n");
  return true;
#endif
}

// Where the stand-ins are written.
std::string ArtShimDirectory() {
  const char* data = std::getenv("ANDROID_DATA");
  return std::string(data != nullptr && *data != 0 ? data : ".") + "/system/gesher-art";
}

bool ArtShimDisabled() {
  const char* off = std::getenv("GESHER_ART_SHIM");
  return off != nullptr && std::strcmp(off, "0") == 0;
}

#if defined(__x86_64__)
// The ART symbol layer's JNIEnv translation (gesher/art_symbol_layer.h).
void* ArtLayerRealEnv(void* env) { return Real(static_cast<JNIEnv*>(env)); }
#endif

// The x86-64 ART symbol layer (ADR 0098): the stand-in libart.so, present
// before the first x86-64 library an app loads runs any code, as libart.so is
// in every process on a device. Code that hooks ART by symbol (a framework
// such as LSPatch's LSPlant, or a packer) finds it there. Loaded once; a
// failure is reported and the library loads without it.
const gesher::bionic::ArtLayer* LoadArtSymbolLayer() {
#if !defined(__x86_64__)
  return nullptr;  // the stand-in holds host x86-64 code
#else
  if (ArtShimDisabled()) return nullptr;
  // EnsureArtSymbolLayer's own fast path: it returns the layer only once its
  // code is watched for writes (an inline hook then arms ART's hooks).
  std::string message;
  const auto* layer =
      gesher::bionic::EnsureArtSymbolLayer(ArtShimDirectory(), &ArtLayerRealEnv, &message);
  // Once each: the first failure, and the success (a failure before the
  // object loads may be retried and succeed later).
  static std::atomic<bool> reported_failure{false};
  static std::atomic<bool> reported_layer{false};
  if (layer == nullptr) {
    if (!reported_failure.exchange(true)) {
      std::fprintf(stderr, "gesher art: no stand-in libart.so (ART symbol layer): %s\n",
                   message.c_str());
    }
  } else if (!reported_layer.exchange(true)) {
    std::fprintf(stderr, "gesher art: libart.so (ART symbol layer) at %p: %s\n",
                 reinterpret_cast<void*>(layer->base), layer->path.c_str());
  }
  return layer;
#endif
}

// The ELF header of `path`, if it is a 64-bit little-endian ELF shared object.
bool ReadElfHeader(const char* path, Elf64_Ehdr* header) {
  std::FILE* input = std::fopen(path, "rb");
  if (input == nullptr) return false;
  const bool complete = std::fread(header, 1, sizeof(*header), input) == sizeof(*header);
  std::fclose(input);
  return complete && std::memcmp(header->e_ident, ELFMAG, SELFMAG) == 0 &&
         header->e_ident[EI_CLASS] == ELFCLASS64 && header->e_ident[EI_DATA] == ELFDATA2LSB &&
         header->e_type == ET_DYN;
}

// An app library that is a packer's shell hooking ART by symbol (Ijiami's
// libexec*.so, NetEase Yidun's libnesec.so): before it runs, the stand-in
// libart.so it looks for, for its machine, and ART's LoadClass calling it
// (ADR 0086). GESHER_ART_SHIM=0 turns this off.
void LoadArtShimFor(const char* path) {
#if !defined(__x86_64__)
  // The stand-in and caller-ABI stubs contain host x86-64 instructions.
  return;
#endif
  if (!gesher::bionic::IsArtHookingPacker(path) ||
      gesher_art_load_class_hook.load(std::memory_order_acquire) != nullptr) return;
  if (ArtShimDisabled()) return;
  // Generic libexec names also occur in ARM64 APKs. Inspect the input before
  // any constructors run; an ARM64 shell cannot hook this x86-64 stand-in.
  Elf64_Ehdr header{};
  if (!ReadElfHeader(path, &header)) return;
  const std::string dir = ArtShimDirectory();
  // Each shell has a stand-in for one machine only (Ijiami's x86-64 libexec*.so,
  // NetEase Yidun's arm64 libnesec.so); another machine's gets none.
  if (header.e_machine != gesher::bionic::ArtHookingPackerMachine(path)) return;
  if (header.e_machine == EM_AARCH64) {
    LoadArtShimArm64For(path, dir);
    return;
  }
  // The x86-64 stand-in is the ART symbol layer's, already loaded for this
  // x86-64 library (ElfOpen).
  const gesher::bionic::ArtLayer* layer = LoadArtSymbolLayer();
  void* entry = layer != nullptr ? layer->load_class : nullptr;
  const std::string shim = layer != nullptr ? layer->path : std::string();
  if (entry == nullptr) {
    std::fprintf(stderr, "gesher art: %s hooks ART by symbol, but no stand-in libart.so\n", path);
    return;
  }
  if (!InstallCallerAbiJniTable()) {
    std::fprintf(stderr, "gesher art: %s needs a caller-ABI JNIEnv table, but setup failed\n", path);
    return;
  }
  // Class loading runs on other threads. Publish only after both the shim and
  // its JNI dispatch table are ready; a failed setup may be retried later.
  gesher_art_load_class_hook.store(entry, std::memory_order_release);
  std::fprintf(stderr,
               "gesher art: %s hooks ART by symbol: ClassLinker::LoadClass from a stand-in "
               "libart.so (%s)\n",
               path, shim.c_str());
}

// How an arm64-v8a library runs here, for ElfOpen's log line: translated by
// the Windows arm64 translator, or natively on Apple silicon.
#if defined(__APPLE__)
constexpr const char* kArm64Mode = "native arm64";
#else
constexpr const char* kArm64Mode = "translated (gesher_arm64.dll)";
#endif

void* ElfOpen(const char* path, int flags, char* error, size_t error_size) {
  Install();
  // An x86-64 library: the ART symbol layer first (ADR 0098), before its code.
  Elf64_Ehdr header{};
  // A path the header cannot be read from here (an apk!/ entry) gets it too.
  if (!ReadElfHeader(path, &header) || header.e_machine == EM_X86_64) LoadArtSymbolLayer();
  elf::Library* lib = nullptr;
  std::string message;
  if (gesher::bionic::IsZipLibraryPath(path)) {
    // A library stored in the APK ("base.apk!/lib/x86_64/libfoo.so", as
    // bionic opens them): its DT_NEEDED are looked up in the app's library
    // directories, and the zip's "directory" is not noted as one of them.
    // RTLD_NOLOAD (gesher-base's <dlfcn.h>) only finds one already loaded.
    elf::LoadOptions zip_options;
    zip_options.search_paths = gesher::bionic::LibraryDirectories();
    zip_options.keep_resident = (flags & (RTLD_NODELETE | RTLD_GLOBAL)) != 0;
    const auto mode = (flags & RTLD_NOLOAD) != 0 ? gesher::bionic::ZipLibraryMode::kNoLoad
                                                 : gesher::bionic::ZipLibraryMode::kLoad;
    if (gesher::bionic::LoadZipLibrary(path, zip_options, mode, &lib, &message) !=
        gesher::bionic::ZipLibraryResult::kNotHandled) {
      if (lib == nullptr) std::snprintf(error, error_size, "%s", message.c_str());
      if (lib != nullptr && elf::IsAarch64(lib)) {
        std::fprintf(stderr, "gesher arm64: %s is arm64-v8a: %s\n", path, kArm64Mode);
      }
      return lib;
    }
  }
  elf::LoadOptions options;
  options.no_load = (flags & RTLD_NOLOAD) != 0;
  options.keep_resident = (flags & (RTLD_NODELETE | RTLD_GLOBAL)) != 0;
  if (!options.no_load) LoadArtShimFor(path);
  // DT_NEEDED libraries the APK ships (libc++_shared.so, ...) sit next to it.
  std::string dir(path);
  size_t slash = dir.find_last_of("/\\");
  dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
  options.search_paths.push_back(dir);
  lib = elf::Load(path, &message, options);
  if (lib == nullptr) std::snprintf(error, error_size, "%s", message.c_str());
  // The app's library directory: where its dlopen() of a bare name looks.
  if (lib != nullptr && !options.no_load) gesher::bionic::NoteLibraryDirectory(dir);
  if (lib != nullptr && !options.no_load && elf::IsAarch64(lib)) {
    // An app's arm64-v8a library (System.loadLibrary): say so in its log.
    std::fprintf(stderr, "gesher arm64: %s is arm64-v8a: %s\n", elf::Soname(lib), kArm64Mode);
  }
  return lib;
}

void* ElfSym(void* handle, const char* symbol) {
  void* p = elf::Lookup(static_cast<elf::Library*>(handle), symbol);
  if (p == nullptr) return nullptr;
  if (std::strcmp(symbol, "JNI_OnLoad") == 0 || std::strcmp(symbol, "JNI_OnUnload") == 0) {
    return OnLoadEntry(p);
  }
  if (std::strncmp(symbol, "Java_", 5) == 0) return NativeEntry(p);
  return p;
}

int ElfClose(void* handle) {
  return elf::Close(static_cast<elf::Library*>(handle)) ? 0 : -1;
}

const gesher_elf_dlopen_ops kElfOps = {&ElfOpen, &ElfSym, &ElfClose};

[[maybe_unused]] const bool g_registered = (gesher_set_elf_dlopen(&kElfOps), true);
[[maybe_unused]] const bool g_unload_observed =
    (gesher::elf::SetUnloadObserver(&ForgetCodeStubs), true);

}  // namespace

JNIEnv* gesher::bionic::RealJniEnv(JNIEnv* env) {
  if (env == nullptr) return nullptr;
  return IsProxy(env) ? reinterpret_cast<ProxyEnv*>(env)->real : env;
}

JNIEnv* gesher::bionic::ProxyJniEnv(JNIEnv* real) {
  Install();
  EnsureThread();
  // A guest (arm64) .so may be handed this proxy (NativeActivity): its calls
  // through the host table reach the host entries directly (the translator's
  // host-pointer path), which must know the va_list ones.
  if (gesher::arm64::Available()) BuildGuestTables();
  if (real == nullptr) return nullptr;
  if (IsProxy(real)) return real;
  return Wrap(real);
}

JavaVM* gesher::bionic::ProxyJavaVm(JNIEnv* real) {
  Install();
  JNIEnv* r = RealJniEnv(real);
  JavaVM* vm = nullptr;
  if (r != nullptr && r->functions->GetJavaVM(r, &vm) == JNI_OK) {
    g_real_vm.store(vm, std::memory_order_release);
  }
  return ProxyVmPtr();
}

#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h).
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, g_stub_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::shared_mutex, g_kinds_mutex);
#endif
