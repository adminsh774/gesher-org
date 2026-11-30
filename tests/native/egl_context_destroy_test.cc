// Copyright 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
//
// eglDestroyContext on one thread while another thread keeps drawing with its
// own context of Android's default display (issue #485): the scenarios of
// egl_context_destroy_scenarios.h on ANGLE's Microsoft-ABI entry points
// (libEGL.dll/libGLESv2.dll next to the executable) and Gesher's default
// display, as the app's GL threads share it. Run by track 40-native-libs on
// the default adapter and on WARP (GESHER_EGL_DEVICE=warp). Prints
// "egl_context_destroy_test all passed" and exits 0 when every check holds;
// with an ANGLE without compat/angle/patches/0001 it dies with an access
// violation in libGLESv2.dll at "thread A draws after X was destroyed".
#include "egl_context_destroy_scenarios.h"

#include <gesher/egl_angle.h>

#include <dxgi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

// Whether the machine has a GPU for ANGLE's Direct3D 11 hardware device: a
// DXGI adapter neither flagged software nor the Microsoft Basic Render Driver
// (Gesher's HardwareAdapter, egl_gles_version.h). ANGLE takes a GPU even when
// the first adapter is the Basic Render Driver (a remote desktop session).
bool HardwareDeviceIsGpu() {
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
    return false;
  }
  bool gpu = false;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT i = 0; !gpu && factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
    DXGI_ADAPTER_DESC1 desc{};
    gpu = SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
          !(desc.VendorId == 0x1414 && desc.DeviceId == 0x8c);
    adapter->Release();
  }
  factory->Release();
  return gpu;
}

EGLBoolean EGLAPIENTRY GesherInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
  return gesher_egl_initialize(dpy, major, minor);
}

EGLBoolean EGLAPIENTRY GesherTerminate(EGLDisplay dpy) {
  return gesher_egl_terminate(dpy);
}

// Configs, contexts and pbuffers through Gesher's entry points (as hwui and
// the Java bindings take them), which the default display's count follows.
EGLBoolean EGLAPIENTRY GesherChooseConfig(EGLDisplay dpy, const EGLint* attribs, EGLConfig* configs,
                                          EGLint size, EGLint* count) {
  return gesher_egl_choose_config(dpy, attribs, configs, size, count);
}

EGLContext EGLAPIENTRY GesherCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share,
                                           const EGLint* attribs) {
  return gesher_egl_create_context(dpy, config, share, attribs);
}

EGLBoolean EGLAPIENTRY GesherDestroyContext(EGLDisplay dpy, EGLContext context) {
  return gesher_egl_destroy_context(dpy, context);
}

EGLSurface EGLAPIENTRY GesherCreatePbufferSurface(EGLDisplay dpy, EGLConfig config,
                                                  const EGLint* attribs) {
  return gesher_egl_create_pbuffer_surface(dpy, config, attribs);
}

EGLBoolean EGLAPIENTRY GesherDestroySurface(EGLDisplay dpy, EGLSurface surface) {
  return gesher_egl_destroy_surface(dpy, surface);
}

}  // namespace

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  egl_context_destroy::Api api;
  bool complete = true;
