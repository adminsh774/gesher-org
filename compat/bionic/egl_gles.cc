// gesher: EGL and OpenGL ES for an app's ELF libraries (docs/native-libs.md,
// "Graphics"; ADR 0023). An app's .so imports eglXxx/glXxx from libEGL.so,
// libGLESv1_CM.so, libGLESv2.so or libGLESv3.so; the ELF loader satisfies
// those DT_NEEDED entries symbol by symbol from the bionic shim's table
// (like libc.so), and this file puts System V entries for every EGL and GLES
// function of the Khronos headers there. Each forwards to ANGLE
// (libEGL.dll/libGLESv2.dll next to the executable, Microsoft x64 ABI),
// loaded on first use; the thunks are generated from the headers
// (gen_gl_thunks.py -> gl_thunks.inc).
//
// Handwritten, where Android's EGL and ANGLE's differ:
//  - eglGetDisplay(EGL_DEFAULT_DISPLAY), and eglGetPlatformDisplay(EXT) for
//    EGL_PLATFORM_ANDROID_KHR: ANGLE's Direct3D 11 display on the hardware
//    adapter, initialized here to see that it works, else on WARP (the
//    environment variable GESHER_EGL_DEVICE=warp asks for WARP directly),
//    WARP capped at feature level 10_0 (OpenGL ES 2.0 only); the version the
//    device declares is that display's (gesher_egl_gles_version,
//    egl_gles_version.h: ES 3.0 only on a GPU);
//  - eglCreateWindowSurface / eglCreatePlatformWindowSurface(EXT): the
//    native window is an ANativeWindow*; a Gesher window's (Win32Surface's)
//    HWND gets the ANGLE window surface. The surface holds a reference to the
//    ANativeWindow until eglDestroySurface, and while it exists the window's
//    own WM_PAINT (which paints the CPU back buffer, gesher_window.cc) is
//    switched off by subclassing the HWND, so GDI does not paint over what
//    the swap chain presents;
//  - eglChooseConfig drops the Android-only EGL_RECORDABLE_ANDROID and
//    EGL_FRAMEBUFFER_TARGET_ANDROID attributes (ANGLE rejects them);
//    eglGetConfigAttrib answers them, and EGL_NATIVE_VISUAL_ID as an Android
//    HAL pixel format (what NDK code passes to ANativeWindow_setBuffersGeometry)
//    instead of ANGLE's DXGI format;
//  - eglInitialize / eglTerminate count references to the default display,
//    as Android's libEGL does (egl_display_t::refs): at the last eglTerminate
//    the contexts and surfaces made on it through these entry points (an
//    app's .so, the Java bindings, hwui) are destroyed and, until the next
//    eglInitialize, configs, contexts and surfaces are refused with
//    EGL_NOT_INITIALIZED. ANGLE's display itself stays initialized: Gesher's
//    own GPU work in the process (gpu_interop.cc, composition) shares it,
//    where on Android it runs in another process;
//  - eglGetProcAddress returns the System V thunk of the name;
//  - callbacks the .so passes (glDebugMessageCallback(KHR),
//    eglDebugMessageControlKHR, eglSetBlobCacheFuncsANDROID) are System V
//    code: ANGLE gets Microsoft-ABI trampolines that call them.

#define EGL_NO_PLATFORM_SPECIFIC_TYPES 1  // EGLNative*Type are void*, as on Android
// The extension prototypes, for decltype(&::eglXxx) (MS() below).
#define EGL_EGLEXT_PROTOTYPES 1
#define GL_GLEXT_PROTOTYPES 1

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <GLES/gl.h>
#include <GLES/glext.h>

#include "abi_types.h"

#include <gesher/bionic_shim.h>
#include <gesher/egl_angle.h>
#include <gesher/perf_trace.h>
#include <gesher/elf_loader.h>
#include <gesher/symbol_table.h>
#include <gesher/system_properties.h>
#include <gesher/gles_version_property.h>

#include <android/native_window.h>

#include "gesher_native_window.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN 1
#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>

#include "egl_child_surface.h"  // surfaces track: windows without an HWND
#include "egl_gles_version.h"   // the declared OpenGL ES version
#include "egl_native_buffer.h"  // ADR 0089: native buffers and fences

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE 0x3208
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE 0x3209
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE 0x320A
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE 0x320B
#endif

// EGL_ANGLE_platform_angle's maximum Direct3D feature level to ask for.
constexpr EGLint kEglPlatformAngleMaxVersionMajor = 0x3204;
constexpr EGLint kEglPlatformAngleMaxVersionMinor = 0x3205;
// EGL_EXT_device_query's EGL_DEVICE_EXT and EGL_ANGLE_device_d3d's device.
constexpr EGLint kEglDeviceExt = 0x322C;
constexpr EGLint kEglD3d11DeviceAngle = 0x33A1;

namespace gesher::bionic::gl {

enum Lib : uint8_t { kLibEgl, kLibGles };
struct GlName {
  const char* name;
  Lib lib;
};
struct GlThunk {
  const char* name;
  void* thunk;
};

void* ResolveGl(int index);
extern std::atomic<void*> g_gl_fn[];

// ANGLE's entry point for function `index` (gl_thunks.inc's I_<name>).
inline void* Fn(int index) {
  void* p = g_gl_fn[index].load(std::memory_order_acquire);
  return p != nullptr ? p : ResolveGl(index);
}

}  // namespace gesher::bionic::gl

#include "gl_thunks.inc"

namespace gesher::bionic::gl {

std::atomic<void*> g_gl_fn[kGlCount];

namespace {

// --- ANGLE ---------------------------------------------------------------------------------------

struct Angle {
  HMODULE egl = nullptr;
  HMODULE gles = nullptr;
};

HMODULE LoadNextToExe(const wchar_t* name) {
  wchar_t path[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    std::wstring p(path, n);
    size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      p.resize(slash + 1);
      p += name;
      if (HMODULE m = LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) return m;
    }
  }
  return LoadLibraryW(name);
}

const Angle& GetAngle() {
  static const Angle angle = [] {
    Angle a;
    // libGLESv2.dll first: libEGL.dll is a thin layer over it.
    a.gles = LoadNextToExe(L"libGLESv2.dll");
    a.egl = LoadNextToExe(L"libEGL.dll");
    if (a.egl == nullptr || a.gles == nullptr) {
      std::fprintf(stderr,
                   "gesher EGL/GLES: cannot load ANGLE (libEGL.dll, libGLESv2.dll next to the "
                   "executable): error %lu\n",
                   GetLastError());
      std::fflush(stderr);
    }
    return a;
  }();
  return angle;
}

bool AngleAvailable() {
  const Angle& a = GetAngle();
  return a.egl != nullptr && a.gles != nullptr;
}

}  // namespace

