// Gesher on macOS: Android's EGL meanings over ANGLE-Metal. See
// gesher_egl_mac.h for the contract and the threading labels.
#include "gesher_egl_mac.h"
#include "gesher_egl_mac_interop.h"

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <EGL/eglext_angle.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <string.h>

#ifndef EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif
#define GESHER_EGL_RECORDABLE_ANDROID 0x3142
#define GESHER_EGL_FRAMEBUFFER_TARGET_ANDROID 0x3147
#define GESHER_EGL_CONTEXT_PRIORITY_LEVEL_IMG 0x3100

// ---------------------------------------------------------------- main queue

// Runs `block` on the main thread: directly if we are on it, else dispatch_sync.
// This is the single place the "[main*]" functions hop; nothing else in this
// file calls dispatch_sync.
static void on_main(dispatch_block_t block) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

// ------------------------------------------------------------------- display

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static EGLDisplay g_display = EGL_NO_DISPLAY;
static int g_refs = 0;

EGLDisplay gesher_egl_mac_acquire_display(EGLint* egl_error) {
  if (egl_error) *egl_error = EGL_SUCCESS;
  pthread_mutex_lock(&g_lock);
  if (g_display == EGL_NO_DISPLAY) {
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = EGL_NO_DISPLAY;
    if (get_platform_display) {
      const EGLint attribs[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
      dpy = get_platform_display(EGL_PLATFORM_ANGLE_ANGLE, (void*)EGL_DEFAULT_DISPLAY, attribs);
    }
    EGLint major = 0, minor = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) {
      if (egl_error) *egl_error = eglGetError();
      pthread_mutex_unlock(&g_lock);
      return EGL_NO_DISPLAY;
    }
    g_display = dpy;
  }
  g_refs++;
  EGLDisplay dpy = g_display;
  pthread_mutex_unlock(&g_lock);
  return dpy;
}

void gesher_egl_mac_release_display(EGLDisplay dpy) {
  pthread_mutex_lock(&g_lock);
  if (dpy == g_display && g_refs > 0 && --g_refs == 0) {
    eglTerminate(g_display);
    g_display = EGL_NO_DISPLAY;
  }
  pthread_mutex_unlock(&g_lock);
}

// -------------------------------------------------------------------- config

enum { kMaxAttribs = 64 };

// Copies `attribs` minus Android-only keys into out (EGL_NONE terminated),
// applying relaxation ladder step 0..4 (see gesher_egl_mac_choose_config).
// Returns the number of key/value pairs kept.
static int filter_config_attribs(const EGLint* attribs, EGLint* out, int step) {
  int n = 0;
  for (const EGLint* a = attribs; a && *a != EGL_NONE && n + 2 < kMaxAttribs; a += 2) {
    EGLint key = a[0], value = a[1];
    if (key == GESHER_EGL_RECORDABLE_ANDROID || key == GESHER_EGL_FRAMEBUFFER_TARGET_ANDROID) continue;
    if (step >= 1 && (key == EGL_SAMPLES || key == EGL_SAMPLE_BUFFERS)) continue;
    if (step >= 2 && key == EGL_STENCIL_SIZE) value = 0;
    if (step >= 3 && key == EGL_DEPTH_SIZE && value > 16) value = 16;
    if (step >= 4 && key == EGL_ALPHA_SIZE) value = 0;
    if (key == EGL_CONFORMANT || key == EGL_RENDERABLE_TYPE) {
      // ANGLE-Metal tops out at ES 3.0: ES2 and ES3 bits are all it can honour.
      value &= (EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT | EGL_OPENGL_ES_BIT | EGL_OPENGL_BIT | EGL_OPENVG_BIT);
    }
    out[n * 2] = key;
    out[n * 2 + 1] = value;
    n++;
  }
  out[n * 2] = EGL_NONE;
  return n;
}

EGLBoolean gesher_egl_mac_choose_config(EGLDisplay dpy, const EGLint* attribs, EGLConfig* configs,
                                        EGLint config_size, EGLint* num_config, int* relaxation) {
  EGLint filtered[kMaxAttribs * 2 + 1];
  for (int step = 0; step <= 4; step++) {
    filter_config_attribs(attribs, filtered, step);
    EGLint found = 0;
    if (!eglChooseConfig(dpy, filtered, configs, config_size, &found)) return EGL_FALSE;
    if (found > 0 || step == 4) {
      if (num_config) *num_config = found;
      if (relaxation) *relaxation = step;
      return EGL_TRUE;
    }
  }
  return EGL_FALSE;  // unreachable
}

// ------------------------------------------------------------------- context

