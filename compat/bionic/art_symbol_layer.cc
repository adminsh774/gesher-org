// gesher: the host side of the x86-64 ART symbol layer (gesher/art_symbol_layer.h,
// docs/decisions/0098-art-symbol-layer.md).

#include <gesher/art_symbol_layer.h>

#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

// The layer's code is host x86-64 (LoadArtSymbolLayer returns nothing on
// ARM64 Windows), but this file builds for every host.
#if defined(__x86_64__)
#define SYSV __attribute__((sysv_abi))
#else
#define SYSV
#endif

// ART's side (compat/art/art_symbol_layer.cc, patches/art/0802 for the Runtime).
extern "C" {
extern std::atomic<void*> gesher_art_layer_hooks[];
void gesher_art_layer_original_set_status(uint64_t h_this, uint8_t status, void* self);
const void* gesher_art_layer_original_register_native(void* linker, void* self, void* method,
                                                      const void* code);
void gesher_art_layer_original_unregister_native(void* linker, void* self, void* method);
void gesher_art_layer_original_fixup_static_trampolines(void* linker, void* self, uint64_t klass);
void gesher_art_layer_original_do_collection(void* code_cache, void* self);
bool gesher_art_layer_original_process_profiling_info(void* saver, bool force_save,
                                                      uint16_t* new_methods);
const char* gesher_art_layer_method_shorty(void* env, void* mid);
void* gesher_art_layer_thread_current();
const char* gesher_art_layer_class_descriptor(void* klass, std::string* storage);
const void* gesher_art_layer_class_def(void* klass);
void gesher_art_layer_set_runtime_debug_state(void* runtime, int state);
void* gesher_art_layer_suspend_all_begin(const char* cause, bool long_suspend);
void gesher_art_layer_suspend_all_end(void* scope);
void* gesher_art_layer_gc_critical_section_begin(void* self, int cause, int type);
void gesher_art_layer_gc_critical_section_end(void* scope);
void gesher_art_layer_move_obsolete_method(void* code_cache, void* old_method, void* new_method);
void gesher_art_layer_dex_file_set_trusted(void* env, void* klass, void* cookie);
void gesher_art_layer_pretty_method(void* method, bool with_signature, std::string* out);
const void* gesher_art_layer_quick_to_interpreter_bridge();
void* gesher_art_runtime_current();
}

namespace gesher::bionic {
namespace {

std::atomic<ArtLayerRealEnv> g_real_env{nullptr};
std::atomic<bool> g_armed{false};
std::atomic<const ArtLayer*> g_layer{nullptr};

void* RealEnv(void* env) {
  const ArtLayerRealEnv real = g_real_env.load(std::memory_order_acquire);
  return real != nullptr ? real(env) : env;
}

// --- a caller's std::string --------------------------------------------------
// libc++'s std::string in its default layout on little-endian x86-64, as the
// NDK builds it (and as the device's libart.so's does): short (up to 22 chars)
// with the size times two in the first byte and the characters from the second;
// long with the allocation's size | 1, the size and the characters' address.
// A long string's characters are the caller's to free with its operator delete,
// which is the shim's malloc/free (the CRT's).
constexpr size_t kShortCapacity = 22;

void GuestStringSet(void* storage, const char* s, size_t n, bool constructed) {
  auto* words = static_cast<uint64_t*>(storage);
  if (constructed && (words[0] & 1) != 0) std::free(reinterpret_cast<void*>(words[2]));
  if (n <= kShortCapacity) {
    auto* bytes = static_cast<uint8_t*>(storage);
    std::memset(bytes, 0, 3 * sizeof(uint64_t));
    bytes[0] = static_cast<uint8_t>(n << 1);
    std::memcpy(bytes + 1, s, n);
    return;
  }
  const size_t allocation = (n + 1 + 15) & ~size_t{15};
  auto* chars = static_cast<char*>(std::malloc(allocation));
  if (chars == nullptr) {
    GuestStringSet(storage, "", 0, false);
    return;
  }
  std::memcpy(chars, s, n);
  chars[n] = '\0';
  words[0] = allocation | 1;
  words[1] = n;
  words[2] = reinterpret_cast<uint64_t>(chars);
}

const char* GuestStringData(const void* storage) {
  const auto* words = static_cast<const uint64_t*>(storage);
  return (words[0] & 1) != 0 ? reinterpret_cast<const char*>(words[2])
                             : static_cast<const char*>(storage) + 1;
}

// --- ART's scoped objects, by the caller's address -----------------------------

struct Scopes {
  std::mutex mutex;
  std::unordered_map<void*, void*> objects;  // caller's storage -> ART's object