void* ResolveGl(int index) {
  const GlName& n = kGlNames[index];
  const Angle& a = GetAngle();
  HMODULE module = n.lib == kLibEgl ? a.egl : a.gles;
  void* p = module != nullptr ? reinterpret_cast<void*>(GetProcAddress(module, n.name)) : nullptr;
  if (p == nullptr && a.egl != nullptr && index != I_eglGetProcAddress) {
    // An extension libGLESv2.dll does not export by name.
    auto get_proc = reinterpret_cast<__eglMustCastToProperFunctionPointerType(EGLAPIENTRY*)(
        const char*)>(Fn(I_eglGetProcAddress));
    p = reinterpret_cast<void*>(get_proc(n.name));
  }
  if (p == nullptr) {
    std::fprintf(stderr, "gesher EGL/GLES: %s is not provided by ANGLE (%s)\n", n.name,
                 module != nullptr ? "not exported" : "ANGLE is not loaded");
    std::fflush(stderr);
    std::abort();
  }
  g_gl_fn[index].store(p, std::memory_order_release);
  return p;
}

namespace {

// ANGLE's function `index`, typed as F (a Microsoft-ABI function pointer).
template <typename F>
F Ms(int index) {
  return reinterpret_cast<F>(Fn(index));
}

#define MS(name) Ms<decltype(&::name)>(I_##name)

void Log(const char* text) {
  std::fprintf(stderr, "gesher EGL: %s\n", text);
  std::fflush(stderr);
}

// --- displays ------------------------------------------------------------------------------------

// ANGLE's Direct3D 11 display on `device_type`, initialized. `capped`: at most
// feature level 10_0, where ANGLE gives OpenGL ES 2.0 only (egl_gles_version.h).
// `*already_initialized`, if given, says whether someone in this process had
// initialized that same display before (ANGLE gives one display per attribute
// list; an app can reach it through eglGetPlatformDisplay's pass-through).
EGLDisplay OpenAngle(EGLint device_type, bool capped, bool* already_initialized = nullptr) {
  const EGLint uncapped[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
                             EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, device_type, EGL_NONE};
  const EGLint limited[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
                            EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, device_type,
                            kEglPlatformAngleMaxVersionMajor, kEs2MaxFeatureLevelMajor,
                            kEglPlatformAngleMaxVersionMinor, kEs2MaxFeatureLevelMinor, EGL_NONE};
  EGLDisplay d = MS(eglGetPlatformDisplayEXT)(EGL_PLATFORM_ANGLE_ANGLE,
                                              reinterpret_cast<void*>(EGL_DEFAULT_DISPLAY),
                                              capped ? limited : uncapped);
  if (d == EGL_NO_DISPLAY) return EGL_NO_DISPLAY;
  if (already_initialized != nullptr) {
    // eglQueryString fails with EGL_NOT_INITIALIZED on a display not initialized.
    *already_initialized = MS(eglQueryString)(d, EGL_VERSION) != nullptr;
  }
  EGLint major = 0, minor = 0;
  if (MS(eglInitialize)(d, &major, &minor) != EGL_TRUE) return EGL_NO_DISPLAY;
  return d;
}

// Whether `d` has a config renderable with `bit` (EGL_OPENGL_ES3_BIT_KHR,
// EGL_OPENGL_ES2_BIT). ANGLE's Direct3D 11 renderer marks its configs
// EGL_OPENGL_ES3_BIT_KHR when the device's feature level gives ES 3.0 (10_1 and
// up); below that it is ES 2.0 only.
bool HasConfig(EGLDisplay d, EGLint bit) {
  const EGLint attribs[] = {EGL_RENDERABLE_TYPE, bit, EGL_NONE};
  EGLint count = 0;
  return MS(eglChooseConfig)(d, attribs, nullptr, 0, &count) == EGL_TRUE && count > 0;
}

// The adapter of `d`'s Direct3D 11 device (EGL_EXT_device_query,
// EGL_ANGLE_device_d3d), unknown if ANGLE does not give it.
AdapterIdentity DisplayAdapter(EGLDisplay d) {
  AdapterIdentity identity;
  using QueryDisplay = EGLBoolean(EGLAPIENTRY*)(EGLDisplay, EGLint, EGLAttrib*);
  using QueryDevice = EGLBoolean(EGLAPIENTRY*)(EGLDeviceEXT, EGLint, EGLAttrib*);
  auto query_display = reinterpret_cast<QueryDisplay>(gesher_egl_proc("eglQueryDisplayAttribEXT"));
  auto query_device = reinterpret_cast<QueryDevice>(gesher_egl_proc("eglQueryDeviceAttribEXT"));
  EGLAttrib device = 0, d3d = 0;
  if (query_display == nullptr || query_device == nullptr ||
      query_display(d, kEglDeviceExt, &device) != EGL_TRUE || device == 0 ||
      query_device(reinterpret_cast<EGLDeviceEXT>(device), kEglD3d11DeviceAngle, &d3d) != EGL_TRUE ||
      d3d == 0) {
    return identity;
  }
  IDXGIDevice* dxgi = nullptr;
  if (FAILED(reinterpret_cast<ID3D11Device*>(d3d)->QueryInterface(
          __uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi)))) {
    return identity;
  }
  IDXGIAdapter* adapter = nullptr;
  HRESULT hr = dxgi->GetAdapter(&adapter);
  dxgi->Release();
  if (FAILED(hr)) return identity;
  IDXGIAdapter1* adapter1 = nullptr;
  if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter1)))) {
    DXGI_ADAPTER_DESC1 desc = {};
    if (SUCCEEDED(adapter1->GetDesc1(&desc))) {
      identity.known = true;
      identity.flags = desc.Flags;
      identity.vendor_id = desc.VendorId;
      identity.device_id = desc.DeviceId;
    }
    adapter1->Release();
  }
  adapter->Release();
  return identity;
}

DisplayFacts Facts(EGLDisplay d, bool warp) {
  DisplayFacts facts;
  facts.display = d != EGL_NO_DISPLAY;
  if (!facts.display) return facts;
  facts.warp = warp;
  facts.adapter = DisplayAdapter(d);
  facts.es3_config = HasConfig(d, EGL_OPENGL_ES3_BIT_KHR);
  facts.es2_config = HasConfig(d, EGL_OPENGL_ES2_BIT);
  return facts;
}

// Logs a display's adapter and ES 3 configs; with `version` >= 0, the version
// declared for it.
void LogChoice(const char* what, const DisplayFacts& facts, int version) {
  char text[300];
  std::snprintf(text, sizeof text, "%s (adapter %04x:%04x%s, ES 3 configs %s)%s%s", what,
                static_cast<unsigned>(facts.adapter.vendor_id),
                static_cast<unsigned>(facts.adapter.device_id),
                !facts.adapter.known ? " unidentified"
                : HardwareAdapter(facts.adapter) ? ", hardware" : ", software",
                facts.es3_config ? "yes" : "no", version < 0 ? "" : ", declared OpenGL ES ",
                version < 0 ? "" : version == kGlEsVersion30 ? "3.0"
                                 : version == kGlEsVersion20 ? "2.0" : "none");
  Log(text);
}

struct DisplayChoice {
  EGLDisplay display = EGL_NO_DISPLAY;
  int gles_version = kGlEsVersionUndefined;
  bool shared = false;  // the display was initialized in this process before
};

