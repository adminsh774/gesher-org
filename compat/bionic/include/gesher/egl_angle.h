/*
 * Gesher: Android's EGL meanings over ANGLE, for code inside dalvikvm
 * (compat/bionic/egl_gles.cc; ADR 0023 and 0030).
 *
 * egl_gles.cc gives an app's .so files (System V) Android's EGL on ANGLE:
 * the default display is ANGLE's Direct3D 11 device (hardware, else WARP;
 * GESHER_EGL_DEVICE=warp), a window surface takes an ANativeWindow (a Gesher
 * window's HWND gets ANGLE's swap chain, and the window's own WM_PAINT is
 * switched off while it exists), and Android-only config attributes are
 * handled. These functions offer the same to Microsoft-ABI code in the
 * executable (hwui's EglManager, through compat/hwui/gl/angle_gl.cc). The
 * EGL types are ANGLE's (void* handles).
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeWindow;

/* ANGLE's entry point `name` (libEGL.dll/libGLESv2.dll next to the
 * executable, else eglGetProcAddress), Microsoft x64 ABI; null when ANGLE
 * is missing or does not have it. */
void* gesher_egl_proc(const char* name);

/* Android's EGL_DEFAULT_DISPLAY: ANGLE's Direct3D 11 display, initialized;
 * EGL_NO_DISPLAY (null) without ANGLE or a device. */
void* gesher_egl_default_display(void);

/* eglInitialize / eglTerminate: references to the default display, counted
 * as Android's libEGL counts them across hwui, the Java bindings and native
 * libraries in the process. The last eglTerminate destroys the contexts and
 * surfaces made on it through the gesher_egl_* entry points and the app's
 * thunks; until the next eglInitialize, configs, contexts and surfaces are
 * refused with EGL_NOT_INITIALIZED. ANGLE's display itself stays initialized
 * for Gesher's own GPU work in the process. Other displays and invalid
 * handles are ANGLE's. */
unsigned gesher_egl_initialize(void* display, int32_t* major, int32_t* minor);
unsigned gesher_egl_terminate(void* display);

/* eglDestroyContext / eglCreatePbufferSurface, counted with the default
 * display's objects (above). */
unsigned gesher_egl_destroy_context(void* display, void* context);
void* gesher_egl_create_pbuffer_surface(void* display, void* config, const int32_t* attribs);

/* A surface hwui makes itself (a read-back surface for a translucent window),
 * destroyed with the default display's objects through the destroyer set
 * here (hwui's eglDestroySurface), which then untracks it. */
void gesher_egl_track_surface(void* display, void* surface);
void gesher_egl_untrack_surface(void* display, void* surface);
void gesher_egl_set_surface_destroyer(unsigned (*destroy)(void* display, void* surface));

/* The OpenGL ES version the device declares for that display
 * (FeatureInfo.reqGlEsVersion), which is what its configs give: 0x30000 on a
 * hardware Direct3D 11 device with ES 3.0 configs; 0x20000 on a GPU without
 * ES 3.0 and on WARP, which is capped at ES 2.0 (no software device gives
 * ES 3.0); 0 without a display (compat/bionic/egl_gles_version.h). Without the
 * default display in this process, the same choice is made and its display
 * terminated again (unless this process had initialized it before); the answer
 * is kept for the process. */
int gesher_egl_gles_version(void);

/* eglCreateContext: on the default display a context version above what it
 * gives (ES 3.1/3.2 on an ES 3.0 display) is refused with EGL_BAD_MATCH;
 * otherwise ANGLE's eglCreateContext. */
void* gesher_egl_create_context(void* display, void* config, void* share, const int32_t* attribs);

/* eglChooseConfig / eglGetConfigAttrib with Android's attributes
 * (EGL_RECORDABLE_ANDROID, EGL_FRAMEBUFFER_TARGET_ANDROID,
 * EGL_NATIVE_VISUAL_ID as a HAL pixel format). */
unsigned gesher_egl_choose_config(void* display, const int32_t* attribs, void** configs,
                                  int32_t config_size, int32_t* num_config);
unsigned gesher_egl_get_config_attrib(void* display, void* config, int32_t attribute,
                                      int32_t* value);

/* eglCreateWindowSurface on an ANativeWindow: a Gesher window's HWND gets
 * ANGLE's window surface, holding a reference to the window until
 * gesher_egl_destroy_surface; other windows give EGL_NO_SURFACE
 * (EGL_BAD_NATIVE_WINDOW). */
void* gesher_egl_create_window_surface(void* display, void* config, struct ANativeWindow* window,
                                       const int32_t* attribs);

/* eglDestroySurface, giving back what gesher_egl_create_window_surface took. */
unsigned gesher_egl_destroy_surface(void* display, void* surface);

/* eglSwapInterval: with a window surface on an ANativeWindow without an HWND
 * current, its hidden swap chain keeps interval 0 (egl_child_surface.cc paces
 * its frames); otherwise ANGLE's eglSwapInterval. */
unsigned gesher_egl_swap_interval(void* display, int32_t interval);

/* Called before ANGLE's eglSwapBuffers(WithDamage) of `surface`: a window
 * surface on an ANativeWindow without an HWND (a SurfaceView's or a
 * SurfaceTexture's) posts its frame to that window (egl_child_surface.cc).
 * Whether ANGLE's swap is still to be made: 0 for such a surface whose size
 * did not change (its hidden swap chain is not presented; the swap is done),
 * 1 otherwise. */
unsigned gesher_egl_before_swap(void* display, void* surface);

/* The HWND of a window surface made by gesher_egl_create_window_surface, or
 * null. */
void* gesher_egl_surface_hwnd(void* surface);

#ifdef __cplusplus
}
#endif
