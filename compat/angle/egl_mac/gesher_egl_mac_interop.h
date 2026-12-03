/*
 * Gesher on macOS: AHardwareBuffer/EGLImage/fence interop over ANGLE-Metal
 * (Phase 3 slice 3) and the format/caps table (slice 4). Companion of
 * gesher_egl_mac.h; same labels ([any], [main*]); same EGL types (ANGLE's).
 *
 * DESIGN DECISIONS (each one is a rule the code follows)
 *
 * 1. ONE PRODUCER PER IMAGE. A guest's eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID)
 *    is the *guest-facing* target; ANGLE never sees it. The adapter resolves the
 *    client buffer to a Gesher buffer (GesherMacBuffer, IOSurface-backed) and
 *    gives ANGLE exactly one kind of EGLImage: EGL_METAL_TEXTURE_ANGLE (0x34A7)
 *    over an MTLTexture that views the IOSurface. EGL_IOSURFACE_ANGLE is a
 *    *pbuffer* client buffer (eglCreatePbufferFromClientBuffer + eglBindTexImage
 *    on a rectangle texture), a different producer, and is NOT used here.
 *    Both ends are in one process: the MTLTexture is created on ANGLE's own
 *    MTLDevice (EGL_ANGLE_device_metal) and handed to ANGLE as a pointer.
 *    No Mach-port or IOSurface-ID round trip, no cross-process sharing.
 * 2. LIFETIME. gesher_egl_mac_image_create retains the IOSurface and the
 *    MTLTexture; gesher_egl_mac_image_destroy (= eglDestroyImageKHR) is the
 *    release point for both. A buffer therefore stays valid for as long as any
 *    image made from it exists, whatever the guest does with its own handle.
 * 3. PIXEL FORMAT is decided when the buffer is allocated (table in the .m,
 *    reported by gesher_egl_mac_format_caps): AHardwareBuffer format ->
 *    IOSurface fourcc -> MTLPixelFormat. The texture view is created with the
 *    SAME MTLPixelFormat the IOSurface was allocated for; a mismatch (wrong
 *    format, or size/plane the surface does not have) is refused by Metal and
 *    returned as GESHER_MAC_EINVAL, never reinterpreted.
 * 4. FENCES. The adapter (not ANGLE, not the guest) creates one MTLSharedEvent
 *    per SLOT (a slot = one buffer in a swapchain/queue; long lived) and gives
 *    each use of the slot a new monotonically increasing signal value. ANGLE
 *    inserts the signal into the GL command stream through an
 *    EGL_ANGLE_metal_shared_event_sync sync (EGL_SYNC_METAL_SHARED_EVENT_ANGLE,
 *    handed our event + value). eglCopyMetalSharedEventANGLE is only used to
 *    check ANGLE signals the event we gave it. The fd is a pipe read end that
 *    becomes readable (one byte, then EOF) when the value is reached: the same
 *    shape as Gesher's CreateSyncFence()/TimerfdRead() pipe fences
 *    (compat/posix/src/internal.h). The adapter owns the write end, the
 *    caller owns every fd it is given or dup'ed. When Gesher's own fence is
 *    wanted instead of a pipe, pass an on_signal callback (it runs once, on a
 *    private serial queue, and must be async-signal-light: SignalSyncFence).
 * 5. ONE CONTEXT. ANGLE contexts are not shared on macOS (a share group can
 *    deadlock). gesher_egl_mac_create_context refuses share_context !=
 *    EGL_NO_CONTEXT with EGL_BAD_MATCH and counts the request
 *    (gesher_egl_mac_share_requests). THREAD OWNERSHIP: a context is current
 *    on one thread at a time. Handing it to another thread = old thread calls
 *    gesher_egl_mac_context_handoff_release (glFlush + MakeCurrent NONE),
 *    then the new thread MakeCurrent. Every GL-touching function below says
 *    "needs current context": calling it without one fails with EGL_BAD_ACCESS.
 * 6. FALLBACK. gesher_egl_mac_buffer_upload_to_texture / _readback copy
 *    through glTexImage2D / glReadPixels. They are a FALLBACK: each call logs
 *    "angle.egl_mac.fallback ..." to stderr the first time and bumps
 *    gesher_egl_mac_fallback_count. They run on the context-owning thread only.
 */
#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AHardwareBuffer_Format values (android/hardware_buffer.h). */
enum {
  GESHER_AHB_R8G8B8A8_UNORM = 1,
  GESHER_AHB_R8G8B8X8_UNORM = 2,
  GESHER_AHB_R8G8B8_UNORM = 3,
  GESHER_AHB_R5G6B5_UNORM = 4,
  GESHER_AHB_R16G16B16A16_FLOAT = 0x16,
  GESHER_AHB_R10G10B10A2_UNORM = 0x2b,
  GESHER_AHB_R8_UNORM = 0x38,
  GESHER_AHB_BGRA8_PRIVATE = 0x7f000001, /* Gesher-internal: layers/presenter, not an Android format */
};

