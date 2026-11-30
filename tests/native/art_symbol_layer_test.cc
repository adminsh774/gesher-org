// gesher: the x86-64 ART symbol layer (ADR 0098) as an ART-hooking framework
// finds, calls and hooks it, with tests/native/art_lsplant_test.so (NDK C++)
// doing what LSPlant and Dobby do.
//
//   art_symbol_layer_test <art_lsplant_test.so> <scratch directory>
//
// ART's side (compat/art/art_symbol_layer.cc and patches/art/0805) is replaced
// here by fakes that record what they receive; this test plays ART:
//   - /proc/self/maps shows a MAP_PRIVATE file mapping as "p", a MAP_SHARED one
//     as "s", and the stand-in's code as "r-xp";
//   - the library finds libart.so as LSPosed's ElfImg does and resolves every
//     symbol (through DT_GNU_HASH, or .symtab for the device's static ones) to
//     the layer's address; Runtime::instance_ holds the Runtime and
//     art_quick_to_interpreter_bridge is ART's bridge itself;
//   - every function a framework calls, called by the library with a distinct
//     value in each argument, reaches ART's side with those values (ART's own
//     JNIEnv for a JNIEnv; ScopedSuspendAll and ScopedGCCriticalSection as ART
//     objects, begun and ended in order), and std::string results arrive in the
//     library's libc++ (short, long, replacing a long value, returned by value);
//   - ART's hooks stay off until the library patches the stand-in, Dobby's way
//     (its near slot mapped with MAP_FIXED in a maps gap within 2 GiB);
//   - then each hookable function, called as ART calls it with distinct
//     values, runs the library's hook with them; the hook's backup reaches
//     ART's original with them, and ART's own body then runs (the dispatcher
//     lets the original's call through once); a function not hooked runs ART's
//     body directly; a hook runs on a thread that never ran loaded code, its
//     thread_local counter working.

#include <gesher/art_shim.h>
#include <gesher/art_symbol_layer.h>
#include <gesher/bionic_shim.h>
#include <gesher/elf_loader.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#define SYSV __attribute__((sysv_abi))

// ART defines these (patches/art/0805).
extern "C" {
std::atomic<void*> gesher_art_layer_hooks[6];
}

namespace {

int g_failures = 0;

void Check(const char* what, bool ok, const std::string& detail = "") {
  std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ",
              detail.c_str());
  if (!ok) ++g_failures;
}

std::string Hex(uint64_t v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
  return buf;
}
std::string Hex(const void* p) { return Hex(reinterpret_cast<uint64_t>(p)); }

// --- ART's side, faked ----------------------------------------------------------

constexpr uintptr_t kProxyEnv = 0xe111, kRealEnv = 0xe222;
void* FakeRealEnv(void* env) {
  return reinterpret_cast<uintptr_t>(env) == kProxyEnv ? reinterpret_cast<void*>(kRealEnv) : env;
}

char g_runtime[4096];
uint8_t g_probe[4096];
constexpr size_t kDebugStateOffset = 0x2c8;  // where the fake Runtime keeps it
void FakeBridge() {}

struct Recorded {
  uint64_t a[4] = {};
  int calls = 0;
  int body = 0;  // ART's body ran after the original's call went through
} g_rec[32];

// The dispatcher ART's patched function would ask first, from inside the
// original (as patches/art/0805 does on entry); false lets ART's body run.
template <typename F, typename... A>
bool AskAgain(int hook, A... args) {
  void* d = gesher_art_layer_hooks[hook].load(std::memory_order_acquire);
  return d != nullptr && reinterpret_cast<F>(d)(args...);
}

}  // namespace

#define REC(i, w, x, y, z)                      \
  do {                                          \
    g_rec[i].a[0] = (uint64_t)(w);              \
    g_rec[i].a[1] = (uint64_t)(x);              \
    g_rec[i].a[2] = (uint64_t)(y);              \
    g_rec[i].a[3] = (uint64_t)(z);              \
    ++g_rec[i].calls;                           \
  } while (0)