// The boot's ro.opengles.version (set by the system server's probe), 0 if
// none: the declaration this process's display must give (egl_gles_version.h).
int BootDeclaration() {
  std::string value;
  if (!gesher::properties::Get("ro.opengles.version", &value)) return kGlEsVersionUndefined;
  // The parser every build.prop loader uses (gesher/gles_version_property.h).
  long long v = 0;
  if (!gesher::properties::ParseGlEsVersion(value, &v)) return kGlEsVersionUndefined;
  return Declaration(static_cast<int>(v));
}

// Android's default display for the declaration `declared` (egl_gles_version.h,
// one policy for the device and the version): without one (the system server's
// probe), ANGLE's Direct3D 11 hardware device if it is a GPU with any ES
// config, otherwise WARP capped at feature level 10_0, ES 2.0 only; with one,
// the display that gives exactly that version (declared 3.0: the GPU, else WARP
// uncapped; declared 2.0: the GPU or WARP, capped).
DisplayChoice ChooseDisplay(int declared) {
  DisplayChoice choice;
  if (!AngleAvailable()) return choice;
  const char* want = std::getenv("GESHER_EGL_DEVICE");
  bool warp_only = want != nullptr && std::strcmp(want, "warp") == 0;
  const char* declared_text = declared == kGlEsVersion30   ? "boot declared OpenGL ES 3.0"
                              : declared == kGlEsVersion20 ? "boot declared OpenGL ES 2.0"
                                                           : "nothing declared yet";
  if (!warp_only) {
    const Attempt hw = HardwareAttempt(declared);
    EGLDisplay d = OpenAngle(EGL_PLATFORM_ANGLE_DEVICE_TYPE_HARDWARE_ANGLE, hw.capped, &choice.shared);
    DisplayFacts facts = Facts(d, false);
    if (KeepHardwareDevice(facts, declared)) {
      choice.display = d;
      choice.gles_version = DeclaredGlEsVersion(facts, declared);
      char what[160];
      std::snprintf(what, sizeof what, "default display: ANGLE, Direct3D 11 hardware device%s (%s)",
                    hw.capped ? ", feature level 10_0" : "", declared_text);
      LogChoice(what, facts, choice.gles_version);
      return choice;
    }
    if (d != EGL_NO_DISPLAY) {
      if (!choice.shared) MS(eglTerminate)(d);
      LogChoice("Direct3D 11 hardware device is not a GPU giving the version; using WARP", facts, -1);
    } else {
      Log("Direct3D 11 hardware device failed; using WARP");
    }
  }
  choice.shared = false;
  const Attempt warp = WarpAttempt(declared);
  EGLDisplay d = OpenAngle(EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE, warp.capped, &choice.shared);
  DisplayFacts facts = Facts(d, true);
  if (d == EGL_NO_DISPLAY) {
    Log("no Direct3D 11 device (hardware or WARP): EGL_NO_DISPLAY");
    return choice;
  }
  if (!AcceptDisplay(facts, declared)) {
    // WARP would give another version than declared (or than the probe may
    // declare): no default display rather than a disagreement.
    if (!choice.shared) MS(eglTerminate)(d);
    char what[160];
    std::snprintf(what, sizeof what, "WARP device does not give the version (%s): EGL_NO_DISPLAY",
                  declared_text);
    LogChoice(what, facts, -1);
    choice.shared = false;
    return choice;
  }
  choice.display = d;
  choice.gles_version = DeclaredGlEsVersion(facts, declared);
  char what[160];
  std::snprintf(what, sizeof what, "default display: ANGLE, Direct3D 11 WARP device%s (%s)",
                warp.capped ? ", feature level 10_0" : "", declared_text);
  LogChoice(what, facts, choice.gles_version);
  return choice;
}

std::mutex g_default_mutex;
std::atomic<bool> g_default_chosen{false};
DisplayChoice g_default;  // written once, under g_default_mutex, before g_default_chosen
int g_probed_version = -1;  // gesher_egl_gles_version without the default display

const DisplayChoice& DefaultChoice() {
  if (!g_default_chosen.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(g_default_mutex);
    if (!g_default_chosen.load(std::memory_order_relaxed)) {
      g_default = ChooseDisplay(BootDeclaration());
      g_default_chosen.store(true, std::memory_order_release);
    }
  }
  return g_default;
}

// Initialized here (an app's own eglInitialize then only reports the version).
EGLDisplay DefaultDisplay() { return DefaultChoice().display; }

bool IsDefaultDisplay(EGLDisplay dpy) {
  return dpy != EGL_NO_DISPLAY && g_default_chosen.load(std::memory_order_acquire) &&
         dpy == g_default.display;
}

// --- the default display's references (Android's egl_display_t::refs) ---------------------------
// Every eglInitialize of the default display (an app's .so, the Java
// bindings, hwui) counts; eglTerminate uncounts, and the last one destroys
// the contexts and surfaces made on the display through Gesher's entry
// points, as Android's terminate destroys the display's objects. ANGLE's
// display is not terminated: Gesher's own GPU work shares it (gpu_interop.cc
// takes it without an eglInitialize of its own), and its objects are not
// among those counted here.

enum class ObjectKind { kContext, kSurface };

// The eglInitialize count of every display an app initialized through Gesher's
// entry points, not only of the default display: the pass-through gives an app
// the default display's ANGLE object before the default display is chosen (an
// embedded Chromium asks for its ANGLE display first), and that initialization
// counts once the same object becomes the default display.
struct DefaultRefs {
  std::mutex mutex;
  std::unordered_map<EGLDisplay, int> refs;
  std::unordered_map<void*, ObjectKind> objects;
};

DefaultRefs& Refs() {
  static auto* refs = new DefaultRefs();
  return *refs;
}

// hwui's eglDestroySurface (compat/hwui/gl/angle_gl.cc), which also gives back
// its read-back surfaces; DestroySurface without hwui.
using SurfaceDestroyer = EGLBoolean(EGLAPIENTRY*)(EGLDisplay, EGLSurface);
std::atomic<SurfaceDestroyer> g_surface_destroyer{nullptr};

EGLBoolean BIONIC_SYSV DestroySurface(EGLDisplay dpy, EGLSurface surface);

void Track(EGLDisplay dpy, void* object, ObjectKind kind) {
  if (object == nullptr || !IsDefaultDisplay(dpy)) return;
  DefaultRefs& r = Refs();
  std::lock_guard<std::mutex> lock(r.mutex);
  r.objects[object] = kind;
}

void Untrack(EGLDisplay dpy, void* object) {
  if (object == nullptr || !IsDefaultDisplay(dpy)) return;
  DefaultRefs& r = Refs();
  std::lock_guard<std::mutex> lock(r.mutex);
  r.objects.erase(object);
}

// Leaves `error` as the calling thread's EGL error (ANGLE's host error hook).
bool SetEglError(EGLint error) {
  using Report = void(__stdcall*)(unsigned);
  static auto report = reinterpret_cast<Report>(gesher_egl_proc("gesherAngleEglErrorV1"));
  if (report == nullptr) return false;
  report(static_cast<unsigned>(error));
  return true;
}

