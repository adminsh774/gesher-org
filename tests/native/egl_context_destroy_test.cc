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

#include <cstdio>

namespace {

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
  // The program's own reference, as an app's eglInitialize takes it.
  EGLDisplay display = gesher_egl_default_display();
  if (display == EGL_NO_DISPLAY || gesher_egl_initialize(display, nullptr, nullptr) != EGL_TRUE) {
    std::printf("egl_context_destroy_test: FAILED: eglInitialize(default display)\n");
    std::printf("egl_context_destroy_test FAILED\n");
    return 1;
  }
  return egl_context_destroy::RunAll(api, display, "egl_context_destroy_test");
}