extern "C" {

void* gesher_art_runtime_current() { return g_runtime; }
const void* gesher_art_layer_quick_to_interpreter_bridge() {
  return reinterpret_cast<const void*>(&FakeBridge);
}

void gesher_art_layer_original_set_status(uint64_t h, uint8_t status, void* self) {
  REC(0, h, status, self, 0);
  if (!AskAgain<bool (*)(uint64_t, uint8_t, void*)>(0, h, status, self)) ++g_rec[0].body;
}
const void* gesher_art_layer_original_register_native(void* linker, void* self, void* method,
                                                      const void* code) {
  REC(1, linker, self, method, code);
  const void* result = nullptr;
  if (!AskAgain<bool (*)(void*, void*, void*, const void*, const void**)>(1, linker, self, method,
                                                                          code, &result)) {
    ++g_rec[1].body;
  }
  return reinterpret_cast<const void*>(0x1f1f);
}
void gesher_art_layer_original_unregister_native(void* linker, void* self, void* method) {
  REC(2, linker, self, method, 0);
  if (!AskAgain<bool (*)(void*, void*, void*)>(2, linker, self, method)) ++g_rec[2].body;
}
void gesher_art_layer_original_fixup_static_trampolines(void* linker, void* self, uint64_t klass) {
  REC(3, linker, self, klass, 0);
  if (!AskAgain<bool (*)(void*, void*, uint64_t)>(3, linker, self, klass)) ++g_rec[3].body;
}
void gesher_art_layer_original_do_collection(void* cache, void* self) {
  REC(4, cache, self, 0, 0);
  if (!AskAgain<bool (*)(void*, void*)>(4, cache, self)) ++g_rec[4].body;
}
bool gesher_art_layer_original_process_profiling_info(void* saver, bool force, uint16_t* n) {
  REC(5, saver, force, n, 0);
  bool result = false;
  if (!AskAgain<bool (*)(void*, bool, uint16_t*, bool*)>(5, saver, force, n, &result)) {
    ++g_rec[5].body;
  }
  return true;
}

const char* gesher_art_layer_method_shorty(void* env, void* mid) {
  REC(6, env, mid, 0, 0);
  return "ZJL";
}
void* gesher_art_layer_thread_current() {
  ++g_rec[7].calls;
  return reinterpret_cast<void*>(0x7007);
}
const char kDexDescriptor[] = "Lcom/example/FromDex;";
const char* gesher_art_layer_class_descriptor(void* klass, std::string* storage) {
  REC(8, klass, storage, 0, 0);
  switch (reinterpret_cast<uintptr_t>(klass)) {
    case 0xc1: return kDexDescriptor;
    case 0xc2: *storage = "[[Lcom/example/an/array/of/a/rather/long/ClassName;"; break;
    default: *storage = "[I"; break;
  }
  return storage->c_str();
}
const void* gesher_art_layer_class_def(void* klass) {
  REC(9, klass, 0, 0, 0);
  return static_cast<char*>(klass) + 0x1000;
}
void gesher_art_layer_set_runtime_debug_state(void* runtime, int state) {
  REC(10, runtime, state, 0, 0);
  std::memcpy(static_cast<char*>(runtime) + kDebugStateOffset, &state, sizeof(state));
}
int g_scope_order = 0;
void* gesher_art_layer_suspend_all_begin(const char* cause, bool long_suspend) {
  REC(11, cause, long_suspend, ++g_scope_order, 0);
  return reinterpret_cast<void*>(0xa110);
}
void gesher_art_layer_suspend_all_end(void* scope) { REC(12, scope, ++g_scope_order, 0, 0); }
void* gesher_art_layer_gc_critical_section_begin(void* self, int cause, int type) {
  REC(13, self, cause, type, ++g_scope_order);
  return reinterpret_cast<void*>(0x9c00);
}
void gesher_art_layer_gc_critical_section_end(void* scope) { REC(14, scope, ++g_scope_order, 0, 0); }
void gesher_art_layer_move_obsolete_method(void* cache, void* old_method, void* new_method) {
  REC(15, cache, old_method, new_method, 0);
}
void gesher_art_layer_dex_file_set_trusted(void* env, void* klass, void* cookie) {
  REC(16, env, klass, cookie, 0);
}
void gesher_art_layer_pretty_method(void* method, bool with_signature, std::string* out) {
  REC(17, method, with_signature, 0, 0);
  *out = "void com.example.Hooked.method(int, java.lang.String)";
}

}  // extern "C"