// The default display without an eglInitialize in effect: the call is refused
// with EGL_NOT_INITIALIZED, as Android's libEGL refuses it. (An ANGLE without
// the error hook cannot leave that error; the call then goes on to ANGLE.)
// GESHER_EGL_TRACE=1: each eglInitialize, eglTerminate and refusal of a display
// not initialized, with the display, its count and the thread (to stderr).
bool TraceEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("GESHER_EGL_TRACE");
    return v != nullptr && v[0] == '1';
  }();
  return on;
}

int RefsOf(EGLDisplay dpy) {
  DefaultRefs& r = Refs();
  std::lock_guard<std::mutex> lock(r.mutex);
  auto it = r.refs.find(dpy);
  return it != r.refs.end() ? it->second : 0;
}

void Trace(const char* what, EGLDisplay dpy, int result) {
  if (!TraceEnabled()) return;
  std::fprintf(stderr, "gesher EGL trace: %s display %p%s: %d, count %d, thread %lu\n", what, dpy,
               IsDefaultDisplay(dpy) ? " (default)" : "", result, RefsOf(dpy),
               GetCurrentThreadId());
  std::fflush(stderr);
}

bool RefuseUninitialized(EGLDisplay dpy) {
  if (!IsDefaultDisplay(dpy)) return false;
  {
    DefaultRefs& r = Refs();
    std::lock_guard<std::mutex> lock(r.mutex);
    auto it = r.refs.find(dpy);
    if (it != r.refs.end() && it->second > 0) return false;
  }
  Trace("refused (not initialized)", dpy, 0);
  return SetEglError(EGL_NOT_INITIALIZED);
}

EGLBoolean InitializeMs(EGLDisplay dpy, EGLint* major, EGLint* minor) {
  if (!AngleAvailable()) return EGL_FALSE;
  EGLBoolean ok = MS(eglInitialize)(dpy, major, minor);
  if (ok == EGL_TRUE && dpy != EGL_NO_DISPLAY) {
    DefaultRefs& r = Refs();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.refs[dpy]++;
  }
  Trace("eglInitialize", dpy, ok);
  return ok;
}

// The default display: one reference less; the last destroys the objects made
// on it (a current context or surface is destroyed when it stops being
// current, as eglTerminate leaves it). Terminating a display that is not
// initialized succeeds, as on Android. Other displays and invalid handles are
// ANGLE's.
EGLBoolean TerminateMs(EGLDisplay dpy) {
  Trace("eglTerminate (count before)", dpy, 1);
  if (IsDefaultDisplay(dpy)) {
    std::unordered_map<void*, ObjectKind> objects;
    {
      DefaultRefs& r = Refs();
      std::lock_guard<std::mutex> lock(r.mutex);
      auto it = r.refs.find(dpy);
      if (it != r.refs.end() && --it->second == 0) {
        r.refs.erase(it);
        objects.swap(r.objects);
      }
    }
    SurfaceDestroyer destroy_surface = g_surface_destroyer.load(std::memory_order_acquire);
    for (const auto& [object, kind] : objects) {
      if (kind == ObjectKind::kContext) {
        MS(eglDestroyContext)(dpy, object);
      } else if (destroy_surface != nullptr) {
        destroy_surface(dpy, object);
      } else {
        DestroySurface(dpy, object);
      }
    }
    // Per EGL 1.5 §3.1, a successful EGL command sets the thread error to EGL_SUCCESS.
    (void)MS(eglGetError)();
    return EGL_TRUE;
  }
  if (!AngleAvailable()) return EGL_FALSE;
  EGLBoolean ok = MS(eglTerminate)(dpy);
  if (ok == EGL_TRUE) {
    // ANGLE terminated it: none of its initializations is in effect any more.
    DefaultRefs& r = Refs();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.refs.erase(dpy);
  }
  return ok;
}

EGLBoolean BIONIC_SYSV InitializeSysv(EGLDisplay dpy, EGLint* major, EGLint* minor) {
  return InitializeMs(dpy, major, minor);
}

EGLBoolean BIONIC_SYSV TerminateSysv(EGLDisplay dpy) {
  return TerminateMs(dpy);
}

// The version the default display gives: the default display's, if this
// process has one; otherwise the same choice made and its display terminated
// again, so a process that only asks (the system server, at boot, with nothing
// declared yet) keeps no Direct3D device. ANGLE keys its displays by native
// display, platform type and display key, not by device type or feature level
// cap, so an app's eglGetPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE) with the
// Direct3D 11 type and no key of its own (the pass-through) returns this same
// display object; one that was already initialized in this process is
// therefore not terminated. The probe holds
// g_default_mutex, so the default display is never chosen while it runs. An
// app that obtained the same display through the pass-through only while the
// probe ran, and used it after, would find it terminated; the probe runs in
// the system server, which loads no app code. The answer is kept for the
// process.
int GlEsVersion() {
  if (g_default_chosen.load(std::memory_order_acquire)) return g_default.gles_version;
  std::lock_guard<std::mutex> lock(g_default_mutex);
  if (g_default_chosen.load(std::memory_order_relaxed)) return g_default.gles_version;
  if (g_probed_version < 0) {
    DisplayChoice probe = ChooseDisplay(BootDeclaration());
    if (probe.display != EGL_NO_DISPLAY && !probe.shared) {
      Trace("probe's own eglTerminate (ANGLE)", probe.display, 1);
      MS(eglTerminate)(probe.display);
    }
    g_probed_version = probe.gles_version;
  }
  return g_probed_version;
}

// eglCreateContext on `dpy`: on the default display, a context version above
// what it gives (ES 3.1/3.2 where it gives 3.0) is refused with EGL_BAD_MATCH,
// as a driver of that version refuses it (ContextVersionAllowed). The error is
// ANGLE's own: it is asked for ES 3.9, which its validation refuses with
// EGL_BAD_MATCH, so eglGetError reports it as for any refused context. Other
// displays (an app's own ANGLE display through the pass-through) are ANGLE's.
EGLContext CreateContextAngle(EGLDisplay dpy, EGLConfig config, EGLContext share,
                              const EGLint* attribs);

EGLContext CreateContextMs(EGLDisplay dpy, EGLConfig config, EGLContext share, const EGLint* attribs) {
  if (RefuseUninitialized(dpy)) return EGL_NO_CONTEXT;
  EGLContext context = CreateContextAngle(dpy, config, share, attribs);
  Track(dpy, context, ObjectKind::kContext);
  return context;
}

EGLBoolean DestroyContextMs(EGLDisplay dpy, EGLContext context) {
  EGLBoolean ok = MS(eglDestroyContext)(dpy, context);
  if (ok == EGL_TRUE) Untrack(dpy, context);
  return ok;
}

EGLBoolean BIONIC_SYSV DestroyContext(EGLDisplay dpy, EGLContext context) {
  return DestroyContextMs(dpy, context);
}