  void Put(void* key, void* object) {
    std::lock_guard<std::mutex> lock(mutex);
    objects[key] = object;
  }
  void* Take(void* key) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = objects.find(key);
    if (it == objects.end()) return nullptr;
    void* object = it->second;
    objects.erase(it);
    return object;
  }
};
Scopes g_suspend_all;
Scopes g_gc_critical_sections;

// --- the hooked functions' originals, and their dispatchers ----------------------

// The functions whose original this thread is calling: their next call from
// ART runs ART's body (the dispatcher lets one through and clears its bit).
thread_local uint32_t t_original = 0;

struct CallingOriginal {
  explicit CallingOriginal(int function) : bit(1u << function) { t_original |= bit; }
  ~CallingOriginal() { t_original &= ~bit; }
  const uint32_t bit;
};

// Whether a hook replaced the first bytes of `function` (they no longer are
// the image's).
bool Hooked(const ArtLayer* layer, int function) {
  const auto* now = static_cast<const uint64_t*>(layer->functions[function]);
  uint64_t pristine[2];
  std::memcpy(pristine, layer->pristine[function], sizeof(pristine));
  return __atomic_load_n(&now[0], __ATOMIC_RELAXED) != pristine[0] ||
         __atomic_load_n(&now[1], __ATOMIC_RELAXED) != pristine[1];
}

// The stand-in's `function` if ART's call is to go through it: hooked, and not
// the original this thread asked for. The thread is then set up for loaded
// code, which the hook is (ADR 0014): ART calls these on its own threads too.
void* Through(int function) {
  const uint32_t bit = 1u << function;
  if ((t_original & bit) != 0) {
    t_original &= ~bit;
    return nullptr;
  }
  const ArtLayer* layer = LoadedArtLayer();
  if (layer == nullptr || !Hooked(layer, function)) return nullptr;
  EnterLoadedCode();
  return layer->functions[function];
}

void SYSV SetStatusOriginal(uint64_t h_this, uint32_t status, void* self) {
  CallingOriginal original(kArtLayerSetStatus);
  gesher_art_layer_original_set_status(h_this, static_cast<uint8_t>(status), self);
}
bool SetStatusDispatch(uint64_t h_this, uint8_t status, void* self) {
  void* fn = Through(kArtLayerSetStatus);
  if (fn == nullptr) return false;
  reinterpret_cast<void(SYSV*)(uint64_t, uint32_t, void*)>(fn)(h_this, status, self);
  return true;
}

const void* SYSV RegisterNativeOriginal(void* linker, void* self, void* method, const void* code) {
  CallingOriginal original(kArtLayerRegisterNative);
  return gesher_art_layer_original_register_native(linker, self, method, code);
}
bool RegisterNativeDispatch(void* linker, void* self, void* method, const void* code,
                            const void** result) {
  void* fn = Through(kArtLayerRegisterNative);
  if (fn == nullptr) return false;
  *result = reinterpret_cast<const void*(SYSV*)(void*, void*, void*, const void*)>(fn)(
      linker, self, method, code);
  return true;
}

void SYSV UnregisterNativeOriginal(void* linker, void* self, void* method) {
  CallingOriginal original(kArtLayerUnregisterNative);
  gesher_art_layer_original_unregister_native(linker, self, method);
}
bool UnregisterNativeDispatch(void* linker, void* self, void* method) {
  void* fn = Through(kArtLayerUnregisterNative);
  if (fn == nullptr) return false;
  reinterpret_cast<void(SYSV*)(void*, void*, void*)>(fn)(linker, self, method);
  return true;
}

void SYSV FixupStaticTrampolinesOriginal(void* linker, void* self, uint64_t klass) {
  CallingOriginal original(kArtLayerFixupStaticTrampolines);
  gesher_art_layer_original_fixup_static_trampolines(linker, self, klass);
}
bool FixupStaticTrampolinesDispatch(void* linker, void* self, uint64_t klass) {
  void* fn = Through(kArtLayerFixupStaticTrampolines);
  if (fn == nullptr) return false;
  reinterpret_cast<void(SYSV*)(void*, void*, uint64_t)>(fn)(linker, self, klass);
  return true;
}

void SYSV DoCollectionOriginal(void* code_cache, void* self) {
  CallingOriginal original(kArtLayerDoCollection);
  gesher_art_layer_original_do_collection(code_cache, self);
}
bool DoCollectionDispatch(void* code_cache, void* self) {
  void* fn = Through(kArtLayerDoCollection);
  if (fn == nullptr) return false;
  reinterpret_cast<void(SYSV*)(void*, void*)>(fn)(code_cache, self);
  return true;
}

bool SYSV ProcessProfilingInfoOriginal(void* saver, bool force_save, uint16_t* new_methods) {
  CallingOriginal original(kArtLayerProcessProfilingInfo);
  return gesher_art_layer_original_process_profiling_info(saver, force_save, new_methods);
}
bool ProcessProfilingInfoDispatch(void* saver, bool force_save, uint16_t* new_methods,
                                  bool* result) {
  void* fn = Through(kArtLayerProcessProfilingInfo);
  if (fn == nullptr) return false;
  *result = reinterpret_cast<bool(SYSV*)(void*, bool, uint16_t*)>(fn)(saver, force_save,
                                                                     new_methods);
  return true;
}

void* const kDispatchers[kArtLayerHookCount] = {
    reinterpret_cast<void*>(&SetStatusDispatch),
    reinterpret_cast<void*>(&RegisterNativeDispatch),
    reinterpret_cast<void*>(&UnregisterNativeDispatch),
    reinterpret_cast<void*>(&FixupStaticTrampolinesDispatch),
    reinterpret_cast<void*>(&DoCollectionDispatch),
    reinterpret_cast<void*>(&ProcessProfilingInfoDispatch),
};

// --- the functions frameworks call ------------------------------------------------

const char* SYSV GetMethodShorty(void* env, void* mid) {
  return gesher_art_layer_method_shorty(RealEnv(env), mid);
}

void* SYSV CurrentFromGdb() { return gesher_art_layer_thread_current(); }

// Class::GetDescriptor(std::string* storage): the descriptor's characters in
// the dex file, or (an array's, a primitive's, a proxy's) built in *storage,
// which is the caller's std::string.
const char* SYSV GetDescriptor(void* klass, void* storage) {
  std::string host;
  const char* descriptor = gesher_art_layer_class_descriptor(klass, &host);
  if (descriptor == nullptr || storage == nullptr) return descriptor;
  if (descriptor < host.data() || descriptor > host.data() + host.size()) return descriptor;
  GuestStringSet(storage, host.data(), host.size(), true);
  return GuestStringData(storage);
}

const void* SYSV GetClassDef(void* klass) { return gesher_art_layer_class_def(klass); }

void SYSV SetRuntimeDebugState(void* runtime, int state) {
  gesher_art_layer_set_runtime_debug_state(runtime, state);
}

void SYSV SuspendAllBegin(void* scope, const char* cause, bool long_suspend) {
  g_suspend_all.Put(scope, gesher_art_layer_suspend_all_begin(cause, long_suspend));
}
void SYSV SuspendAllEnd(void* scope) {
  if (void* object = g_suspend_all.Take(scope)) gesher_art_layer_suspend_all_end(object);
}

void SYSV GcCriticalSectionBegin(void* scope, void* self, int cause, int type) {
  g_gc_critical_sections.Put(scope, gesher_art_layer_gc_critical_section_begin(self, cause, type));
}
void SYSV GcCriticalSectionEnd(void* scope) {
  if (void* object = g_gc_critical_sections.Take(scope)) {
    gesher_art_layer_gc_critical_section_end(object);
  }
}

void SYSV MoveObsoleteMethod(void* code_cache, void* old_method, void* new_method) {
  gesher_art_layer_move_obsolete_method(code_cache, old_method, new_method);
}

void SYSV DexFileSetTrusted(void* env, void* klass, void* cookie) {
  gesher_art_layer_dex_file_set_trusted(RealEnv(env), klass, cookie);
}

// static ArtMethod::PrettyMethod(ArtMethod*, bool): a std::string returned in
// the caller's storage (System V's hidden first argument, returned in %rax).
void* SYSV PrettyMethod(void* result, void* method, bool with_signature) {
  std::string host;
  gesher_art_layer_pretty_method(method, with_signature, &host);
  GuestStringSet(result, host.data(), host.size(), false);
  return result;
}

void* const kTargets[kArtLayerFunctionCount] = {
    reinterpret_cast<void*>(&SetStatusOriginal),
    reinterpret_cast<void*>(&RegisterNativeOriginal),
    reinterpret_cast<void*>(&UnregisterNativeOriginal),
    reinterpret_cast<void*>(&FixupStaticTrampolinesOriginal),
    reinterpret_cast<void*>(&DoCollectionOriginal),
    reinterpret_cast<void*>(&ProcessProfilingInfoOriginal),
    reinterpret_cast<void*>(&GetMethodShorty),
    reinterpret_cast<void*>(&CurrentFromGdb),
    reinterpret_cast<void*>(&GetDescriptor),
    reinterpret_cast<void*>(&GetClassDef),
    reinterpret_cast<void*>(&SetRuntimeDebugState),
    reinterpret_cast<void*>(&SuspendAllBegin),
    reinterpret_cast<void*>(&SuspendAllEnd),
    reinterpret_cast<void*>(&GcCriticalSectionBegin),
    reinterpret_cast<void*>(&GcCriticalSectionEnd),
    reinterpret_cast<void*>(&MoveObsoleteMethod),
    reinterpret_cast<void*>(&DexFileSetTrusted),
    reinterpret_cast<void*>(&PrettyMethod),
};

// Loaded code is making the stand-in's code writable: an inline hook. From now
// on ART's hookable functions ask the dispatchers, which go through the
// stand-in for any function whose first bytes change.
void Arm() {
  if (g_armed.exchange(true, std::memory_order_acq_rel)) return;
  for (int f = 0; f < kArtLayerHookCount; ++f) {
    gesher_art_layer_hooks[f].store(kDispatchers[f], std::memory_order_release);
  }
  std::fprintf(stderr,
               "gesher art: loaded code is patching libart.so (inline hooks): ART's hookable "
               "functions now run through it\n");
}

std::mutex g_ensure_mutex;

}  // namespace