/* Errors (negative errno style, 0 = ok). */
enum {
  GESHER_MAC_OK = 0,
  GESHER_MAC_EINVAL = -22,     /* mismatch / bad description */
  GESHER_MAC_ENOTSUP = -95,    /* format or path has no ANGLE-Metal zero-copy route */
  GESHER_MAC_ENODEV = -19,     /* no Metal device / extension missing */
  GESHER_MAC_EACCES = -13,     /* no current context on this thread */
  GESHER_MAC_ENOMEM = -12,     /* allocation failed */
};

typedef struct GesherMacBuffer GesherMacBuffer; /* IOSurface-backed AHardwareBuffer */
typedef struct GesherMacImage GesherMacImage;   /* an EGLImage made over one */
typedef struct GesherMacFenceSlot GesherMacFenceSlot;

/* ---- slice 4: formats and caps ---------------------------------------- */

typedef struct {
  uint32_t ahb_format;
  const char* name;
  int zero_copy;           /* 1 = IOSurface + MTLTexture route exists in this table */
  uint32_t iosurface_fourcc;
  uint32_t mtl_pixel_format; /* MTLPixelFormat raw value, 0 when none */
  uint32_t bytes_per_pixel;
  const char* note;
} GesherMacFormat;

/* The static table (terminated by name == NULL). Entries with zero_copy == 0
 * are served by the fallback path or refused; see the note field. YUV formats
 * are NOT in the table: ANGLE-Metal's EGL_METAL_TEXTURE_ANGLE imports one
 * plane (EGL_METAL_TEXTURE_ARRAY_SLICE_ANGLE only picks an array slice), so
 * multi-planar IOSurfaces have no import path here. Decode output is the
 * decode path's job (docs/angle.md). */
const GesherMacFormat* gesher_egl_mac_formats(void);

/* [any] Prints "angle.egl_mac.caps.*" lines for the table and (with a display)
 * for ANGLE: EGL/GL extension presence, texture size, compressed formats,
 * version strings. Needs a current ES context for the GL part; without one
 * only the table and EGL part print. Returns the number of lines printed. */
int gesher_egl_mac_print_caps(EGLDisplay dpy, void (*sink)(const char* line, void* user), void* user);

/* ---- slice 3: buffers and images --------------------------------------- */

/* [any] Allocates an IOSurface-backed buffer (width x height, one layer).
 * GESHER_MAC_ENOTSUP for formats without a zero-copy route (the guest path
 * then keeps its CPU buffer and uses the fallback). */
int gesher_egl_mac_buffer_alloc(EGLDisplay dpy, uint32_t width, uint32_t height, uint32_t ahb_format,
                                GesherMacBuffer** out);
void gesher_egl_mac_buffer_free(GesherMacBuffer* buf); /* drops the caller's reference; images keep theirs */
/* CPU access to the IOSurface (what AHardwareBuffer_lock gives the guest). */
void* gesher_egl_mac_buffer_lock(GesherMacBuffer* buf, size_t* bytes_per_row);
void gesher_egl_mac_buffer_unlock(GesherMacBuffer* buf);
uint32_t gesher_egl_mac_buffer_width(const GesherMacBuffer* buf);
uint32_t gesher_egl_mac_buffer_height(const GesherMacBuffer* buf);

/* [any] The guest's eglCreateImageKHR. `target` EGL_NATIVE_BUFFER_ANDROID with
 * `client_buffer` a GesherMacBuffer* is the zero-copy chain (decision 1);
 * any other target returns NULL with *egl_error EGL_BAD_PARAMETER. */
GesherMacImage* gesher_egl_mac_image_create(EGLDisplay dpy, EGLenum target, void* client_buffer,
                                            const EGLint* attribs, EGLint* egl_error);
/* Release point of the IOSurface and MTLTexture (decision 2). [any] */
EGLBoolean gesher_egl_mac_image_destroy(EGLDisplay dpy, GesherMacImage* image);
/* glEGLImageTargetTexture2DOES(target, image). Needs current context. */
int gesher_egl_mac_image_bind_texture(GesherMacImage* image, unsigned target);

/* Same via a texture *not* made by the adapter (negative control: a texture
 * with a different pixel format than the IOSurface). Returns GESHER_MAC_EINVAL
 * and creates no image. Only for the probe. */