EGLSurface CreatePbufferSurfaceMs(EGLDisplay dpy, EGLConfig config, const EGLint* attribs) {
  if (RefuseUninitialized(dpy)) return EGL_NO_SURFACE;
  EGLSurface surface = MS(eglCreatePbufferSurface)(dpy, config, attribs);
  Track(dpy, surface, ObjectKind::kSurface);
  return surface;
}

EGLSurface BIONIC_SYSV CreatePbufferSurface(EGLDisplay dpy, EGLConfig config,
                                            const EGLint* attribs) {
  return CreatePbufferSurfaceMs(dpy, config, attribs);
}

// The context, with the version cap below.
EGLContext CreateContextAngle(EGLDisplay dpy, EGLConfig config, EGLContext share,
                              const EGLint* attribs) {
  auto create = MS(eglCreateContext);
  if (dpy != EGL_NO_DISPLAY && g_default_chosen.load(std::memory_order_acquire) &&
      dpy == g_default.display) {
    EGLint major = 1, minor = 0;
    if (attribs != nullptr) {
      for (const EGLint* a = attribs; *a != EGL_NONE; a += 2) {
        if (a[0] == EGL_CONTEXT_CLIENT_VERSION) major = a[1];  // also EGL_CONTEXT_MAJOR_VERSION
        if (a[0] == EGL_CONTEXT_MINOR_VERSION) minor = a[1];
      }
    }
    if (MS(eglQueryAPI)() == EGL_OPENGL_ES_API &&
        !ContextVersionAllowed(g_default.gles_version, major, minor)) {
      const EGLint refused[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 9, EGL_NONE};
      return create(dpy, config, share, refused);
    }
  }
  return create(dpy, config, share, attribs);
}

EGLContext BIONIC_SYSV CreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share,
                                     const EGLint* attribs) {
  return CreateContextMs(dpy, config, share, attribs);
}

EGLDisplay BIONIC_SYSV GetDisplay(void* /*native_display*/) {
  // Android has one display; whatever the app passes, it is the default one.
  return DefaultDisplay();
}

EGLDisplay BIONIC_SYSV GetPlatformDisplay(EGLenum platform, void* native_display,
                                          const EGLAttrib* attribs) {
  if (platform == EGL_PLATFORM_ANDROID_KHR) return DefaultDisplay();
  if (!AngleAvailable()) return EGL_NO_DISPLAY;
  EGLDisplay d = MS(eglGetPlatformDisplay)(platform, native_display, attribs);
  Trace("eglGetPlatformDisplay pass-through", d, static_cast<int>(platform));
  return d;
}

EGLDisplay BIONIC_SYSV GetPlatformDisplayExt(EGLenum platform, void* native_display,
                                             const EGLint* attribs) {
  if (platform == EGL_PLATFORM_ANDROID_KHR) return DefaultDisplay();
  if (!AngleAvailable()) return EGL_NO_DISPLAY;
  EGLDisplay d = MS(eglGetPlatformDisplayEXT)(platform, native_display, attribs);
  Trace("eglGetPlatformDisplayEXT pass-through", d, static_cast<int>(platform));
  return d;
}

// --- configs -------------------------------------------------------------------------------------

bool AndroidOnlyConfigAttrib(EGLint attribute) {
  return attribute == EGL_RECORDABLE_ANDROID || attribute == EGL_FRAMEBUFFER_TARGET_ANDROID;
}

EGLBoolean BIONIC_SYSV ChooseConfigChecked(EGLDisplay dpy, const EGLint* attribs,
                                           EGLConfig* configs, EGLint config_size,
                                           EGLint* num_config);

EGLBoolean BIONIC_SYSV ChooseConfig(EGLDisplay dpy, const EGLint* attribs, EGLConfig* configs,
                                    EGLint config_size, EGLint* num_config) {
  if (RefuseUninitialized(dpy)) return EGL_FALSE;
  return ChooseConfigChecked(dpy, attribs, configs, config_size, num_config);
}

EGLBoolean BIONIC_SYSV ChooseConfigChecked(EGLDisplay dpy, const EGLint* attribs, EGLConfig* configs,
                                    EGLint config_size, EGLint* num_config) {
  std::vector<EGLint> list;
  if (attribs != nullptr) {
    for (const EGLint* a = attribs; *a != EGL_NONE; a += 2) {
      if (AndroidOnlyConfigAttrib(a[0])) continue;
      list.push_back(a[0]);
      list.push_back(a[1]);
    }
    list.push_back(EGL_NONE);
  }
  return MS(eglChooseConfig)(dpy, attribs != nullptr ? list.data() : nullptr, configs,
                             config_size, num_config);
}

// Android's HAL_PIXEL_FORMAT_* values.
constexpr EGLint kHalRgba8888 = 1;
constexpr EGLint kHalRgbx8888 = 2;
constexpr EGLint kHalRgb565 = 4;
constexpr EGLint kHalRgba1010102 = 0x2b;
constexpr EGLint kHalRgbaFp16 = 0x16;

EGLBoolean BIONIC_SYSV GetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute,
                                       EGLint* value) {
  if (RefuseUninitialized(dpy)) return EGL_FALSE;
  auto get = MS(eglGetConfigAttrib);
  if (AndroidOnlyConfigAttrib(attribute)) {
    // Every ANGLE config can go to a window or an encoder surface.
    EGLint ignored = 0;
    if (get(dpy, config, EGL_CONFIG_ID, &ignored) != EGL_TRUE) return EGL_FALSE;
    *value = EGL_TRUE;
    return EGL_TRUE;
  }
  if (attribute == EGL_NATIVE_VISUAL_ID) {
    EGLint r = 0, g = 0, b = 0, a = 0;
    if (get(dpy, config, EGL_RED_SIZE, &r) != EGL_TRUE) return EGL_FALSE;
    get(dpy, config, EGL_GREEN_SIZE, &g);
    get(dpy, config, EGL_BLUE_SIZE, &b);
    get(dpy, config, EGL_ALPHA_SIZE, &a);
    if (r == 5 && g == 6 && b == 5) {
      *value = kHalRgb565;
    } else if (r == 10) {
      *value = kHalRgba1010102;
    } else if (r == 16) {
      *value = kHalRgbaFp16;
    } else {
      *value = a > 0 ? kHalRgba8888 : kHalRgbx8888;
    }
    return EGL_TRUE;
  }
  return get(dpy, config, attribute, value);
}

// --- window surfaces -----------------------------------------------------------------------------

// While an EGL window surface is on a Gesher window, the window does not
// paint its CPU back buffer (WM_PAINT would draw over the swap chain's
// frames): the HWND is subclassed, from this thread (allowed within the
// process), and restored when the last such surface goes.
struct Takeover {
  WNDPROC previous = nullptr;
  int surfaces = 0;
};
std::mutex g_paint_mutex;
std::unordered_map<HWND, Takeover>& Takeovers() {
  static auto* map = new std::unordered_map<HWND, Takeover>();
  return *map;
}

