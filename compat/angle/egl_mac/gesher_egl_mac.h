/*
 * Gesher on macOS: Android's EGL meanings over ANGLE-Metal (Phase 3 slice 2).
 *
 * The macOS twin of compat/bionic/include/gesher/egl_angle.h's job: one place
 * that turns "what an Android app asks EGL for" into "what ANGLE's Metal
 * backend can give", so the rest of Gesher never calls eglGetPlatformDisplay
 * or eglCreateWindowSurface directly. Pure C ABI, implemented in
 * gesher_egl_mac.m (Objective-C, ARC). EGL types are ANGLE's.
 *
 * THREADING (Core Animation rules, ANGLE SurfaceMtl.mm). Every entry point is
 * labelled below:
 *   [any]   safe on any thread.
 *   [main*] touches a CALayer. The function runs the layer part on the main
 *           queue itself (dispatch_sync when called from another thread, plain
 *           call when already on main). The caller must therefore never hold a
 *           lock the main thread can wait for, and the main run loop must be
 *           serviced (NSApplication or a dispatch_main/CFRunLoop) or the call
 *           blocks. On the main thread there is no hop at all.
 *   eglSwapBuffers / drawing: [any] (ANGLE presents the CAMetalDrawable from
 *   the swapping thread); only create/resize/destroy of a window surface and
 *   changes to the layer's geometry are [main*].
 */
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>

#ifdef __cplusplus
extern "C" {
#endif

/* [any] ANGLE's Metal display, initialized once and reference counted:
 * eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, type=METAL). EGL_NO_DISPLAY
 * when libEGL or a Metal device is missing; *egl_error then holds eglGetError().
 * Balance every successful call with gesher_egl_mac_release_display. */
EGLDisplay gesher_egl_mac_acquire_display(EGLint* egl_error);
void gesher_egl_mac_release_display(EGLDisplay dpy);

/* [any] eglChooseConfig with Android's requests made satisfiable on Metal:
 *   - Android-only attributes are dropped before ANGLE sees them
 *     (EGL_RECORDABLE_ANDROID 0x3142, EGL_FRAMEBUFFER_TARGET_ANDROID 0x3147,
 *     EGL_CONFORMANT only keeps the bits ANGLE reports);
 *   - EGL_RENDERABLE_TYPE with the ES 3.1 bit does not exist in the EGL
 *     headers; ES3_BIT (ceiling of ANGLE-Metal) is what is kept;
 *   - when nothing matches, a fixed ladder of relaxations is tried and the
 *     first step that matches wins: (1) no EGL_SAMPLES/EGL_SAMPLE_BUFFERS,
 *     (2) also stencil 0, (3) also depth 16 at most, (4) also alpha 0. The
 *     step used is returned in *relaxation (0 = exact) so callers can log it.
 * Returns EGL_TRUE with *num_config >= 1, else EGL_FALSE (EGL_BAD_MATCH-like
 * "none" is *num_config == 0 with EGL_TRUE, as eglChooseConfig does). */
EGLBoolean gesher_egl_mac_choose_config(EGLDisplay dpy, const EGLint* attribs,
                                        EGLConfig* configs, EGLint config_size,
                                        EGLint* num_config, int* relaxation);

/* [any] eglCreateContext for ES with Android's attribute meanings:
 * EGL_CONTEXT_CLIENT_VERSION / EGL_CONTEXT_MAJOR_VERSION 1 and 2 and 3.0 are
 * accepted; 3.1 and 3.2 fail with EGL_BAD_MATCH (the Metal ceiling is ES 3.0,
 * docs/angle.md's declared-version policy); Android's
 * EGL_CONTEXT_PRIORITY_LEVEL_IMG and other unknown attributes are dropped. */
EGLContext gesher_egl_mac_create_context(EGLDisplay dpy, EGLConfig config,
                                         EGLContext share, const EGLint* attribs);

/* [main*] A CAMetalLayer for a Gesher window: opaque, pixelFormat BGRA8Unorm,
 * framebufferOnly NO (glReadPixels and blits need to read the drawable),
 * contentsScale and drawableSize set from points x scale. The returned CALayer*
 * is +1 retained (CFBridgingRetain); free it with gesher_egl_mac_layer_release.
 * Hand it to an NSView as its layer, or pass it straight to
 * gesher_egl_mac_create_window_surface. NULL if there is no Metal device. */
void* gesher_egl_mac_layer_create(double width_points, double height_points, double scale);
/* [main*] New size in points (the view resized): updates bounds, contentsScale
 * and drawableSize. ANGLE-Metal then picks the new size up on its next
 * swap or eglQuerySurface. */
void gesher_egl_mac_layer_resize(void* layer, double width_points, double height_points, double scale);
void gesher_egl_mac_layer_release(void* layer); /* [any] */

/* [main*] eglCreateWindowSurface with EGLNativeWindowType = CALayer*.
 * `layer` is a CAMetalLayer (used directly: ANGLE adopts it) or any other
 * CALayer (ANGLE adds its own CAMetalLayer as a sublayer, which Gesher avoids
 * by always passing a CAMetalLayer). Android's EGL_RENDER_BUFFER and
 * EGL_ANDROID_* surface attributes are dropped. The layer must outlive the
 * surface; ANGLE does not retain beyond that. eglGetError is per thread and
 * the call may run on the main thread, so the error code is returned in
 * *egl_error (may be NULL); callers re-raise it on their own thread. */
EGLSurface gesher_egl_mac_create_window_surface(EGLDisplay dpy, EGLConfig config,
                                                void* layer, const EGLint* attribs,
                                                EGLint* egl_error);
/* [main*] eglDestroySurface for a window surface made above (ANGLE removes a
 * sublayer or detaches the layer on the main queue as well). */
EGLBoolean gesher_egl_mac_destroy_window_surface(EGLDisplay dpy, EGLSurface surface,
                                                 EGLint* egl_error);

#ifdef __cplusplus
}
#endif
