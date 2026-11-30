// gesher: ART's side of the x86-64 ART symbol layer (ADR 0098).
//
// The stand-in libart.so (compat/bionic/art_shim.cc) exports the functions
// ART-hooking frameworks resolve by symbol. Its functions reach host System V
// functions (compat/bionic/art_symbol_layer.cc), which call these: each does
// what the device's function of that name does, on Gesher's ART. They take and
// return plain values (pointers, integers, a host std::string), so the bionic
// side needs no ART headers.
//
// gesher_art_layer_hooks (defined by patches/art/0805 in class_linker.cc,
// indexed by gesher::bionic::ArtLayerFunction) are the hooks that patch adds
// at the start of the functions frameworks hook: null until loaded code
// patches the stand-in, then the bionic side's dispatchers, which call the
// stand-in's function (and so the framework's hook) and return true, or false
// when ART's own body should run (not hooked, or the hook's call of the
// original, which the gesher_art_layer_original_* functions below make).

#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>

#include "art_method-inl.h"
#include "class_linker.h"
#include "entrypoints/runtime_asm_entrypoints.h"
#include "gc/scoped_gc_critical_section.h"
#include "handle.h"
#include "jit/jit_code_cache.h"
#include "jit/profile_saver.h"
#include "jni/jni_internal.h"
#include "mirror/class-inl.h"
#include "obj_ptr-inl.h"
#include "runtime.h"
#include "scoped_thread_state_change-inl.h"
#include "thread-current-inl.h"
#include "thread_list.h"