LRESULT CALLBACK GlWindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  WNDPROC previous = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_paint_mutex);
    auto it = Takeovers().find(hwnd);
    if (it != Takeovers().end()) previous = it->second.previous;
  }
  switch (msg) {
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);  // the swap chain presents
      return 0;
    case WM_ERASEBKGND:
      return 1;
    default:
      break;
  }
  return previous != nullptr ? CallWindowProcW(previous, hwnd, msg, wparam, lparam)
                             : DefWindowProcW(hwnd, msg, wparam, lparam);
}

void TakeOverPainting(HWND hwnd) {
  std::lock_guard<std::mutex> lock(g_paint_mutex);
  Takeover& t = Takeovers()[hwnd];
  if (t.surfaces++ == 0) {
    t.previous = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&GlWindowProc)));
  }
}

void GiveBackPainting(HWND hwnd) {
  std::lock_guard<std::mutex> lock(g_paint_mutex);
  auto it = Takeovers().find(hwnd);
  if (it == Takeovers().end() || --it->second.surfaces > 0) return;
  if (IsWindow(hwnd) && GetWindowLongPtrW(hwnd, GWLP_WNDPROC) ==
                            reinterpret_cast<LONG_PTR>(&GlWindowProc)) {
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(it->second.previous));
    InvalidateRect(hwnd, nullptr, FALSE);  // the back buffer shows again
  }
  Takeovers().erase(it);
}

struct WindowSurface {
  ANativeWindow* window;
  HWND hwnd;
};
std::mutex g_surface_mutex;
std::unordered_map<EGLSurface, WindowSurface>& WindowSurfaces() {
  static auto* map = new std::unordered_map<EGLSurface, WindowSurface>();
  return *map;
}

std::atomic<bool> g_said_not_gesher{false};

EGLSurface CreateWindowSurfaceAngle(EGLDisplay dpy, EGLConfig config, void* native_window,
                                    const EGLint* attribs);

EGLSurface CreateWindowSurface(EGLDisplay dpy, EGLConfig config, void* native_window,
                               const EGLint* attribs) {
  if (RefuseUninitialized(dpy)) return EGL_NO_SURFACE;
  EGLSurface surface = CreateWindowSurfaceAngle(dpy, config, native_window, attribs);
  Track(dpy, surface, ObjectKind::kSurface);
  return surface;
}

EGLSurface CreateWindowSurfaceAngle(EGLDisplay dpy, EGLConfig config, void* native_window,
                                    const EGLint* attribs) {
  auto create = MS(eglCreateWindowSurface);
  auto* window = static_cast<ANativeWindow*>(native_window);
  HWND hwnd = window != nullptr ? static_cast<HWND>(gesher_window_hwnd(window)) : nullptr;
  if (hwnd == nullptr && window != nullptr) {
    // surfaces track: an ANativeWindow without an HWND (a SurfaceView's or a
    // SurfaceTexture's surface) renders into a hidden helper window and gets
    // each frame posted before the swap (egl_child_surface.cc).
    HWND helper = CreateChildHelper(window);
    if (helper != nullptr) {
      EGLSurface surface = create(dpy, config, helper, attribs);
      if (surface == EGL_NO_SURFACE) {
        DestroyChildHelper(helper);
        return surface;
      }
      ANativeWindow_acquire(window);
      ChildSurfaceCreated(surface, window, helper);
      return surface;
    }
  }
  if (hwnd == nullptr) {
    if (!g_said_not_gesher.exchange(true)) {
      Log("eglCreateWindowSurface: the ANativeWindow is not a Gesher window (no HWND)");
    }
    // ANGLE reports EGL_BAD_NATIVE_WINDOW for it.
    return create(dpy, config, nullptr, attribs);
  }
  ANativeWindow_acquire(window);
  EGLSurface surface = create(dpy, config, hwnd, attribs);
  if (surface == EGL_NO_SURFACE) {
    ANativeWindow_release(window);
    return surface;
  }
  {
    std::lock_guard<std::mutex> lock(g_surface_mutex);
    WindowSurfaces()[surface] = WindowSurface{window, hwnd};
  }
  TakeOverPainting(hwnd);
  return surface;
}

EGLSurface BIONIC_SYSV CreateWindowSurfaceSysv(EGLDisplay dpy, EGLConfig config,
                                               void* native_window, const EGLint* attribs) {
  return CreateWindowSurface(dpy, config, native_window, attribs);
}

std::vector<EGLint> ToEglInt(const EGLAttrib* attribs) {
  std::vector<EGLint> list;
  if (attribs != nullptr) {
    for (const EGLAttrib* a = attribs; *a != EGL_NONE; a += 2) {
      list.push_back(static_cast<EGLint>(a[0]));
      list.push_back(static_cast<EGLint>(a[1]));
    }
  }
  list.push_back(EGL_NONE);
  return list;
}

EGLSurface BIONIC_SYSV CreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
                                                   void* native_window, const EGLAttrib* attribs) {
  // For EGL_PLATFORM_ANDROID_KHR the native window is the ANativeWindow*.
  std::vector<EGLint> list = ToEglInt(attribs);
  return CreateWindowSurface(dpy, config, native_window, list.data());
}

EGLSurface BIONIC_SYSV CreatePlatformWindowSurfaceExt(EGLDisplay dpy, EGLConfig config,
                                                      void* native_window, const EGLint* attribs) {
  return CreateWindowSurface(dpy, config, native_window, attribs);
}

EGLBoolean BIONIC_SYSV DestroySurface(EGLDisplay dpy, EGLSurface surface) {
  EGLBoolean ok = MS(eglDestroySurface)(dpy, surface);
  if (ok == EGL_TRUE) Untrack(dpy, surface);
  // A child surface (surfaces track): its helper window goes, its ANativeWindow is released.
  if (ANativeWindow* child = ChildSurfaceWindow(surface)) {
    ChildSurfaceDestroyed(surface);
    ANativeWindow_release(child);
    return ok;
  }
  WindowSurface ws{nullptr, nullptr};
  {
    std::lock_guard<std::mutex> lock(g_surface_mutex);
    auto it = WindowSurfaces().find(surface);
    if (it != WindowSurfaces().end()) {
      ws = it->second;
      WindowSurfaces().erase(it);
    }
  }
  if (ws.window != nullptr) {
    GiveBackPainting(ws.hwnd);
    ANativeWindow_release(ws.window);
  }
  return ok;
}

// surfaces track: a child surface's frame goes to its ANativeWindow before ANGLE swaps.
EGLBoolean BIONIC_SYSV SwapBuffers(EGLDisplay dpy, EGLSurface surface) {
  if (!ChildSurfaceBeforeSwap(dpy, surface)) return EGL_TRUE;  // a child surface's frame, posted
  static gesher::perf::Site site("EGL: ANGLE's eglSwapBuffers");
  const int64_t start = gesher::perf::Now();
  const EGLBoolean swapped = MS(eglSwapBuffers)(dpy, surface);
  site.Add(gesher::perf::Now() - start);
  return swapped;
}

// A child surface's swap chain keeps interval 0 (egl_child_surface.h).
EGLBoolean SwapIntervalMs(EGLDisplay dpy, EGLint interval) {
  EGLBoolean result = EGL_FALSE;
  if (ChildSurfaceSwapInterval(dpy, &result)) return result;
  return MS(eglSwapInterval)(dpy, interval);
}

