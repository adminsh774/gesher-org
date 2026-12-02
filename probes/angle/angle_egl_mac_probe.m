// Phase 3 slice 2 probe: Gesher's EGL adapter (compat/angle/egl_mac) over
// ANGLE-Metal. Exercises, in order, as far as the machine allows:
//   display -> window-capable ES 3 config from an ANDROID-style request
//   (EGL_RECORDABLE_ANDROID, depth 24, stencil 8, 4x MSAA) -> ES 3.1 refusal ->
//   CAMetalLayer -> window surface from the main thread -> context current ->
//   clear + glReadPixels -> eglSwapBuffers -> resize -> destroy, then the same
//   surface create/destroy from a background thread while the main run loop
//   runs (the [main*] hop in gesher_egl_mac.h).
// Output is key=value lines "angle.egl_mac.<name>=<value>". Steps that cannot
// run on a paravirtual GPU print "angle.egl_mac.<step>=unavailable (<why>)"
// and the probe still exits 0: this RECORDS capability. Exit 1 only for a
// result that contradicts the adapter's contract (e.g. ES 3.1 accepted); exit
// 2 when there is no Metal display at all (data, like angle_probe_mac).
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <GLES3/gl3.h>
#include "gesher_egl_mac.h"

static int g_contract_failure = 0;

static void kv(const char* key, const char* value) { printf("angle.egl_mac.%s=%s\n", key, value ? value : "(null)"); }
static void kvi(const char* key, long long v) { printf("angle.egl_mac.%s=%lld\n", key, v); }
static void unavailable(const char* key, const char* why, EGLint err) {
  printf("angle.egl_mac.%s=unavailable (%s, egl error 0x%x)\n", key, why, err);
}

typedef struct {
  EGLDisplay dpy;
  EGLConfig config;
  void* layer;
  EGLSurface surface;
  EGLint error;
  int done;
} BgJob;

static void* bg_create(void* arg) {
  BgJob* job = (BgJob*)arg;
  job->surface = gesher_egl_mac_create_window_surface(job->dpy, job->config, job->layer, NULL, &job->error);
  job->done = 1;
  return NULL;
}