int gesher_egl_mac_image_create_mismatched_for_test(EGLDisplay dpy, GesherMacBuffer* buf, EGLint* egl_error);

/* ---- fallback (decision 6); need current context ----------------------- */
int gesher_egl_mac_buffer_upload_to_texture(GesherMacBuffer* buf, unsigned texture_target);
int gesher_egl_mac_buffer_readback(GesherMacBuffer* buf); /* glReadPixels from the bound framebuffer into the surface */
unsigned gesher_egl_mac_fallback_count(void);

/* ---- fences (decision 4) ----------------------------------------------- */

/* [any] One slot = one MTLSharedEvent made by the adapter on ANGLE's device. */
GesherMacFenceSlot* gesher_egl_mac_fence_slot_create(EGLDisplay dpy);
void gesher_egl_mac_fence_slot_destroy(GesherMacFenceSlot* slot);

/* Needs current context. Allocates the next signal value for the slot, makes an
 * EGL_SYNC_METAL_SHARED_EVENT_ANGLE sync carrying it, glFlush()es, and returns
 * the pipe read fd (or, with on_signal != NULL, calls it once on signal and
 * returns 0). The sync is destroyed by gesher_egl_mac_fence_slot_collect() on
 * the context thread. Returns <0 (GESHER_MAC_*) on error. */
int gesher_egl_mac_fence_arm_gl(GesherMacFenceSlot* slot, void (*on_signal)(void*), void* user, uint64_t* value_out);
/* [any] Same, but the signal comes from gesher_egl_mac_fence_signal_cpu (used by
 * the probe, and by CPU-produced buffers). */
int gesher_egl_mac_fence_arm_cpu(GesherMacFenceSlot* slot, void (*on_signal)(void*), void* user, uint64_t* value_out);
void gesher_egl_mac_fence_signal_cpu(GesherMacFenceSlot* slot, uint64_t value);
/* Needs current context: destroys syncs of already signaled values. */
void gesher_egl_mac_fence_slot_collect(GesherMacFenceSlot* slot);
/* [any] 1 signaled, 0 timeout, <0 error. Poll on the fd (timeout_ms < 0 = forever).
 * Contract: fd < 0, a closed/invalid descriptor (POLLNVAL) or a descriptor in error
 * (POLLERR) -> GESHER_MAC_EINVAL (never 1);
 * the slot destroyed before the signal (writer end closed, EOF) -> GESHER_MAC_ENODEV.
 * Level-triggered: a signaled fd keeps returning 1 until it is closed.
 * Destroy contract: gesher_egl_mac_fence_slot_destroy closes every pending pipe arm
 * (waiters get ENODEV). Callback arms (on_signal != NULL) are NOT tracked: the callback
 * may fire after slot_destroy on the slot's dispatch queue, so `user` must outlive it.
 * ENOTSUP: a format with no zero-copy route and no fallback (BGRA8, R10G10B10A2)
 * is refused by upload_to_texture and readback. */
int gesher_egl_mac_fence_wait_fd(int fd, int timeout_ms);
/* [any] eglDupNativeFenceFDANDROID: an independent duplicate. */
int gesher_egl_mac_fence_dup_fd(int fd);
/* [any] eglWaitSyncKHR on an imported EGL_SYNC_NATIVE_FENCE_FD_ANDROID: a CPU
 * wait (poll) before the caller issues more GL. A GPU-side wait is NOT built. */
int gesher_egl_mac_fence_import_wait(int fd, int timeout_ms);

/* ---- context discipline (decision 5) ------------------------------------ */
unsigned gesher_egl_mac_share_requests(void);
void gesher_egl_mac_note_share_request(void); /* internal: called by gesher_egl_mac_create_context */
EGLBoolean gesher_egl_mac_context_handoff_release(EGLDisplay dpy);

/* ---- GLES1 and external sampler (slice 4) -------------------------------- */

/* Rewrites a GLSL ES source so `samplerExternalOES` becomes `sampler2D` and
 * the `#extension GL_OES_EGL_image_external[_essl3] : require/enable` line is
 * commented out. Returns a malloc'ed string (free()), or NULL when the source
 * does not use the extension (nothing to do; use the original). [any] */
char* gesher_egl_mac_rewrite_external_shader(const char* source, int* rewrote_count);

/* Names the GLES1 entry points ANGLE has no path for, by asking
 * eglGetProcAddress. Prints one "angle.egl_mac.gles1.<name>=missing" per
 * missing function through sink, returns the number missing. Hard-error vs
 * warn classification is in the table inside the .m (hard: fixed-function
 * drawing; warn: queries). */
int gesher_egl_mac_report_gles1_gaps(void (*sink)(const char* line, void* user), void* user);

#ifdef __cplusplus
}
#endif