namespace art {
namespace {

// Two hooked functions are private members; their originals are called
// through member pointers taken in an explicit instantiation, where access is
// not checked ([temp.spec.general]/6).
template <typename Tag, typename Tag::Type kMember>
struct PrivateMember {
  friend typename Tag::Type Get(Tag) { return kMember; }
};
struct FixupStaticTrampolinesTag {
  using Type = void (ClassLinker::*)(Thread*, ObjPtr<mirror::Class>);
  friend Type Get(FixupStaticTrampolinesTag);
};
struct ProcessProfilingInfoTag {
  using Type = bool (ProfileSaver::*)(bool, uint16_t*);
  friend Type Get(ProcessProfilingInfoTag);
};
template struct PrivateMember<FixupStaticTrampolinesTag, &ClassLinker::FixupStaticTrampolines>;
template struct PrivateMember<ProcessProfilingInfoTag, &ProfileSaver::ProcessProfilingInfo>;

static_assert(sizeof(Handle<mirror::Class>) == sizeof(uint64_t));
static_assert(sizeof(ObjPtr<mirror::Class>) == sizeof(uint64_t));

// A Handle or ObjPtr from the bits the device's System V call passes it by
// value in (a trivially copyable one-word class).
template <typename T>
T FromBits(uint64_t bits) {
  T value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

}  // namespace
}  // namespace art

using art::ArtMethod;
using art::ClassLinker;
using art::Thread;

// --- the hooked functions' originals --------------------------------------------
// ART's own function, with the hook's arguments. Its hook in patches/art/0805
// asks the dispatcher first, which lets this call through.

extern "C" void gesher_art_layer_original_set_status(uint64_t h_this, uint8_t status, void* self) {
  art::mirror::Class::SetStatus(art::FromBits<art::Handle<art::mirror::Class>>(h_this),
                                static_cast<art::ClassStatus>(status), static_cast<Thread*>(self));
}

extern "C" const void* gesher_art_layer_original_register_native(void* linker, void* self,
                                                                 void* method, const void* code) {
  return static_cast<ClassLinker*>(linker)->RegisterNative(
      static_cast<Thread*>(self), static_cast<ArtMethod*>(method), code);
}

extern "C" void gesher_art_layer_original_unregister_native(void* linker, void* self,
                                                            void* method) {
  static_cast<ClassLinker*>(linker)->UnregisterNative(static_cast<Thread*>(self),
                                                       static_cast<ArtMethod*>(method));
}

extern "C" void gesher_art_layer_original_fixup_static_trampolines(void* linker, void* self,
                                                                   uint64_t klass) {
  (static_cast<ClassLinker*>(linker)->*Get(art::FixupStaticTrampolinesTag{}))(
      static_cast<Thread*>(self), art::FromBits<art::ObjPtr<art::mirror::Class>>(klass));
}

extern "C" void gesher_art_layer_original_do_collection(void* code_cache, void* self) {
  static_cast<art::jit::JitCodeCache*>(code_cache)->DoCollection(static_cast<Thread*>(self));
}

extern "C" bool gesher_art_layer_original_process_profiling_info(void* saver, bool force_save,
                                                                 uint16_t* new_methods) {
  return (static_cast<art::ProfileSaver*>(saver)->*Get(art::ProcessProfilingInfoTag{}))(
      force_save, new_methods);
}

// --- the functions frameworks call -------------------------------------------------

// art::GetMethodShorty (native_bridge_art_interface.cc), with ART's JNIEnv.
extern "C" const char* gesher_art_layer_method_shorty(JNIEnv* env, jmethodID mid) {
  art::ScopedObjectAccess soa(env);
  return art::jni::DecodeArtMethod(mid)->GetShorty();
}

extern "C" void* gesher_art_layer_thread_current() { return Thread::Current(); }

extern "C" const char* gesher_art_layer_class_descriptor(void* klass, std::string* storage) {
  return static_cast<art::mirror::Class*>(klass)->GetDescriptor(storage);
}

extern "C" const void* gesher_art_layer_class_def(void* klass) {
  return static_cast<art::mirror::Class*>(klass)->GetClassDef();
}

// Runtime::SetRuntimeDebugState on `runtime`, which a framework may point at a
// zeroed buffer of its own to find the field's offset (LSPlant does): it
// writes that field only, as on a device.
extern "C" void gesher_art_layer_set_runtime_debug_state(void* runtime, int state) {
  static_cast<art::Runtime*>(runtime)->SetRuntimeDebugState(
      static_cast<art::Runtime::RuntimeDebugState>(state));
}

// ScopedSuspendAll and gc::ScopedGCCriticalSection, as objects of ART's own
// layout: the caller's storage is the framework's (laid out for its build of
// ART), so the bionic side keeps ART's object by the framework's address.
extern "C" void* gesher_art_layer_suspend_all_begin(const char* cause, bool long_suspend) {
  // ART's ValueObjects delete their operator new: global placement new.
  void* storage = ::operator new(sizeof(art::ScopedSuspendAll));
  return ::new (storage) art::ScopedSuspendAll(cause, long_suspend);
}

extern "C" void gesher_art_layer_suspend_all_end(void* scope) {
  static_cast<art::ScopedSuspendAll*>(scope)->~ScopedSuspendAll();
  ::operator delete(scope);
}

extern "C" void* gesher_art_layer_gc_critical_section_begin(void* self, int cause, int type) {
  void* storage = ::operator new(sizeof(art::gc::ScopedGCCriticalSection));
  return ::new (storage) art::gc::ScopedGCCriticalSection(static_cast<Thread*>(self),
                                                          static_cast<art::gc::GcCause>(cause),
                                                          static_cast<art::gc::CollectorType>(type));
}

extern "C" void gesher_art_layer_gc_critical_section_end(void* scope) {
  static_cast<art::gc::ScopedGCCriticalSection*>(scope)->~ScopedGCCriticalSection();
  ::operator delete(scope);
}

extern "C" void gesher_art_layer_move_obsolete_method(void* code_cache, void* old_method,
                                                      void* new_method) {
  static_cast<art::jit::JitCodeCache*>(code_cache)
      ->MoveObsoleteMethod(static_cast<ArtMethod*>(old_method), static_cast<ArtMethod*>(new_method));
}

// DexFile_setTrusted (dalvik_system_DexFile.cc) is the native of
// DexFile.setTrusted(Object): called through it, with ART's JNIEnv.
extern "C" void gesher_art_layer_dex_file_set_trusted(JNIEnv* env, jclass, jobject cookie) {
  // A failure to find the native's Java method is ours, not the caller's: it
  // leaves no exception (the native's own, such as its SecurityException on a
  // runtime that is not debuggable, stays pending as on a device).
  jclass dex_file = env->FindClass("dalvik/system/DexFile");
  if (dex_file == nullptr) {
    env->ExceptionClear();
    return;
  }
  jmethodID set_trusted = env->GetStaticMethodID(dex_file, "setTrusted", "(Ljava/lang/Object;)V");
  if (set_trusted == nullptr) {
    env->ExceptionClear();
  } else {
    env->CallStaticVoidMethod(dex_file, set_trusted, cookie);
  }
  env->DeleteLocalRef(dex_file);
}

extern "C" void gesher_art_layer_pretty_method(void* method, bool with_signature,
                                               std::string* out) {
  *out = ArtMethod::PrettyMethod(static_cast<ArtMethod*>(method), with_signature);
}

extern "C" const void* gesher_art_layer_quick_to_interpreter_bridge() {
  return art::GetQuickToInterpreterBridge();
}
