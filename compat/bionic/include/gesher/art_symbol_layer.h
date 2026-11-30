// gesher: the host side of the x86-64 ART symbol layer
// (compat/bionic/art_symbol_layer.cc, docs/decisions/0098-art-symbol-layer.md).
//
// The stand-in libart.so (gesher/art_shim.h) gives ART-hooking frameworks the
// symbols they resolve from libart.so on a device. Its functions jump to the
// System V functions here, which do what ART's function of that name does
// there, on Gesher's ART (compat/art/art_symbol_layer.cc): JNIEnv arguments
// are translated to ART's own, a std::string result is built in the caller's
// libc++ layout with the caller's allocator, and ART's scoped objects are kept
// as host objects by the caller's address (the caller's storage has the size
// of its build of ART). Once loaded code makes the stand-in's code writable (an
// inline hook), ART's hookable functions ask the dispatchers here first
// (patches/art/0805): a function whose first bytes were changed is called
// through the stand-in, on a thread set up for loaded code, and its original
// (the hook's trampoline back into the stand-in) reaches ART's own body.
#pragma once

#include <gesher/art_shim.h>

#include <string>

namespace gesher::bionic {

// ART's JNIEnv for one a loaded library holds (the JNI bridge's proxy, or ART's
// own), as the JNI bridge maps them.
using ArtLayerRealEnv = void* (*)(void* env);

// Loads the layer into this process once (LoadArtLayer under `dir`), its
// functions bound to the host functions here and `real_env` translating their
// JNIEnv arguments, and watches its code for writes. Later calls return the
// same layer; nullptr with *error set on failure.
const ArtLayer* EnsureArtSymbolLayer(const std::string& dir, ArtLayerRealEnv real_env,
                                     std::string* error);

// Whether ART's hooks call the dispatchers (loaded code has made the stand-in's
// code writable since it loaded).
bool ArtSymbolLayerArmed();

// The host function each of the layer's functions jumps to (System V), as
// EnsureArtSymbolLayer binds them; for tests.
void* ArtSymbolLayerTarget(int function);

}  // namespace gesher::bionic