EGLBoolean BIONIC_SYSV SwapInterval(EGLDisplay dpy, EGLint interval) {
  return SwapIntervalMs(dpy, interval);
}

EGLBoolean BIONIC_SYSV SwapBuffersWithDamageKhr(EGLDisplay dpy, EGLSurface surface,
                                                const EGLint* rects, EGLint n_rects) {
  if (!ChildSurfaceBeforeSwap(dpy, surface)) return EGL_TRUE;  // a child surface's frame, posted
  static gesher::perf::Site site("EGL: ANGLE's eglSwapBuffersWithDamageKHR");
  const int64_t start = gesher::perf::Now();
  const EGLBoolean swapped = MS(eglSwapBuffersWithDamageKHR)(dpy, surface, rects, n_rects);
  site.Add(gesher::perf::Now() - start);
  return swapped;
}

EGLBoolean BIONIC_SYSV SwapBuffersWithDamageExt(EGLDisplay dpy, EGLSurface surface,
                                                const EGLint* rects, EGLint n_rects) {
  if (!ChildSurfaceBeforeSwap(dpy, surface)) return EGL_TRUE;  // a child surface's frame, posted
  static gesher::perf::Site site("EGL: ANGLE's eglSwapBuffersWithDamageEXT");
  const int64_t start = gesher::perf::Now();
  const EGLBoolean swapped = MS(eglSwapBuffersWithDamageEXT)(dpy, surface, rects, n_rects);
  site.Add(gesher::perf::Now() - start);
  return swapped;
}

// --- callbacks -----------------------------------------------------------------------------------

using SysvDebugProc = void(BIONIC_SYSV*)(GLenum source, GLenum type, GLuint id, GLenum severity,
                                         GLsizei length, const GLchar* message,
                                         const void* user_param);
struct DebugCallback {
  SysvDebugProc fn;
  const void* user_param;
};

void KHRONOS_APIENTRY DebugTrampoline(GLenum source, GLenum type, GLuint id, GLenum severity,
                                      GLsizei length, const GLchar* message,
                                      const void* user_param) {
  auto* cb = static_cast<const DebugCallback*>(user_param);
  gesher::elf::SetupThreadTls();
  cb->fn(source, type, id, severity, length, message, cb->user_param);
}

// The callback goes to ANGLE as a trampoline whose user parameter carries the
// .so's function and parameter (kept for the process: GL may still call it).
template <typename F>
void SetDebugCallback(F set, SysvDebugProc callback, const void* user_param) {
  if (callback == nullptr) {
    set(nullptr, user_param);
    return;
  }
  set(&DebugTrampoline, new DebugCallback{callback, user_param});
}

void BIONIC_SYSV DebugMessageCallback(SysvDebugProc callback, const void* user_param) {
  SetDebugCallback(MS(glDebugMessageCallback), callback, user_param);
}

void BIONIC_SYSV DebugMessageCallbackKhr(SysvDebugProc callback, const void* user_param) {
  SetDebugCallback(MS(glDebugMessageCallbackKHR), callback, user_param);
}

using SysvEglDebugProc = void(BIONIC_SYSV*)(EGLenum error, const char* command,
                                            EGLint message_type, EGLLabelKHR thread_label,
                                            EGLLabelKHR object_label, const char* message);
std::atomic<SysvEglDebugProc> g_egl_debug{nullptr};

void EGLAPIENTRY EglDebugTrampoline(EGLenum error, const char* command, EGLint message_type,
                                    EGLLabelKHR thread_label, EGLLabelKHR object_label,
                                    const char* message) {
  if (SysvEglDebugProc fn = g_egl_debug.load()) {
    gesher::elf::SetupThreadTls();
    fn(error, command, message_type, thread_label, object_label, message);
  }
}

EGLint BIONIC_SYSV DebugMessageControlKhr(SysvEglDebugProc callback, const EGLAttrib* attribs) {
  g_egl_debug.store(callback);
  return MS(eglDebugMessageControlKHR)(callback != nullptr ? &EglDebugTrampoline : nullptr,
                                       attribs);
}

// EGLsizeiANDROID is khronos_ssize_t, `long` in AOSP's headers: 64 bits for the
// .so and for ANGLE (Win64), but 32 under mingw. The sizes are spelled with a
// fixed width here (gen_gl_thunks.py does the same for the generated thunks).
using BlobSize = int64_t;
using SysvSetBlob = void(BIONIC_SYSV*)(const void* key, BlobSize key_size, const void* value,
                                       BlobSize value_size);
using SysvGetBlob = BlobSize(BIONIC_SYSV*)(const void* key, BlobSize key_size, void* value,
                                           BlobSize value_size);
std::atomic<SysvSetBlob> g_set_blob{nullptr};
std::atomic<SysvGetBlob> g_get_blob{nullptr};

void SetBlobTrampoline(const void* key, BlobSize key_size, const void* value,
                       BlobSize value_size) {
  gesher::elf::SetupThreadTls();
  g_set_blob.load()(key, key_size, value, value_size);
}

BlobSize GetBlobTrampoline(const void* key, BlobSize key_size, void* value, BlobSize value_size) {
  gesher::elf::SetupThreadTls();
  return g_get_blob.load()(key, key_size, value, value_size);
}

void BIONIC_SYSV SetBlobCacheFuncs(EGLDisplay dpy, SysvSetBlob set, SysvGetBlob get) {
  g_set_blob.store(set);
  g_get_blob.store(get);
  // As ANGLE's EGLSetBlobFuncANDROID/EGLGetBlobFuncANDROID (64-bit sizes), not
  // as AOSP's header spells them under mingw.
  auto set_fn =
      reinterpret_cast<EGLSetBlobFuncANDROID>(reinterpret_cast<void*>(&SetBlobTrampoline));
  auto get_fn =
      reinterpret_cast<EGLGetBlobFuncANDROID>(reinterpret_cast<void*>(&GetBlobTrampoline));
  MS(eglSetBlobCacheFuncsANDROID)(dpy, set != nullptr ? set_fn : nullptr,
                                  get != nullptr ? get_fn : nullptr);
}

// --- the table -----------------------------------------------------------------------------------