namespace {

// The library's results (tests/native/art_lsplant_test.cc).
struct CallResults {
  const char* shorty;
  void* thread;
  const char* descriptor_short;
  int descriptor_short_size;
  char descriptor_long[96];
  int descriptor_long_owned;
  char descriptor_small[32];
  int descriptor_small_owned;
  const void* class_def;
  char pretty[128];
  void* runtime_instance;
  void* bridge;
  int debug_state_offset;
};

template <typename T>
T Fn(gesher::elf::Library* lib, const char* name) {
  return reinterpret_cast<T>(gesher::elf::Lookup(lib, name));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <art_lsplant_test.so> <scratch directory>\n", argv[0]);
    return 2;
  }
  gesher::bionic::InstallBionicShim();
  const std::string dir = argv[2];
  std::error_code ignored;
  std::filesystem::create_directories(dir, ignored);

  // The layer, as the JNI bridge loads it before an x86-64 library.
  std::string error;
  const gesher::bionic::ArtLayer* layer =
      gesher::bionic::EnsureArtSymbolLayer(dir, &FakeRealEnv, &error);
  Check("the layer loads (libart.so written once and loaded at its reserved base)",
        layer != nullptr, error);
  if (layer == nullptr) return 1;
  Check("loaded again, it is the same layer",
        gesher::bionic::EnsureArtSymbolLayer(dir, &FakeRealEnv, &error) == layer);
  Check("its base is 64-KiB aligned and above 16 GiB",
        layer->base % 0x10000 == 0 && layer->base >= (uint64_t{16} << 30), Hex(layer->base));
  Check("ART's hooks are off before anything patches it",
        !gesher::bionic::ArtSymbolLayerArmed() && gesher_art_layer_hooks[0].load() == nullptr);

  gesher::elf::LoadOptions options;
  gesher::elf::Library* lib = gesher::elf::Load(argv[1], &error, options);
  Check("art_lsplant_test.so loads", lib != nullptr, error);
  if (lib == nullptr) return 1;

  // /proc/self/maps: "p" for private file mappings.
  {
    auto perms = Fn<int(SYSV*)(const char*, int, char*)>(lib, "gesher_lsplant_file_mapping_perms");
    const std::string file = dir + "/mapped.bin";
    std::ofstream(file, std::ios::binary) << std::string(8192, 'x');
    char p[8] = {}, s[8] = {};
    const int rp = perms(file.c_str(), 0, p);
    const int rs = perms(file.c_str(), 1, s);
    Check("/proc/self/maps shows a read-only MAP_PRIVATE file mapping as r--p",
          rp == 0 && std::strcmp(p, "r--p") == 0, std::to_string(rp) + " " + p);
    Check("/proc/self/maps shows a read-only MAP_SHARED file mapping as r--s",
          rs == 0 && std::strcmp(s, "r--s") == 0, std::to_string(rs) + " " + s);
  }

  // ElfImg.
  auto find = Fn<int(SYSV*)()>(lib, "gesher_lsplant_find");
  auto path = Fn<const char*(SYSV*)()>(lib, "gesher_lsplant_path");
  auto perms = Fn<const char*(SYSV*)()>(lib, "gesher_lsplant_perms");
  auto base = Fn<uintptr_t(SYSV*)()>(lib, "gesher_lsplant_base");
  auto bias = Fn<int64_t(SYSV*)()>(lib, "gesher_lsplant_bias");
  auto symbol = Fn<void*(SYSV*)(const char*)>(lib, "gesher_lsplant_symbol");
  auto how = Fn<int(SYSV*)()>(lib, "gesher_lsplant_symbol_how");
  const int found = find();
  Check("ElfImg finds libart.so in /proc/self/maps and parses the file", found == 0,
        std::to_string(found));
  if (found != 0) return 1;
  Check("its base line is the stand-in's code, r-xp, at the load base",
        base() == layer->base && std::strcmp(perms(), "r-xp") == 0,
        Hex(base()) + " " + perms());
  Check("the maps line names the stand-in's file", layer->path.find(path()) != std::string::npos ||
                                                       std::string(path()).find("libart.so") !=
                                                           std::string::npos,
        path());
  Check("ElfImg's bias (first SHT_PROGBITS after .dynsym and .dynstr) is 0", bias() == 0,
        std::to_string(bias()));
  int resolved = 0, through_gnu = 0, through_symtab = 0;
  for (size_t i = 0; i < gesher::bionic::kArtLayerSymbolCount; ++i) {
    const auto& s = gesher::bionic::kArtLayerSymbols[i];
    void* at = symbol(s.name);
    const int h = how();
    void* want = nullptr;
    switch (s.kind) {
      case gesher::bionic::ArtLayerKind::kHook:
      case gesher::bionic::ArtLayerKind::kCall: want = layer->functions[s.function]; break;
      case gesher::bionic::ArtLayerKind::kLoadClass: want = layer->load_class; break;
      case gesher::bionic::ArtLayerKind::kInstance: want = layer->instance; break;
      case gesher::bionic::ArtLayerKind::kAddress:
        want = reinterpret_cast<void*>(&FakeBridge);
        break;
    }
    if (at == want && at != nullptr) ++resolved;
    else Check(s.name, false, Hex(at) + " vs " + Hex(want));
    if (!s.local && h == 1) ++through_gnu;
    if (s.local && h == 3) ++through_symtab;
  }
  Check("every symbol resolves to the layer's address",
        resolved == static_cast<int>(gesher::bionic::kArtLayerSymbolCount),
        std::to_string(resolved));
  Check("the global ones through DT_GNU_HASH, the device's static ones through .symtab",
        through_gnu + through_symtab == static_cast<int>(gesher::bionic::kArtLayerSymbolCount),
        std::to_string(through_gnu) + "+" + std::to_string(through_symtab));
  Check("art_quick_to_interpreter_bridge is ART's bridge (base + st_value)",
        symbol("art_quick_to_interpreter_bridge") == reinterpret_cast<void*>(&FakeBridge));

