// gesher bionic shim: what the native2 additions (extra_bionic.cc,
// extra_sys_bionic.cc, zlib_bionic.cc) share with the rest of the shim
// (docs/native-libs.md, ADR 0057).
#pragma once

#include "shim_internal.h"

#include <string>
#include <vector>

namespace gesher::elf {
struct Library;
struct LoadOptions;
}  // namespace gesher::elf

namespace gesher::bionic {

// Registered before every other part of the shim (shim.cc's Table()), so a
// name the core files define keeps their definition: these fill gaps only.
void RegisterExtra(SymbolTable& table);     // extra_bionic.cc
void RegisterExtraSys(SymbolTable& table);  // extra_sys_bionic.cc
void RegisterZlib(SymbolTable& table);      // zlib_bionic.cc

// --- dlopen of the platform's libraries ---------------------------------------
// The NDK libraries the shim implements symbol by symbol (libc.so, libEGL.so,
// libz.so, ...) have no file: dlopen() of one of them by name or by its
// /system/lib64 path gives a handle of its own, valid for dlsym() and dlclose().
// nullptr if `path` names no such library, or the shim lacks it in this
// process (libEGL.so outside dalvikvm, libvulkan.so).
void* PlatformLibraryHandle(const char* path);
// Is `handle` one PlatformLibraryHandle returned?
bool IsPlatformLibraryHandle(const void* handle);
// The soname of such a handle ("libEGL.so").
const char* PlatformLibraryName(const void* handle);

// Directories app libraries were loaded from (the APK's extracted lib/<abi>,
// as the JNI bridge and dlopen() with a path saw them) and $LD_LIBRARY_PATH:
// where dlopen() of a bare name not loaded yet looks, as the app's linker
// namespace's search path does on Android. Most recent first.
void NoteLibraryDirectory(const std::string& dir);
std::vector<std::string> LibraryDirectories();

// --- libraries stored in an APK (zip_library.cc) --------------------------------
// A path with "!/" may name a library inside a zip ("base.apk!/lib/x86_64/
// libfoo.so"), as bionic's linker reads such paths (open_library_in_zipfile).
bool IsZipLibraryPath(const char* path);
// Loads such a library: the zip is the file before the first "!/", the entry
// what follows it; the normalized path must be shorter than 512 bytes and the
// entry stored (not compressed) at a 4096-aligned offset. The library is then
// mapped from the zip, from the same descriptor its entry was read through
// (gesher::elf::LoadFileRange), named by the zip's realpath + "!/" + the
// entry, with `options` (its DT_NEEDED are looked up along
// options.search_paths: the app's library directories, never the zip).
enum class ZipLibraryMode {
  kLoad,       // dlopen
  kNoLoad,     // RTLD_NOLOAD: only a library already loaded
  kForceLoad,  // ANDROID_DLEXT_FORCE_LOAD: a second copy is asked for
  kForceNoLoad,  // both: as bionic, a loaded library is not looked for either
};
enum class ZipLibraryResult {
  kNotHandled,    // no "!/", or no usable entry and `path` is itself a regular
                  // file: nothing done, the caller loads it as any other
  kLoaded,        // *library is the object
  kFailed,        // *error is set, without the "dlopen failed: " prefix: for a
                  // path that names no usable entry, bionic's `library "<path>"
                  // not found`; with kNoLoad and nothing loaded (kForceNoLoad:
                  // always), bionic's
                  // `library "<path>" wasn't loaded and RTLD_NOLOAD prevented it`
  kAlreadyLoaded, // kForceLoad and the library is loaded (no reference is
                  // taken): this loader cannot load a second copy
};
ZipLibraryResult LoadZipLibrary(const char* path, const gesher::elf::LoadOptions& options,
                                ZipLibraryMode mode, gesher::elf::Library** library,
                                std::string* error);

// --- system properties --------------------------------------------------------
// Where __system_property_* read and write. dalvikvm's runtime has the
// properties gesher-app loads from build.prop (android::base); libandroid.cc
// installs those accessors. Without them (elf_load_test, gesher-exec) the
// shim reads $ANDROID_ROOT/build.prop itself.
using PropertyGetter = bool (*)(const char* name, std::string* value);
using PropertySetter = bool (*)(const char* name, const char* value);
void SetPropertyAccessors(PropertyGetter get, PropertySetter set);
// __system_property_get's work: the value (at most 91 bytes + NUL) and its length.
int SystemPropertyGetValue(const char* name, char* value);

}  // namespace gesher::bionic