#define EGL_CONTEXT_DESTROY_LOAD(name)                                          \
  api.name = reinterpret_cast<decltype(api.name)>(gesher_egl_proc(#name)); \
  if (api.name == nullptr) {                                                    \
    std::printf("FAILED: ANGLE has no %s\n", #name);                            \
    complete = false;                                                           \
  }
  EGL_CONTEXT_DESTROY_FUNCTIONS(EGL_CONTEXT_DESTROY_LOAD)
#undef EGL_CONTEXT_DESTROY_LOAD
  api.eglInitialize = &GesherInitialize;
  api.eglTerminate = &GesherTerminate;
  api.eglChooseConfig = &GesherChooseConfig;
  api.eglCreateContext = &GesherCreateContext;
  api.eglDestroyContext = &GesherDestroyContext;
  api.eglCreatePbufferSurface = &GesherCreatePbufferSurface;
  api.eglDestroySurface = &GesherDestroySurface;
  if (!complete) {
    std::printf("egl_context_destroy_test FAILED\n");
    return 1;
  }
  // An embedded Chromium (UC WebView's GPU process, #687) initializes its own
  // ANGLE Direct3D 11 display through the pass-through before the default
  // display is chosen. ANGLE gives the default display that same object, and
  // the app's initialization counts: the display is not refused with
  // EGL_NOT_INITIALIZED. ANGLE keys an initialized display by its platform,
  // not its device type or feature level, so the default display is that
  // object only when Gesher keeps the hardware device: on a GPU, not on WARP
  // (GESHER_EGL_DEVICE=warp, or no GPU), where the WARP display must stay WARP.
  const char* device = std::getenv("GESHER_EGL_DEVICE");
  const bool early_case =
      (device == nullptr || std::strcmp(device, "warp") != 0) && HardwareDeviceIsGpu();
  EGLDisplay early = EGL_NO_DISPLAY;
  if (early_case) {
    using GetPlatformDisplayExt = EGLDisplay(EGLAPIENTRY*)(EGLenum, void*, const EGLint*);
    auto get_platform =
        reinterpret_cast<GetPlatformDisplayExt>(gesher_egl_proc("eglGetPlatformDisplayEXT"));
    const EGLint d3d11[] = {0x3203 /* EGL_PLATFORM_ANGLE_TYPE_ANGLE */,
                            0x3208 /* EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE */, EGL_NONE};
    early = get_platform != nullptr
                ? get_platform(0x3202 /* EGL_PLATFORM_ANGLE_ANGLE */,
                               reinterpret_cast<void*>(EGL_DEFAULT_DISPLAY), d3d11)
                : EGL_NO_DISPLAY;
    if (early == EGL_NO_DISPLAY || gesher_egl_initialize(early, nullptr, nullptr) != EGL_TRUE) {
      std::printf("egl_context_destroy_test: FAILED: eglInitialize(an app's ANGLE display)\n");
      std::printf("egl_context_destroy_test FAILED\n");
      return 1;
    }
  } else {
    std::printf("egl_context_destroy_test: info: no GPU hardware device (or WARP asked for): "
                "an app's ANGLE display initialized first is not checked\n");
  }
  EGLDisplay display = gesher_egl_default_display();
  const EGLint any[] = {EGL_NONE};
  EGLint count = 0;
  // Before the program's own eglInitialize: only the app's display's counts.
  bool chose = display != EGL_NO_DISPLAY &&
               gesher_egl_choose_config(display, any, nullptr, 0, &count) == EGL_TRUE && count > 0;
  // The program's own reference, as an app's eglInitialize takes it.
  if (display == EGL_NO_DISPLAY || gesher_egl_initialize(display, nullptr, nullptr) != EGL_TRUE) {
    std::printf("egl_context_destroy_test: FAILED: eglInitialize(default display)\n");
    std::printf("egl_context_destroy_test FAILED\n");
    return 1;
  }
  if (early_case && early == display) {
    // The program's reference stays; the app's display gives back its own.
    bool terminated = gesher_egl_terminate(early) == EGL_TRUE;
    count = 0;
    chose = chose && gesher_egl_choose_config(display, any, nullptr, 0, &count) == EGL_TRUE &&
            count > 0;
    std::printf("egl_context_destroy_test: %s: an app's ANGLE display initialized before the "
                "default display was chosen is the default display, initialized\n",
                chose && terminated ? "ok" : "FAILED");
    if (!chose || !terminated) {
      std::printf("egl_context_destroy_test FAILED\n");
      return 1;
    }
  } else if (early_case) {
    std::printf("egl_context_destroy_test: info: ANGLE gave the default display another object "
                "than the app's Direct3D 11 display\n");
    gesher_egl_terminate(early);
  }
  return egl_context_destroy::RunAll(api, display, "egl_context_destroy_test");
}