EGLContext gesher_egl_mac_create_context(EGLDisplay dpy, EGLConfig config, EGLContext share,
                                         const EGLint* attribs) {
  EGLint major = 1, minor = 0;
  EGLint out[kMaxAttribs];
  int n = 0;
  for (const EGLint* a = attribs; a && *a != EGL_NONE && n + 7 < kMaxAttribs; a += 2) {
    EGLint key = a[0], value = a[1];
    if (key == EGL_CONTEXT_CLIENT_VERSION || key == EGL_CONTEXT_MAJOR_VERSION) {
      major = value;  // EGL_CONTEXT_CLIENT_VERSION and _MAJOR_VERSION are the same token (0x3098)
    } else if (key == EGL_CONTEXT_MINOR_VERSION) {
      minor = value;
    } else if (key == GESHER_EGL_CONTEXT_PRIORITY_LEVEL_IMG) {
      continue;  // Android hint; Metal has no equivalent queue priority here
    } else {
      out[n++] = key;
      out[n++] = value;
    }
  }
  if (share != EGL_NO_CONTEXT) {
    // One-context discipline (docs/angle.md): ANGLE contexts are not shared on
    // macOS (a share group can deadlock). Refuse explicitly and count it.
    gesher_egl_mac_note_share_request();
    const EGLint bad[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    return eglCreateContext(dpy, config, EGL_NO_CONTEXT, bad);  // ANGLE sets EGL_BAD_MATCH
  }
  if (major > 3 || (major == 3 && minor > 0)) {
    // The declared-version policy: ES 3.1+ is refused, as on the Windows port.
    // eglCreateContext would set EGL_BAD_MATCH itself with a real ANGLE; ask it
    // for something it cannot give so the error state is ANGLE's, not ours.
    const EGLint bad[] = {EGL_CONTEXT_MAJOR_VERSION, major, EGL_CONTEXT_MINOR_VERSION, minor, EGL_NONE};
    return eglCreateContext(dpy, config, share, bad);
  }
  out[n++] = EGL_CONTEXT_MAJOR_VERSION;
  out[n++] = major;
  out[n++] = EGL_CONTEXT_MINOR_VERSION;
  out[n++] = minor;
  out[n] = EGL_NONE;
  return eglCreateContext(dpy, config, share, out);
}

// -------------------------------------------------------------------- layers

void* gesher_egl_mac_layer_create(double width_points, double height_points, double scale) {
  __block CAMetalLayer* layer = nil;
  on_main(^{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return;
    layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.opaque = YES;
    layer.frame = CGRectMake(0, 0, width_points, height_points);
    layer.contentsScale = scale;
    layer.drawableSize = CGSizeMake(width_points * scale, height_points * scale);
  });
  return layer ? (void*)CFBridgingRetain(layer) : NULL;
}

void gesher_egl_mac_layer_resize(void* layer_ptr, double width_points, double height_points, double scale) {
  if (!layer_ptr) return;
  CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_ptr;
  on_main(^{
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.frame = CGRectMake(0, 0, width_points, height_points);
    layer.contentsScale = scale;
    layer.drawableSize = CGSizeMake(width_points * scale, height_points * scale);
    [CATransaction commit];
  });
}

void gesher_egl_mac_layer_release(void* layer_ptr) {
  if (layer_ptr) CFBridgingRelease(layer_ptr);
}

// ------------------------------------------------------------------- surfaces

EGLSurface gesher_egl_mac_create_window_surface(EGLDisplay dpy, EGLConfig config, void* layer,
                                                const EGLint* attribs, EGLint* egl_error) {
  EGLint out[kMaxAttribs];
  int n = 0;
  for (const EGLint* a = attribs; a && *a != EGL_NONE && n + 2 < kMaxAttribs; a += 2) {
    if (a[0] == EGL_RENDER_BUFFER) continue;  // Android passes EGL_BACK_BUFFER; the Metal layer is double buffered
    out[n++] = a[0];
    out[n++] = a[1];
  }
  out[n] = EGL_NONE;
  const EGLint* out_attribs = out;  // blocks cannot capture arrays; capture a pointer
  __block EGLSurface surface = EGL_NO_SURFACE;
  __block EGLint error = EGL_SUCCESS;
  on_main(^{
    surface = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)layer, out_attribs);
    if (surface == EGL_NO_SURFACE) error = eglGetError();
  });
  if (egl_error) *egl_error = error;
  return surface;
}

EGLBoolean gesher_egl_mac_destroy_window_surface(EGLDisplay dpy, EGLSurface surface, EGLint* egl_error) {
  __block EGLBoolean ok = EGL_FALSE;
  __block EGLint error = EGL_SUCCESS;
  on_main(^{
    ok = eglDestroySurface(dpy, surface);
    if (!ok) error = eglGetError();
  });
  if (egl_error) *egl_error = error;
  return ok;
}
