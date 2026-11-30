// gesher: a stand-in libart.so for apps whose packer hooks ART by symbol
// (compat/bionic/art_shim.cc, docs/decisions/0086-packer-art-hooks.md).
//
// Ijiami (爱加密) ships the app's dex files with their method bodies left out.
// Its native shell finds libart.so in /proc/self/maps, reads the symbol of
// art::ClassLinker::LoadClass from it and hooks that function: before ART
// reads a class, the hook writes the class's method bodies back into the dex
// file. Gesher's ART is part of dalvikvm.exe, not an ELF libart.so, so the
// shell finds nothing to hook, says nothing, and ART later rejects the empty
// methods (VerifyError: "Constructor returning without calling superclass
// constructor").
//
// The stand-in is a small ELF object written and loaded here: it exports that
// symbol as a System V function that does nothing. ART calls it at the start
// of ClassLinker::LoadClass with the device's arguments (patches/art/0800);
// when the packer has hooked it, the packer's code runs there, as on a device.
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace gesher::bionic {

// The symbol the stand-in exports: art::ClassLinker::LoadClass(Thread*,
// const DexFile&, const dex::ClassDef&, Handle<mirror::Class>).
extern const char kArtLoadClassSymbol[];

// Is `path` the native shell of a packer that hooks ART by symbol (its base
// name: Ijiami's libexec.so, libexecmain.so and their _x86 variants, NetEase
// Yidun's libnesec.so)? Which stand-in it gets depends on its machine.
bool IsArtHookingPacker(const char* path);

// The ELF machine (e_machine) of the shells named `path` that a stand-in
// covers, or 0 when none: EM_X86_64 for Ijiami's names, EM_AARCH64 for NetEase
// Yidun's libnesec.so (ADR 0086). A shell of another machine gets no stand-in.
uint16_t ArtHookingPackerMachine(const char* path);

// The stand-ins' directories under `dir` are named "<kind>-<16 hex digits>"
// (a 64-bit hash of their contents), kind being one of these.
extern const char kArtShimKindX86_64[];
extern const char kArtShimKindArm64[];

// Removes stand-in directories under `dir` an earlier Gesher left: those of
// `keep`'s kind other than `keep`, and the 8-hex-digit names used before
// kinds, when untouched for `min_age`. A file a process still has mapped is
// not deleted (Windows refuses), and that directory stays; failures are
// ignored. The loaders call it after loading their stand-ins, and mark the
// directory they use as written when they start using it.
void PruneArtShimDirectories(const std::string& dir, const std::string& keep,
                             std::chrono::seconds min_age);

// --- the x86-64 ART symbol layer (docs/decisions/0098-art-symbol-layer.md) ---
//
// The x86-64 stand-in libart.so is present in every app process that loads an
// x86-64 library (as libart.so is in every process on a device). It exports
// what ART-hooking frameworks (LSPlant, used by LSPatch and LSPosed; Pine,
// SandHook, ...) resolve from libart.so by reading /proc/self/maps and the
// file itself: functions they call, functions they hook inline, and
// Runtime::instance_ and art_quick_to_interpreter_bridge. Its LoadClass is the
// packers' (ADR 0086). Each other function is System V code: a hookable
// prologue (16 bytes of whole instructions) and a jump through its GOT slot to
// a host function (compat/bionic/art_symbol_layer.cc) that does on Gesher's ART
// what ART's function does on a device. ART calls the hookable ones through
// their prologue once loaded code has patched one (patches/art/0805).

// What a symbol of the layer is.
enum class ArtLayerKind : uint8_t {
  kHook,       // a function ART calls through the stand-in once it is patched
  kCall,       // a function only loaded code calls
  kLoadClass,  // the packers' LoadClass (ADR 0086): a body of NOPs, no GOT slot
  kInstance,   // Runtime::instance_: 8 bytes in .data, the Runtime pointer
  kAddress,    // art_quick_to_interpreter_bridge: ART's own address, no code
};

// The layer's functions, in GOT order; hooks first (a hook's index is also its
// index in ART's gesher_art_layer_hooks).
enum ArtLayerFunction : int {
  kArtLayerSetStatus,               // mirror::Class::SetStatus(Handle, ClassStatus, Thread*)
  kArtLayerRegisterNative,          // ClassLinker::RegisterNative(Thread*, ArtMethod*, const void*)
  kArtLayerUnregisterNative,        // ClassLinker::UnregisterNative(Thread*, ArtMethod*)
  kArtLayerFixupStaticTrampolines,  // ClassLinker::FixupStaticTrampolines(Thread*, ObjPtr<Class>)
  kArtLayerDoCollection,            // jit::JitCodeCache::DoCollection(Thread*)
  kArtLayerProcessProfilingInfo,    // ProfileSaver::ProcessProfilingInfo(bool, uint16_t*)
  kArtLayerHookCount,
  kArtLayerGetMethodShorty = kArtLayerHookCount,  // GetMethodShorty(JNIEnv*, jmethodID)
  kArtLayerCurrentFromGdb,          // Thread::CurrentFromGdb()
  kArtLayerGetDescriptor,           // mirror::Class::GetDescriptor(std::string*)
  kArtLayerGetClassDef,             // mirror::Class::GetClassDef()
  kArtLayerSetRuntimeDebugState,    // Runtime::SetRuntimeDebugState(RuntimeDebugState)
  kArtLayerSuspendAllBegin,         // ScopedSuspendAll::ScopedSuspendAll(const char*, bool)
  kArtLayerSuspendAllEnd,           // ScopedSuspendAll::~ScopedSuspendAll()
  kArtLayerGcCriticalSectionBegin,  // gc::ScopedGCCriticalSection(Thread*, GcCause, CollectorType)
  kArtLayerGcCriticalSectionEnd,    // gc::ScopedGCCriticalSection::~ScopedGCCriticalSection()
  kArtLayerMoveObsoleteMethod,      // jit::JitCodeCache::MoveObsoleteMethod(ArtMethod*, ArtMethod*)
  kArtLayerDexFileSetTrusted,       // DexFile_setTrusted(JNIEnv*, jclass, jobject)
  kArtLayerPrettyMethod,            // ArtMethod::PrettyMethod(ArtMethod*, bool)
  kArtLayerFunctionCount,
};

struct ArtLayerSymbol {
  const char* name;  // as on an Android 16 x86-64 device (LP64 mangling)
  ArtLayerKind kind;
  int function;      // its ArtLayerFunction (kHook, kCall); aliases share one
  bool local;        // only in .symtab (a static function on a device)
};
// Every symbol the layer defines.
extern const ArtLayerSymbol kArtLayerSymbols[];
extern const size_t kArtLayerSymbolCount;

// Where an image puts things (offsets from its load base).
struct ArtLayerLayout {
  size_t function[kArtLayerFunctionCount] = {};  // each function's code
  size_t load_class = 0;
  size_t instance = 0;   // Runtime::instance_
  size_t got = 0;        // the GOT page (read-only once loaded)
  size_t text_end = 0;   // end of the read-execute segment, from offset 0
  size_t size = 0;       // the whole image
};
// Every function's first bytes (whole instructions), which an inline hook
// replaces; the jump through the GOT follows.
constexpr size_t kArtLayerPrologue = 16;

// The image for a load at `base`: art_quick_to_interpreter_bridge's st_value
// is `bridge` - `base` (modulo 2^64), so that base + st_value, what a resolver
// computes from the maps line and the file, is ART's bridge; absent when
// `bridge` is 0. Its size does not depend on `base` or `bridge`.
std::string ArtLayerImage(uint64_t base, uint64_t bridge, ArtLayerLayout* layout);

// The import a function's GOT slot is bound through while the layer loads
// (ResolveArtShimImport): "__gesher_art_layer_<NN>".
std::string ArtLayerImportName(int function);

// What the loaded layer reaches.
struct ArtLayerTargets {
  void* functions[kArtLayerFunctionCount] = {};  // System V host functions
  void* runtime = nullptr;                       // Runtime::instance_'s value
  uint64_t bridge = 0;                           // art_quick_to_interpreter_bridge
};

// The loaded layer.
struct ArtLayer {
  uintptr_t base = 0;
  std::string path;
  void* functions[kArtLayerFunctionCount] = {};
  void* load_class = nullptr;
  void* instance = nullptr;
  uintptr_t text_begin = 0, text_end = 0;  // the read-execute segment
  uint8_t pristine[kArtLayerFunctionCount][kArtLayerPrologue] = {};
};

// The load bases tried for `bridge`, best first: 64-KiB aligned, high in the
// address space and a fixed distance below (else above) the bridge. The image
// depends only on bridge - base, so with the first base it is the same in
// every process of one dalvikvm build (ASLR moves images by 64 KiB multiples);
// and the 2 GiB below a function, where an inline hooker looks for free
// address space for its near data (Dobby's NearMemoryAllocator), is free there.
std::vector<uint64_t> ArtLayerBaseCandidates(uint64_t bridge);

// Writes the image under `dir` (a directory named after its contents, the file
// named libart.so, as /proc/self/maps then names it), reserves its load
// address, loads it there with the ELF loader, its GOT bound to `targets` and
// then made read-only, checks that what was mapped is this image (the
// directory is shared by every app) and sets Runtime::instance_. `watch`, if
// given, is called when loaded code makes the layer's code writable
// (elf::WatchCodeWrites), installed before the layer is published. Once per
// process: later calls return the same layer. nullptr with *error set on
// failure: before the object is loaded a later call may try again; after it
// (a check failed) the failure is final.
const ArtLayer* LoadArtLayer(const std::string& dir, const ArtLayerTargets& targets,
                             std::string* error, void (*watch)() = nullptr);
// The layer, once loaded; else nullptr.
const ArtLayer* LoadedArtLayer();

// The arm64 stand-in, for a shell that runs translated (NetEase Yidun's
// arm64-v8a libnesec.so). Besides LoadClass, that shell calls
// art::Runtime::DisableVerifier() on the Runtime before it opens its dex files
// from memory (ART then opens them without verifying them, as
// OatFileManager::OpenDexFilesFromOat does when verification is disabled) and
// reads OatHeader::kOatVersion. The stand-in exports them too; its Runtime
// functions forward through GOT slots to the host functions named below, which
// the bridge registers (compat/bionic/jni_bridge.cc).
extern const char kArtDisableVerifierSymbol[];
extern const char kArtIsVerificationEnabledSymbol[];
extern const char kArtIsVerificationSoftFailSymbol[];
extern const char kArtOatVersionSymbol[];
// art::Runtime::instance_, the Runtime pointer the shell calls them on.
extern const char kArtRuntimeInstanceSymbol[];
// art::DexFileLoader::OpenCommon (Android 16's, with a DexFileContainer), which
// the shell hooks so that the dex files it opens from memory are opened where
// its own buffers are (its LoadClass hook finds a dex file by that address).
// On a device it is libdexfile.so's, not libart.so's, and the shell looks for
// it only there (in /proc/self/maps), so a second stand-in, libdexfile.so,
// exports it. ART calls it through that stand-in's entry below
// (patches/art/0803): the entry makes the device's call, with the result's
// storage in X8, so a hook runs as there; the stand-in's own body calls ART's
// function back through the import named below.
extern const char kArtOpenCommonSymbol[];
extern const char kArtOpenCommonEntrySymbol[];
extern const char kArtShimOpenCommonImport[];
extern const char kArtShimDisableVerifierImport[];
extern const char kArtShimIsVerificationEnabledImport[];
extern const char kArtShimIsVerificationSoftFailImport[];

// Its bytes: an ELF64 AArch64 ET_DYN object, a read-execute PT_LOAD from
// offset 0 as ArtShimImage's, and a read-write page holding the GOT.
// `oat_version` is the 4 bytes of OatHeader::kOatVersion it exports.
std::string ArtShimImageArm64(const std::string& oat_version);
// The stand-in libdexfile.so: OpenCommon and its entry, as an object of the
// same form.
std::string DexFileShimImageArm64();

// The host (System V) functions the arm64 stand-ins' imports are bound to,
// by the import names above.
struct ArtShimArm64Imports {
  void* disable_verifier = nullptr;           // kArtShimDisableVerifierImport
  void* is_verification_enabled = nullptr;    // kArtShimIsVerificationEnabledImport
  void* is_verification_soft_fail = nullptr;  // kArtShimIsVerificationSoftFailImport
  void* open_common = nullptr;                // kArtShimOpenCommonImport
};

// As LoadArtLayer, for the arm64 stand-in: binds its imports to `imports`, sets
// its Runtime::instance_ to `runtime` and returns the guest address of its
// LoadClass, and in *open_common_entry that of its OpenCommon entry
// (gesher::arm64::HostEntry gives ART a System V entry to each). A failure
// after libdexfile.so loaded keeps that object for the next call, which loads
// only what is missing (an object is never loaded twice).
void* LoadArtShimArm64(const std::string& dir, const std::string& oat_version, void* runtime,
                       const ArtShimArm64Imports& imports, void** open_common_entry,
                       std::string* path, std::string* error);

// The ELF loader's bionic resolver asks this first (compat/bionic/shim.cc): one
// of the stand-ins' imports, while LoadArtShimArm64 or LoadArtLayer loads them
// on this thread;
// nullptr for any other name, thread or time. The imports are in no symbol
// table, so neither an app's dlsym nor any other object's imports reach them.
void* ResolveArtShimImport(const char* name);

}  // namespace gesher::bionic