int main(void) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IONBF, 0);
    kv("probe", "angle_egl_mac_probe 1");

    EGLint err = 0;
    EGLDisplay dpy = gesher_egl_mac_acquire_display(&err);
    if (dpy == EGL_NO_DISPLAY) {
      unavailable("display", "no Metal display", err);
      return 2;
    }
    kv("display", "ok");
    kv("egl.version", eglQueryString(dpy, EGL_VERSION));

    // An Android EglManager-style request: RGBA8888 + depth 24 + stencil 8 + 4x MSAA
    // + EGL_RECORDABLE_ANDROID, window surface, ES 3 renderable.
    const EGLint android_request[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_SAMPLE_BUFFERS, 1, EGL_SAMPLES, 4,
        0x3142 /* EGL_RECORDABLE_ANDROID */, 1,
        EGL_NONE};
    EGLConfig config = NULL;
    EGLint num = 0;
    int relaxation = -1;
    if (!gesher_egl_mac_choose_config(dpy, android_request, &config, 1, &num, &relaxation) || num < 1) {
      unavailable("config", "no window ES3 config even after relaxation", eglGetError());
      gesher_egl_mac_release_display(dpy);
      return 0;
    }
    kvi("config.relaxation_step", relaxation);
    EGLint v = 0;
    const struct { const char* name; EGLint attr; } attrs[] = {
        {"config.depth", EGL_DEPTH_SIZE}, {"config.stencil", EGL_STENCIL_SIZE},
        {"config.samples", EGL_SAMPLES}, {"config.alpha", EGL_ALPHA_SIZE},
        {"config.renderable_type", EGL_RENDERABLE_TYPE}, {"config.surface_type", EGL_SURFACE_TYPE}};
    for (size_t i = 0; i < sizeof attrs / sizeof attrs[0]; i++) {
      eglGetConfigAttrib(dpy, config, attrs[i].attr, &v);
      kvi(attrs[i].name, v);
    }

    // The ES 3.1 refusal (Metal ceiling is 3.0).
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint es31[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE};
    EGLContext bad = gesher_egl_mac_create_context(dpy, config, EGL_NO_CONTEXT, es31);
    if (bad != EGL_NO_CONTEXT) {
      kv("es31_refused", "NO: contract violated");
      g_contract_failure = 1;
      eglDestroyContext(dpy, bad);
    } else {
      kvi("es31_refused", eglGetError());  // expect 0x3009 EGL_BAD_MATCH
    }

    const EGLint es3[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = gesher_egl_mac_create_context(dpy, config, EGL_NO_CONTEXT, es3);
    if (ctx == EGL_NO_CONTEXT) {
      unavailable("context", "ES 3.0 context", eglGetError());
      gesher_egl_mac_release_display(dpy);
      return g_contract_failure;
    }
    kv("context", "ok");

    void* layer = gesher_egl_mac_layer_create(64, 48, 2.0);
    if (!layer) {
      unavailable("layer", "no Metal device for CAMetalLayer", 0);
      eglDestroyContext(dpy, ctx);
      gesher_egl_mac_release_display(dpy);
      return g_contract_failure;
    }
    kv("layer", "ok (CAMetalLayer 64x48 pt at 2x)");

    EGLSurface surface = gesher_egl_mac_create_window_surface(dpy, config, layer, NULL, &err);
    if (surface == EGL_NO_SURFACE) {
      unavailable("window_surface", "eglCreateWindowSurface", err);
    } else {
      kv("window_surface", "ok");
      EGLint w = 0, h = 0;
      eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
      eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
      printf("angle.egl_mac.window_surface.size=%dx%d\n", w, h);  // expect 128x96
      if (eglMakeCurrent(dpy, surface, surface, ctx)) {
        glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        unsigned char px[4] = {0, 0, 0, 0};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        printf("angle.egl_mac.pixel_after_clear=%u,%u,%u,%u\n", px[0], px[1], px[2], px[3]);
        kv("swap", eglSwapBuffers(dpy, surface) ? "ok" : "failed");
        gesher_egl_mac_layer_resize(layer, 32, 24, 2.0);
        eglSwapBuffers(dpy, surface);
        eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
        eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
        printf("angle.egl_mac.window_surface.size_after_resize=%dx%d\n", w, h);  // expect 64x48
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      } else {
        unavailable("make_current", "eglMakeCurrent on window surface", eglGetError());
      }
      kv("window_surface.destroy", gesher_egl_mac_destroy_window_surface(dpy, surface, &err) ? "ok" : "failed");
    }

    // Background-thread create: the adapter must hop to the main queue, so the
    // main thread has to keep its run loop turning while it waits.
    BgJob job = {dpy, config, layer, EGL_NO_SURFACE, 0, 0};
    pthread_t t;
    if (pthread_create(&t, NULL, bg_create, &job) == 0) {
      NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:20];
      while (!job.done && [limit timeIntervalSinceNow] > 0) {
        [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
      }
      if (!job.done) {
        kv("window_surface.from_background_thread", "TIMEOUT (main run loop did not service the hop)");
        g_contract_failure = 1;
      } else {
        pthread_join(t, NULL);
        if (job.surface != EGL_NO_SURFACE) {
          kv("window_surface.from_background_thread", "ok");
          gesher_egl_mac_destroy_window_surface(dpy, job.surface, NULL);
        } else {
          unavailable("window_surface.from_background_thread", "eglCreateWindowSurface", job.error);
        }
      }
    }

    eglDestroyContext(dpy, ctx);
    gesher_egl_mac_layer_release(layer);
    gesher_egl_mac_release_display(dpy);
    kv("status", g_contract_failure ? "contract failure" : "ok");
  }
  return g_contract_failure;
}