  // The calls.
  {
    auto call_all = Fn<int(SYSV*)(CallResults*, void*, void*, void*, void*, void*, void*)>(
        lib, "gesher_lsplant_call_all");
    CallResults r{};
    const int rc = call_all(&r, reinterpret_cast<void*>(kProxyEnv), reinterpret_cast<void*>(0x3d01),
                            reinterpret_cast<void*>(0xc1), reinterpret_cast<void*>(0xc2),
                            reinterpret_cast<void*>(0xc3), g_probe);
    Check("the library calls every function", rc == 0, std::to_string(rc));
    Check("GetMethodShorty: ART's JNIEnv for the library's, the jmethodID, the shorty back",
          g_rec[6].a[0] == kRealEnv && g_rec[6].a[1] == 0x3d01 && r.shorty != nullptr &&
              std::strcmp(r.shorty, "ZJL") == 0,
          Hex(g_rec[6].a[0]));
    Check("Thread::CurrentFromGdb", g_rec[7].calls == 1 && r.thread == reinterpret_cast<void*>(0x7007));
    Check("GetDescriptor of a class from a dex file: its string, the storage untouched",
          r.descriptor_short == kDexDescriptor && r.descriptor_short_size == 0);
    Check("GetDescriptor built in the storage (long): in the library's std::string",
          r.descriptor_long_owned &&
              std::strcmp(r.descriptor_long, "[[Lcom/example/an/array/of/a/rather/long/ClassName;") == 0,
          r.descriptor_long);
    Check("GetDescriptor built in the storage (short), replacing a long value",
          r.descriptor_small_owned && std::strcmp(r.descriptor_small, "[I") == 0, r.descriptor_small);
    Check("GetClassDef", g_rec[9].a[0] == 0xc1 && r.class_def == reinterpret_cast<void*>(0xc1 + 0x1000));
    Check("SetRuntimeDebugState on a zeroed buffer: its offset found as LSPlant finds it",
          r.debug_state_offset == static_cast<int>(kDebugStateOffset),
          std::to_string(r.debug_state_offset));
    Check("SetRuntimeDebugState: the Runtime and the state",
          g_rec[10].a[0] == reinterpret_cast<uint64_t>(g_probe) && g_rec[10].a[1] == 2);
    Check("ScopedGCCriticalSection(self, cause, type) then ScopedSuspendAll(cause, long), "
          "ended in reverse, as ART objects",
          g_rec[13].a[0] == 0x7101 && g_rec[13].a[1] == 10 && g_rec[13].a[2] == 9 &&
              g_rec[13].a[3] == 1 && std::strcmp(reinterpret_cast<const char*>(g_rec[11].a[0]),
                                                 "gesher test") == 0 &&
              g_rec[11].a[1] == 1 && g_rec[11].a[2] == 2 && g_rec[12].a[0] == 0xa110 &&
              g_rec[12].a[1] == 3 && g_rec[14].a[0] == 0x9c00 && g_rec[14].a[1] == 4);
    Check("JitCodeCache::MoveObsoleteMethod", g_rec[15].a[0] == 0x7201 && g_rec[15].a[1] == 0x7202 &&
                                                  g_rec[15].a[2] == 0x7203);
    Check("DexFile_setTrusted: ART's JNIEnv, the class, the cookie",
          g_rec[16].a[0] == kRealEnv && g_rec[16].a[1] == 0x7301 && g_rec[16].a[2] == 0x7302);
    Check("PrettyMethod: the method, with_signature, a std::string returned by value",
          g_rec[17].a[0] == 0x7401 && g_rec[17].a[1] == 1 &&
              std::strcmp(r.pretty, "void com.example.Hooked.method(int, java.lang.String)") == 0,
          r.pretty);
    Check("Runtime::instance_ holds the Runtime", r.runtime_instance == g_runtime);
    Check("art_quick_to_interpreter_bridge, as the library resolved it",
          r.bridge == reinterpret_cast<void*>(&FakeBridge));
  }