const ArtLayer* EnsureArtSymbolLayer(const std::string& dir, ArtLayerRealEnv real_env,
                                     std::string* error) {
  if (const ArtLayer* layer = g_layer.load(std::memory_order_acquire)) return layer;
  std::lock_guard<std::mutex> lock(g_ensure_mutex);
  if (const ArtLayer* layer = g_layer.load(std::memory_order_acquire)) return layer;
  g_real_env.store(real_env, std::memory_order_release);
  ArtLayerTargets targets;
  for (int f = 0; f < kArtLayerFunctionCount; ++f) targets.functions[f] = kTargets[f];
  targets.runtime = gesher_art_runtime_current();
  targets.bridge = reinterpret_cast<uint64_t>(gesher_art_layer_quick_to_interpreter_bridge());
  // The write watch is installed by LoadArtLayer before it publishes the layer:
  // no inline hook can come before it.
  const ArtLayer* layer = LoadArtLayer(dir, targets, error, &Arm);
  if (layer == nullptr) return nullptr;
  g_layer.store(layer, std::memory_order_release);
  return layer;
}

bool ArtSymbolLayerArmed() { return g_armed.load(std::memory_order_acquire); }

void* ArtSymbolLayerTarget(int function) {
  return function >= 0 && function < kArtLayerFunctionCount ? kTargets[function] : nullptr;
}

}  // namespace gesher::bionic

// The fork set (gesher/fork.h); absent where a host test compiles this file alone.
#if __has_include(<gesher/fork.h>)
#include <gesher/fork.h>
#endif
#ifdef GESHER_FORK_LOCK
// fork (gesher/fork.h): loading the layer, and ART's scoped objects, in a forked child.
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_ensure_mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex, gesher::bionic::g_suspend_all.mutex);
GESHER_FORK_LOCK(gesher::kForkOrderSubsystem, std::mutex,
                 gesher::bionic::g_gc_critical_sections.mutex);
#endif