const GlThunk kHandwritten[] = {
    {"eglGetDisplay", reinterpret_cast<void*>(&GetDisplay)},
    {"eglGetPlatformDisplay", reinterpret_cast<void*>(&GetPlatformDisplay)},
    {"eglGetPlatformDisplayEXT", reinterpret_cast<void*>(&GetPlatformDisplayExt)},
    {"eglInitialize", reinterpret_cast<void*>(&InitializeSysv)},
    {"eglTerminate", reinterpret_cast<void*>(&TerminateSysv)},
    {"eglChooseConfig", reinterpret_cast<void*>(&ChooseConfig)},
    {"eglCreateContext", reinterpret_cast<void*>(&CreateContext)},
    {"eglDestroyContext", reinterpret_cast<void*>(&DestroyContext)},
    {"eglCreatePbufferSurface", reinterpret_cast<void*>(&CreatePbufferSurface)},
    {"eglGetConfigAttrib", reinterpret_cast<void*>(&GetConfigAttrib)},
    {"eglCreateWindowSurface", reinterpret_cast<void*>(&CreateWindowSurfaceSysv)},
    {"eglCreatePlatformWindowSurface", reinterpret_cast<void*>(&CreatePlatformWindowSurface)},
    {"eglCreatePlatformWindowSurfaceEXT", reinterpret_cast<void*>(&CreatePlatformWindowSurfaceExt)},
    {"eglDestroySurface", reinterpret_cast<void*>(&DestroySurface)},
    {"eglSwapBuffers", reinterpret_cast<void*>(&SwapBuffers)},
    {"eglSwapInterval", reinterpret_cast<void*>(&SwapInterval)},
    {"eglSwapBuffersWithDamageKHR", reinterpret_cast<void*>(&SwapBuffersWithDamageKhr)},
    {"eglSwapBuffersWithDamageEXT", reinterpret_cast<void*>(&SwapBuffersWithDamageExt)},
    {"eglDebugMessageControlKHR", reinterpret_cast<void*>(&DebugMessageControlKhr)},
    {"eglSetBlobCacheFuncsANDROID", reinterpret_cast<void*>(&SetBlobCacheFuncs)},
    {"glDebugMessageCallback", reinterpret_cast<void*>(&DebugMessageCallback)},
    {"glDebugMessageCallbackKHR", reinterpret_cast<void*>(&DebugMessageCallbackKhr)},
    // eglGetProcAddress is added by Register().
};

gesher::SymbolTable& ByName() {
  static auto* map = new gesher::SymbolTable();
  return *map;
}

__eglMustCastToProperFunctionPointerType BIONIC_SYSV EglGetProcAddress(const char* name) {
  if (name == nullptr) return nullptr;
  auto it = ByName().find(name);
  return it != ByName().end() ? reinterpret_cast<__eglMustCastToProperFunctionPointerType>(it->second)
                              : nullptr;
}

void Register() {
  auto add = [](const char* name, void* fn) {
    ByName()[name] = fn;
    AddBionicSymbol(name, fn);
  };
  for (const GlThunk& t : kGlThunks) add(t.name, t.thunk);
  for (const GlThunk& t : kHandwritten) add(t.name, t.thunk);
  // AHardwareBuffer images, native fences, the extension string (ADR 0089).
  RegisterNativeBufferEgl(add);
  add("eglGetProcAddress", reinterpret_cast<void*>(&EglGetProcAddress));
}

[[maybe_unused]] const bool g_registered = (Register(), true);

}  // namespace
}  // namespace gesher::bionic::gl

// --- for code in the executable (Microsoft ABI): gesher/egl_angle.h -------------------------------
// hwui's EglManager (compat/hwui/gl/angle_gl.cc, ADR 0030) takes the same
// displays, configs and window surfaces as an app's .so.

extern "C" void* gesher_egl_proc(const char* name) {
  namespace gl = gesher::bionic::gl;
  if (name == nullptr || !gl::AngleAvailable()) return nullptr;
  const gl::Angle& a = gl::GetAngle();
  if (FARPROC p = GetProcAddress(a.gles, name)) return reinterpret_cast<void*>(p);
  if (FARPROC p = GetProcAddress(a.egl, name)) return reinterpret_cast<void*>(p);
  using GetProc = __eglMustCastToProperFunctionPointerType(EGLAPIENTRY*)(const char*);
  auto get_proc = reinterpret_cast<GetProc>(
      reinterpret_cast<void*>(GetProcAddress(a.egl, "eglGetProcAddress")));
  return get_proc != nullptr ? reinterpret_cast<void*>(get_proc(name)) : nullptr;
}

extern "C" void* gesher_egl_default_display(void) {
  return gesher::bionic::gl::DefaultDisplay();
}

extern "C" unsigned gesher_egl_initialize(void* display, int32_t* major, int32_t* minor) {
  return gesher::bionic::gl::InitializeMs(display, major, minor);
}

extern "C" unsigned gesher_egl_terminate(void* display) {
  return gesher::bionic::gl::TerminateMs(display);
}

extern "C" void* gesher_egl_create_context(void* display, void* config, void* share,
                                           const int32_t* attribs) {
  return gesher::bionic::gl::CreateContextMs(display, config, share, attribs);
}

extern "C" unsigned gesher_egl_destroy_context(void* display, void* context) {
  return gesher::bionic::gl::DestroyContextMs(display, context);
}

extern "C" void* gesher_egl_create_pbuffer_surface(void* display, void* config,
                                                   const int32_t* attribs) {
  return gesher::bionic::gl::CreatePbufferSurfaceMs(display, config, attribs);
}

extern "C" void gesher_egl_track_surface(void* display, void* surface) {
  namespace gl = gesher::bionic::gl;
  gl::Track(display, surface, gl::ObjectKind::kSurface);
}

extern "C" void gesher_egl_untrack_surface(void* display, void* surface) {
  gesher::bionic::gl::Untrack(display, surface);
}

extern "C" void gesher_egl_set_surface_destroyer(unsigned (*destroy)(void* display,
                                                                    void* surface)) {
  namespace gl = gesher::bionic::gl;
  gl::g_surface_destroyer.store(reinterpret_cast<gl::SurfaceDestroyer>(destroy),
                                std::memory_order_release);
}

extern "C" int gesher_egl_gles_version(void) {
  return gesher::bionic::gl::GlEsVersion();
}

extern "C" unsigned gesher_egl_choose_config(void* display, const int32_t* attribs, void** configs,
                                             int32_t config_size, int32_t* num_config) {
  return gesher::bionic::gl::ChooseConfig(display, attribs, configs, config_size, num_config);
}

extern "C" unsigned gesher_egl_get_config_attrib(void* display, void* config, int32_t attribute,
                                                 int32_t* value) {
  return gesher::bionic::gl::GetConfigAttrib(display, config, attribute, value);
}

extern "C" void* gesher_egl_create_window_surface(void* display, void* config,
                                                  ANativeWindow* window, const int32_t* attribs) {
  return gesher::bionic::gl::CreateWindowSurface(display, config, window, attribs);
}

extern "C" unsigned gesher_egl_destroy_surface(void* display, void* surface) {
  return gesher::bionic::gl::DestroySurface(display, surface);
}

extern "C" unsigned gesher_egl_swap_interval(void* display, int32_t interval) {
  return gesher::bionic::gl::SwapIntervalMs(display, interval);
}

extern "C" unsigned gesher_egl_before_swap(void* display, void* surface) {
  return gesher::bionic::gl::ChildSurfaceBeforeSwap(display, surface) ? 1u : 0u;
}

extern "C" void* gesher_egl_surface_hwnd(void* surface) {
  namespace gl = gesher::bionic::gl;
  std::lock_guard<std::mutex> lock(gl::g_surface_mutex);
  auto it = gl::WindowSurfaces().find(surface);
  return it != gl::WindowSurfaces().end() ? static_cast<void*>(it->second.hwnd) : nullptr;
}