  // Hooks: all but ProcessProfilingInfo first.
  auto hook = Fn<int(SYSV*)(int)>(lib, "gesher_lsplant_hook");
  auto near_page = Fn<uintptr_t(SYSV*)()>(lib, "gesher_lsplant_near_page");
  auto near_error = Fn<int(SYSV*)()>(lib, "gesher_lsplant_near_error");
  auto calls = Fn<int(SYSV*)(int)>(lib, "gesher_lsplant_hook_calls");
  auto tls_calls = Fn<int(SYSV*)(int)>(lib, "gesher_lsplant_hook_tls_calls");
  auto arg = Fn<uint64_t(SYSV*)(int, int)>(lib, "gesher_lsplant_hook_arg");
  const int hooked = hook(0x1f);
  Check("Dobby-style hooks of five functions (near slot mapped with MAP_FIXED in a maps gap)",
        hooked == 0, std::to_string(hooked) + " errno " + std::to_string(near_error()));
  const uintptr_t near = near_page();
  Check("the near slot's page is within 2 GiB below the stand-in",
        near != 0 && near < layer->base && layer->base - near <= (uint64_t{2} << 30), Hex(near));
  Check("patching the stand-in turned ART's hooks on",
        gesher::bionic::ArtSymbolLayerArmed() && gesher_art_layer_hooks[0].load() != nullptr);

  using SetStatusD = bool (*)(uint64_t, uint8_t, void*);
  using RegisterD = bool (*)(void*, void*, void*, const void*, const void**);
  using UnregisterD = bool (*)(void*, void*, void*);
  using FixupD = bool (*)(void*, void*, uint64_t);
  using CollectD = bool (*)(void*, void*);
  using ProfileD = bool (*)(void*, bool, uint16_t*, bool*);
  auto d = [](int i) { return gesher_art_layer_hooks[i].load(std::memory_order_acquire); };

  // ProcessProfilingInfo is not hooked yet: ART runs its own body.
  bool profile_result = false;
  uint16_t new_methods = 0;
  Check("a function not hooked: the dispatcher leaves the call to ART's body",
        !reinterpret_cast<ProfileD>(d(5))(reinterpret_cast<void*>(0x5a01), true, &new_methods,
                                          &profile_result) &&
            calls(5) == 0 && g_rec[5].calls == 0);

  const bool s0 = reinterpret_cast<SetStatusD>(d(0))(0x4801, 15, reinterpret_cast<void*>(0x4802));
  Check("SetStatus as ART calls it: the hook gets the Handle, the status and the Thread",
        s0 && calls(0) == 1 && arg(0, 0) == 0x4801 && arg(0, 1) == 15 && arg(0, 2) == 0x4802);
  Check("SetStatus: the backup reaches ART's original with them, then ART's body runs",
        g_rec[0].calls == 1 && g_rec[0].a[0] == 0x4801 && g_rec[0].a[1] == 15 &&
            g_rec[0].a[2] == 0x4802 && g_rec[0].body == 1);

  const void* registered = nullptr;
  const bool s1 = reinterpret_cast<RegisterD>(d(1))(
      reinterpret_cast<void*>(0x4901), reinterpret_cast<void*>(0x4902),
      reinterpret_cast<void*>(0x4903), reinterpret_cast<const void*>(0x4904), &registered);
  Check("RegisterNative: hook, original and ART's body with this, Thread, ArtMethod, code; "
        "its result back",
        s1 && calls(1) == 1 && arg(1, 0) == 0x4901 && arg(1, 3) == 0x4904 &&
            g_rec[1].a[0] == 0x4901 && g_rec[1].a[1] == 0x4902 && g_rec[1].a[2] == 0x4903 &&
            g_rec[1].a[3] == 0x4904 && g_rec[1].body == 1 &&
            registered == reinterpret_cast<const void*>(0x1f1f),
        Hex(registered));

  const bool s2 = reinterpret_cast<UnregisterD>(d(2))(reinterpret_cast<void*>(0x4a01),
                                                      reinterpret_cast<void*>(0x4a02),
                                                      reinterpret_cast<void*>(0x4a03));
  Check("UnregisterNative: hook, original and ART's body with this, Thread, ArtMethod",
        s2 && calls(2) == 1 && arg(2, 2) == 0x4a03 && g_rec[2].a[0] == 0x4a01 &&
            g_rec[2].a[1] == 0x4a02 && g_rec[2].a[2] == 0x4a03 && g_rec[2].body == 1);

  const bool s3 = reinterpret_cast<FixupD>(d(3))(reinterpret_cast<void*>(0x4b01),
                                                 reinterpret_cast<void*>(0x4b02), 0x4b03);
  Check("FixupStaticTrampolines: hook, original and ART's body with this, Thread, the ObjPtr",
        s3 && calls(3) == 1 && arg(3, 2) == 0x4b03 && g_rec[3].a[0] == 0x4b01 &&
            g_rec[3].a[1] == 0x4b02 && g_rec[3].a[2] == 0x4b03 && g_rec[3].body == 1);

  // DoCollection on a thread that never ran loaded code (ART's JIT thread does).
  bool s4 = false;
  std::thread([&] {
    s4 = reinterpret_cast<CollectD>(d(4))(reinterpret_cast<void*>(0x4c01),
                                          reinterpret_cast<void*>(0x4c02));
  }).join();
  Check("DoCollection on an ART-only thread: the hook runs there (its thread_local works)",
        s4 && calls(4) == 1 && tls_calls(4) == 1 && arg(4, 0) == 0x4c01 && arg(4, 1) == 0x4c02);
  Check("DoCollection: the original and ART's body with this and Thread",
        g_rec[4].a[0] == 0x4c01 && g_rec[4].a[1] == 0x4c02 && g_rec[4].body == 1);

  // Then ProcessProfilingInfo too.
  const int hooked_last = hook(0x20);
  Check("ProcessProfilingInfo hooked as well (its near slot from the same page)",
        hooked_last == 0 && near_page() == near, std::to_string(hooked_last));
  profile_result = false;
  const bool s5 = reinterpret_cast<ProfileD>(d(5))(reinterpret_cast<void*>(0x5a01), true,
                                                   &new_methods, &profile_result);
  Check("ProcessProfilingInfo: hook, original and ART's body with this, force_save, the "
        "counter; its result back",
        s5 && profile_result && calls(5) == 1 && arg(5, 1) == 1 &&
            arg(5, 2) == reinterpret_cast<uint64_t>(&new_methods) && g_rec[5].a[0] == 0x5a01 &&
            g_rec[5].a[1] == 1 && g_rec[5].a[2] == reinterpret_cast<uint64_t>(&new_methods) &&
            g_rec[5].body == 1);

  // After hooking, a resolver still finds the stand-in at its base.
  Check("after the hooks, ElfImg still finds libart.so at its base",
        find() == 0 && base() == layer->base, Hex(base()) + " " + perms());

  // A second round: the original's pass-through was used once, not kept.
  reinterpret_cast<SetStatusD>(d(0))(0x4811, 7, reinterpret_cast<void*>(0x4812));
  Check("a second SetStatus goes through the hook again (the original's pass is used up)",
        calls(0) == 2 && g_rec[0].calls == 2 && g_rec[0].body == 2 && arg(0, 0) == 0x4811);

  std::printf(g_failures == 0 ? "art_symbol_layer_test all passed\n"
                              : "art_symbol_layer_test: %d failed\n",
              g_failures);
  return g_failures == 0 ? 0 : 1;
}
