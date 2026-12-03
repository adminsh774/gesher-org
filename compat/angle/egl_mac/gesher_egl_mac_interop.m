// Gesher on macOS: AHardwareBuffer/EGLImage/fence interop over ANGLE-Metal and
// the format/caps table. Contract and design decisions: gesher_egl_mac_interop.h.
#define EGL_EGLEXT_PROTOTYPES 1
#include "gesher_egl_mac_interop.h"

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <EGL/eglext_angle.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif
#ifndef EGL_METAL_DEVICE_ANGLE
#define EGL_METAL_DEVICE_ANGLE 0x34A6
#endif
#ifndef EGL_SYNC_METAL_SHARED_EVENT_ANGLE
#define EGL_SYNC_METAL_SHARED_EVENT_ANGLE 0x34D8
#define EGL_SYNC_METAL_SHARED_EVENT_OBJECT_ANGLE 0x34D9
#define EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_LO_ANGLE 0x34DA
#define EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_HI_ANGLE 0x34DB
#endif

// --------------------------------------------------------------- format table

// IOSurface pixel formats are CoreVideo fourccs.
#define FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static const GesherMacFormat kFormats[] = {
    {GESHER_AHB_R8G8B8A8_UNORM, "R8G8B8A8_UNORM", 1, FOURCC('R', 'G', 'B', 'A'), MTLPixelFormatRGBA8Unorm, 4,
     "renderable and sampleable"},
    {GESHER_AHB_R8G8B8X8_UNORM, "R8G8B8X8_UNORM", 1, FOURCC('R', 'G', 'B', 'A'), MTLPixelFormatRGBA8Unorm, 4,
     "alpha byte exists in memory; the guest must treat it as 1.0"},
    {GESHER_AHB_BGRA8_PRIVATE, "BGRA8 (Gesher-private)", 1, FOURCC('B', 'G', 'R', 'A'), MTLPixelFormatBGRA8Unorm, 4,
     "layer/presenter format, not an Android format"},
    {GESHER_AHB_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT", 1, FOURCC('R', 'G', 'h', 'A'), MTLPixelFormatRGBA16Float, 8,
     "verify on the target GPU (probe prints the result)"},
    {GESHER_AHB_R8_UNORM, "R8_UNORM", 1, FOURCC('L', '0', '0', '8'), MTLPixelFormatR8Unorm, 1, "single channel"},
    {GESHER_AHB_R10G10B10A2_UNORM, "R10G10B10A2_UNORM", 1, FOURCC('l', '1', '0', 'r'), MTLPixelFormatBGR10A2Unorm, 4,
     "IOSurface l10r is B10G10R10A2 in memory; make_texture returns an R<->B swizzled view so the guest sees R10G10B10A2 (swizzle-on-bind decision); probe prints whether Metal accepts the surface"},
    {GESHER_AHB_R8G8B8_UNORM, "R8G8B8_UNORM", 0, 0, 0, 3,
     "no 3-byte Metal/IOSurface format: zero-copy refused (ENOTSUP); CPU buffer path (glTexImage2D)"},
    {GESHER_AHB_R5G6B5_UNORM, "R5G6B5_UNORM", 0, 0, 0, 2,
     "IOSurface has no 565 format Metal can view: zero-copy refused (ENOTSUP); CPU buffer path"},
    {0, NULL, 0, 0, 0, 0, NULL}};

const GesherMacFormat* gesher_egl_mac_formats(void) { return kFormats; }

static const GesherMacFormat* find_format(uint32_t ahb) {
  for (const GesherMacFormat* f = kFormats; f->name; f++)
    if (f->ahb_format == ahb) return f;
  return NULL;
}

// ------------------------------------------------------------------- helpers

static atomic_uint g_fallback_count;
static atomic_uint g_share_requests;

static int have_context(void) { return eglGetCurrentContext() != EGL_NO_CONTEXT; }

static int has_ext(const char* list, const char* name) {
  if (!list) return 0;
  size_t n = strlen(name);
  for (const char* p = list; (p = strstr(p, name)); p += n) {
    if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) return 1;
  }
  return 0;
}

// ANGLE's own MTLDevice (EGL_ANGLE_device_metal): textures handed to ANGLE must
// come from it. Falls back to the system default device (identical on a
// single-GPU Mac, wrong on a multi-GPU one: the fallback is logged).
static id<MTLDevice> angle_device(EGLDisplay dpy) {
  PFNEGLQUERYDISPLAYATTRIBEXTPROC query_display =
      (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
  PFNEGLQUERYDEVICEATTRIBEXTPROC query_device =
      (PFNEGLQUERYDEVICEATTRIBEXTPROC)eglGetProcAddress("eglQueryDeviceAttribEXT");
  if (query_display && query_device) {
    EGLAttrib dev = 0, mtl = 0;
    if (query_display(dpy, EGL_DEVICE_EXT, &dev) && dev && query_device((EGLDeviceEXT)dev, EGL_METAL_DEVICE_ANGLE, &mtl) &&
        mtl) {
      return (__bridge id<MTLDevice>)(void*)mtl;
    }
  }
  fprintf(stderr, "angle.egl_mac.device_fallback=system default (EGL_ANGLE_device_metal query failed)\n");
  return MTLCreateSystemDefaultDevice();
}

// -------------------------------------------------------------------- buffers

struct GesherMacBuffer {
  IOSurfaceRef surface;  // owned (+1)
  const GesherMacFormat* format;
  uint32_t width, height;
  atomic_int refs;
};

static void buffer_unref(GesherMacBuffer* b) {
  if (atomic_fetch_sub(&b->refs, 1) == 1) {
    CFRelease(b->surface);
    free(b);
  }
}

int gesher_egl_mac_buffer_alloc(EGLDisplay dpy, uint32_t width, uint32_t height, uint32_t ahb_format,
                                GesherMacBuffer** out) {
  (void)dpy;
  *out = NULL;
  const GesherMacFormat* f = find_format(ahb_format);
  if (!f || width == 0 || height == 0) return GESHER_MAC_EINVAL;
  if (!f->zero_copy) return GESHER_MAC_ENOTSUP;
  NSDictionary* props = @{
    (__bridge NSString*)kIOSurfaceWidth : @(width),
    (__bridge NSString*)kIOSurfaceHeight : @(height),
    (__bridge NSString*)kIOSurfaceBytesPerElement : @(f->bytes_per_pixel),
    (__bridge NSString*)kIOSurfacePixelFormat : @(f->iosurface_fourcc),
  };
  IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
  if (!surface) return GESHER_MAC_ENODEV;
  GesherMacBuffer* b = calloc(1, sizeof *b);
  if (!b) { CFRelease(surface); return GESHER_MAC_ENOMEM; }
  b->surface = surface;
  b->format = f;
  b->width = width;
  b->height = height;
  atomic_init(&b->refs, 1);
  *out = b;
  return GESHER_MAC_OK;
}

void gesher_egl_mac_buffer_free(GesherMacBuffer* buf) {
  if (buf) buffer_unref(buf);
}

void* gesher_egl_mac_buffer_lock(GesherMacBuffer* buf, size_t* bytes_per_row) {
  if (IOSurfaceLock(buf->surface, 0, NULL) != kIOReturnSuccess) return NULL;
  if (bytes_per_row) *bytes_per_row = IOSurfaceGetBytesPerRow(buf->surface);
  return IOSurfaceGetBaseAddress(buf->surface);
}
void gesher_egl_mac_buffer_unlock(GesherMacBuffer* buf) { IOSurfaceUnlock(buf->surface, 0, NULL); }
uint32_t gesher_egl_mac_buffer_width(const GesherMacBuffer* buf) { return buf->width; }
uint32_t gesher_egl_mac_buffer_height(const GesherMacBuffer* buf) { return buf->height; }

// --------------------------------------------------------------------- images

struct GesherMacImage {
  EGLImageKHR image;
  void* texture;  // CFBridgingRetain'ed id<MTLTexture>
  GesherMacBuffer* buffer;  // +1 reference
};

static id<MTLTexture> make_texture(EGLDisplay dpy, GesherMacBuffer* buf, MTLPixelFormat fmt) {
  id<MTLDevice> device = angle_device(dpy);
  if (!device) return nil;
  // The shim enforces the view/surface format agreement itself: Metal on the paravirtual CI
  // device (run 47035986491) accepted an R8 view over a 4-byte surface, so refusal cannot be
  // left to newTextureWithDescriptor:iosurface:.
  if ((int)fmt != (int)buf->format->mtl_pixel_format) return nil;
  MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                               width:buf->width
                                                                              height:buf->height
                                                                           mipmapped:NO];
  d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  d.storageMode = MTLStorageModeShared;
  id<MTLTexture> tex = [device newTextureWithDescriptor:d iosurface:buf->surface plane:0];
  if (!tex) return nil;  // nil on any mismatch
  if (buf->format->ahb_format == GESHER_AHB_R10G10B10A2_UNORM) {
    // Swizzle on bind (production decision): the l10r surface stores
    // B10G10R10A2, so an unswizzled view would hand the guest red/blue
    // swapped. A swizzled view keeps zero-copy and guest-correct
    // channels; telling the guest a different format would break the
    // Android format contract. Render-target writes through the view
    // rely on Metal applying the swizzle on store (ANGLE's Metal
    // backend relies on the same); the probe prints whether Metal accepts the surface.
    MTLTextureSwizzleChannels swizzle =
        MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen,
                                      MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
    id<MTLTexture> view = [tex newTextureViewWithPixelFormat:fmt
                                                  textureType:MTLTextureType2D
                                                       levels:NSMakeRange(0, 1)
                                                       slices:NSMakeRange(0, 1)
                                                      swizzle:swizzle];
    if (!view) return nil;
    return view;
  }
  return tex;
}

GesherMacImage* gesher_egl_mac_image_create(EGLDisplay dpy, EGLenum target, void* client_buffer,
                                            const EGLint* attribs, EGLint* egl_error) {
  (void)attribs;  // EGL_IMAGE_PRESERVED_KHR and friends: nothing to forward, the texture is always preserved
  if (egl_error) *egl_error = EGL_SUCCESS;
  if (target != EGL_NATIVE_BUFFER_ANDROID || !client_buffer) {
    if (egl_error) *egl_error = EGL_BAD_PARAMETER;
    return NULL;
  }
  GesherMacBuffer* buf = (GesherMacBuffer*)client_buffer;
  id<MTLTexture> tex = make_texture(dpy, buf, (MTLPixelFormat)buf->format->mtl_pixel_format);
  if (!tex) {
    if (egl_error) *egl_error = EGL_BAD_ALLOC;
    return NULL;
  }
  const EGLint image_attribs[] = {EGL_NONE};
  EGLImageKHR image =
      eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_METAL_TEXTURE_ANGLE, (EGLClientBuffer)(__bridge void*)tex, image_attribs);
  if (image == EGL_NO_IMAGE_KHR) {
    if (egl_error) *egl_error = eglGetError();
    return NULL;
  }
  GesherMacImage* im = calloc(1, sizeof *im);
  if (!im) {
    eglDestroyImageKHR(dpy, image);
    return NULL;
  }
  im->image = image;
  im->texture = (void*)CFBridgingRetain(tex);
  im->buffer = buf;
  atomic_fetch_add(&buf->refs, 1);
  return im;
}

EGLBoolean gesher_egl_mac_image_destroy(EGLDisplay dpy, GesherMacImage* im) {
  if (!im) return EGL_FALSE;
  EGLBoolean ok = eglDestroyImageKHR(dpy, im->image);
  CFBridgingRelease(im->texture);  // MTLTexture released here, with the IOSurface view
  buffer_unref(im->buffer);        // and the image's IOSurface reference
  free(im);
  return ok;
}

int gesher_egl_mac_image_bind_texture(GesherMacImage* im, unsigned target) {
  if (!have_context()) return GESHER_MAC_EACCES;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC fn =
      (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!fn) return GESHER_MAC_ENODEV;
  fn(target, (GLeglImageOES)im->image);
  return glGetError() == GL_NO_ERROR ? GESHER_MAC_OK : GESHER_MAC_EINVAL;
}

int gesher_egl_mac_image_create_mismatched_for_test(EGLDisplay dpy, GesherMacBuffer* buf, EGLint* egl_error) {
  // A view whose pixel format differs from the surface's must be refused. The shim's own
  // make_texture guard refuses it; the raw Metal behaviour is reported for information only
  // (the paravirtual CI device accepts mismatched views, so Metal is not the contract).
  MTLPixelFormat wrong = buf->format->mtl_pixel_format == MTLPixelFormatR8Unorm ? MTLPixelFormatRGBA16Float
                                                                                 : MTLPixelFormatR8Unorm;
  id<MTLDevice> device = angle_device(dpy);
  if (device) {
    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:wrong
                                                                                 width:buf->width
                                                                                height:buf->height
                                                                             mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> raw = [device newTextureWithDescriptor:d iosurface:buf->surface plane:0];
    fprintf(stderr, "angle.egl_mac.neg.format_mismatch.metal_raw=%s\n", raw ? "accepted" : "refused");
  }
  id<MTLTexture> tex = make_texture(dpy, buf, wrong);
  if (egl_error) *egl_error = tex ? EGL_SUCCESS : EGL_BAD_MATCH;
  return tex ? GESHER_MAC_OK /* contract violation: caller treats OK as failure */ : GESHER_MAC_EINVAL;
}

// ------------------------------------------------------------------- fallback

static void note_fallback(const char* what) {
  if (atomic_fetch_add(&g_fallback_count, 1) == 0) {
    fprintf(stderr, "angle.egl_mac.fallback=engaged (%s): zero-copy chain not used\n", what);
  }
}
unsigned gesher_egl_mac_fallback_count(void) { return atomic_load(&g_fallback_count); }

int gesher_egl_mac_buffer_upload_to_texture(GesherMacBuffer* buf, unsigned texture_target) {
  if (!have_context()) return GESHER_MAC_EACCES;
  // The fallback has no swizzle and no packed-10-bit path: BGRA8 and R10G10B10A2 bytes
  // uploaded as GL_RGBA/UNSIGNED_BYTE would silently swap red/blue or garble channels.
  // Refuse them instead (zero-copy is the only path for those formats).
  if (buf->format->ahb_format == GESHER_AHB_BGRA8_PRIVATE ||
      buf->format->ahb_format == GESHER_AHB_R10G10B10A2_UNORM) {
    return GESHER_MAC_ENOTSUP;
  }
  note_fallback("glTexImage2D upload");
  size_t stride = 0;
  const uint8_t* p = gesher_egl_mac_buffer_lock(buf, &stride);
  if (!p) return GESHER_MAC_ENODEV;
  GLenum fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
  GLint internal = GL_RGBA8;
  switch (buf->format->ahb_format) {
    case GESHER_AHB_R8_UNORM: fmt = GL_RED; internal = GL_R8; break;
    case GESHER_AHB_R16G16B16A16_FLOAT: type = GL_HALF_FLOAT; internal = GL_RGBA16F; break;
    case GESHER_AHB_R8G8B8A8_UNORM:
    case GESHER_AHB_R8G8B8X8_UNORM: break;
    default:
      gesher_egl_mac_buffer_unlock(buf);
      return GESHER_MAC_ENOTSUP;
  }
  glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(stride / buf->format->bytes_per_pixel));
  glTexImage2D(texture_target, 0, internal, (GLsizei)buf->width, (GLsizei)buf->height, 0, fmt, type, p);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  gesher_egl_mac_buffer_unlock(buf);
  return glGetError() == GL_NO_ERROR ? GESHER_MAC_OK : GESHER_MAC_EINVAL;
}

int gesher_egl_mac_buffer_readback(GesherMacBuffer* buf) {
  if (!have_context()) return GESHER_MAC_EACCES;
  if (buf->format->ahb_format == GESHER_AHB_BGRA8_PRIVATE ||
      buf->format->ahb_format == GESHER_AHB_R10G10B10A2_UNORM) {
    return GESHER_MAC_ENOTSUP;  // no swizzle / packed-10-bit readback in the fallback
  }
  note_fallback("glReadPixels readback");
  size_t stride = 0;
  uint8_t* p = gesher_egl_mac_buffer_lock(buf, &stride);
  if (!p) return GESHER_MAC_ENODEV;
  GLenum fmt = GL_RGBA, type = GL_UNSIGNED_BYTE;
  switch (buf->format->ahb_format) {
    case GESHER_AHB_R16G16B16A16_FLOAT: type = GL_HALF_FLOAT; break;
    case GESHER_AHB_R8_UNORM: fmt = GL_RED; break;
    case GESHER_AHB_R8G8B8A8_UNORM:
    case GESHER_AHB_R8G8B8X8_UNORM: break;
    default:
      gesher_egl_mac_buffer_unlock(buf);
      return GESHER_MAC_ENOTSUP;
  }
  glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(stride / buf->format->bytes_per_pixel));
  glReadPixels(0, 0, (GLsizei)buf->width, (GLsizei)buf->height, fmt, type, p);
  glPixelStorei(GL_PACK_ROW_LENGTH, 0);
  gesher_egl_mac_buffer_unlock(buf);
  return glGetError() == GL_NO_ERROR ? GESHER_MAC_OK : GESHER_MAC_EINVAL;
}

// --------------------------------------------------------------------- fences

typedef struct SlotSync {
  EGLSync sync;
  uint64_t value;
  struct SlotSync* next;
} SlotSync;

// One armed pipe. The listener block and the slot both hold a reference; whoever gets
// the write end first (atomic exchange) writes-then-closes it (fired) or just closes it
// (slot destroyed before the signal: the reader sees EOF).
typedef struct ArmState {
  _Atomic int wfd;
  atomic_int refs;
  struct ArmState* next;  // slot's list
} ArmState;

static pthread_mutex_t g_arms_lock = PTHREAD_MUTEX_INITIALIZER;  // guards every slot's arms list

static void arm_state_unref(ArmState* a) {
  if (atomic_fetch_sub(&a->refs, 1) == 1) free(a);
}
static void arm_state_finish(ArmState* a, int write_byte) {
  int fd = atomic_exchange(&a->wfd, -1);
  if (fd < 0) return;  // close-once
  if (write_byte) {
    char byte = 1;
    (void)write(fd, &byte, 1);
  }
  close(fd);
}

struct GesherMacFenceSlot {
  ArmState* arms;        // armed pipes not yet fired (guarded by g_arms_lock)
  EGLDisplay dpy;
  void* event;           // CFBridgingRetain'ed id<MTLSharedEvent>
  void* listener;        // CFBridgingRetain'ed MTLSharedEventListener
  _Atomic uint64_t next_value;
  SlotSync* syncs;       // context-thread only
};

GesherMacFenceSlot* gesher_egl_mac_fence_slot_create(EGLDisplay dpy) {
  id<MTLDevice> device = angle_device(dpy);
  if (!device) return NULL;
  id<MTLSharedEvent> ev = [device newSharedEvent];
  if (!ev) return NULL;
  GesherMacFenceSlot* s = calloc(1, sizeof *s);
  if (!s) return NULL;
  s->dpy = dpy;
  s->event = (void*)CFBridgingRetain(ev);
  dispatch_queue_t q = dispatch_queue_create("gesher.egl_mac.fence", DISPATCH_QUEUE_SERIAL);
  s->listener = (void*)CFBridgingRetain([[MTLSharedEventListener alloc] initWithDispatchQueue:q]);
  atomic_init(&s->next_value, 0);
  return s;
}

void gesher_egl_mac_fence_slot_destroy(GesherMacFenceSlot* s) {
  if (!s) return;
  // Destroy every sync, signalled or not (an unsignalled one would leak with its node).
  while (s->syncs) {
    SlotSync* n = s->syncs;
    s->syncs = n->next;
    eglDestroySync(s->dpy, n->sync);
    free(n);
  }
  // Pipes whose signal never arrived: close the write end so waiters get EOF, not a hang.
  pthread_mutex_lock(&g_arms_lock);
  ArmState* pending = s->arms;
  s->arms = NULL;
  pthread_mutex_unlock(&g_arms_lock);
  while (pending) {
    ArmState* a = pending;
    pending = a->next;
    arm_state_finish(a, 0);
    arm_state_unref(a);
  }
  CFBridgingRelease(s->listener);
  CFBridgingRelease(s->event);
  free(s);
}

// Registers the listener for `value`. With no callback a pipe is made; the
// returned fd is its read end and the listener owns (writes, then closes) the
// write end.
static int arm_listener(GesherMacFenceSlot* s, uint64_t value, void (*on_signal)(void*), void* user) {
  id<MTLSharedEvent> ev = (__bridge id<MTLSharedEvent>)s->event;
  MTLSharedEventListener* l = (__bridge MTLSharedEventListener*)s->listener;
  if (on_signal) {
    // Callback arms are NOT tracked: the block fires on the slot's dispatch queue and may
    // run after gesher_egl_mac_fence_slot_destroy(). The caller must keep `user` alive
    // until the callback ran or the process is done with the slot (see the header contract).
    [ev notifyListener:l atValue:value block:^(id<MTLSharedEvent> e, uint64_t v) {
      (void)e;
      (void)v;
      on_signal(user);
    }];
    return 0;
  }
  int fds[2];
  if (pipe(fds) < 0) return GESHER_MAC_ENODEV;
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  ArmState* a = calloc(1, sizeof *a);
  if (!a) {
    close(fds[0]);
    close(fds[1]);
    return GESHER_MAC_ENOMEM;
  }
  atomic_init(&a->wfd, fds[1]);
  atomic_init(&a->refs, 2);  // the block's and the slot list's
  pthread_mutex_lock(&g_arms_lock);
  a->next = s->arms;
  s->arms = a;
  pthread_mutex_unlock(&g_arms_lock);
  [ev notifyListener:l atValue:value block:^(id<MTLSharedEvent> e, uint64_t v) {
    (void)e;
    (void)v;
    arm_state_finish(a, 1);
    arm_state_unref(a);
  }];
  return fds[0];
}

int gesher_egl_mac_fence_arm_cpu(GesherMacFenceSlot* s, void (*on_signal)(void*), void* user, uint64_t* value_out) {
  uint64_t value = atomic_fetch_add(&s->next_value, 1) + 1;
  if (value_out) *value_out = value;
  return arm_listener(s, value, on_signal, user);
}

void gesher_egl_mac_fence_signal_cpu(GesherMacFenceSlot* s, uint64_t value) {
  ((__bridge id<MTLSharedEvent>)s->event).signaledValue = value;
}

int gesher_egl_mac_fence_arm_gl(GesherMacFenceSlot* s, void (*on_signal)(void*), void* user, uint64_t* value_out) {
  if (!have_context()) return GESHER_MAC_EACCES;
  uint64_t value = atomic_fetch_add(&s->next_value, 1) + 1;
  if (value_out) *value_out = value;
  const EGLAttrib attribs[] = {
      EGL_SYNC_METAL_SHARED_EVENT_OBJECT_ANGLE, (EGLAttrib)s->event,
      EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_LO_ANGLE, (EGLAttrib)(value & 0xffffffffu),
      EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_HI_ANGLE, (EGLAttrib)(value >> 32),
      EGL_NONE};
  EGLSync sync = eglCreateSync(s->dpy, EGL_SYNC_METAL_SHARED_EVENT_ANGLE, attribs);
  if (sync == EGL_NO_SYNC) return GESHER_MAC_ENODEV;
  // Arm the listener before glFlush submits the work, so a signal that lands
  // during the flush is not missed (notifyListener also fires immediately
  // when the value is already reached).
  int fd = arm_listener(s, value, on_signal, user);
  if (fd < 0) {
    eglDestroySync(s->dpy, sync);
    return fd;
  }
  glFlush();
  SlotSync* n = calloc(1, sizeof *n);
  if (!n) {
    // The sync is armed and flushed already; destroying it is safe, the listener still fires.
    eglDestroySync(s->dpy, sync);
    return fd;
  }
  n->sync = sync;
  n->value = value;
  n->next = s->syncs;
  s->syncs = n;
  return fd;
}

void gesher_egl_mac_fence_slot_collect(GesherMacFenceSlot* s) {
  uint64_t done = ((__bridge id<MTLSharedEvent>)s->event).signaledValue;
  // Drop list entries whose pipe already fired (wfd taken); the block keeps its own ref.
  pthread_mutex_lock(&g_arms_lock);
  for (ArmState** ap = &s->arms; *ap;) {
    ArmState* a = *ap;
    if (atomic_load(&a->wfd) < 0) {
      *ap = a->next;
      arm_state_unref(a);
    } else {
      ap = &a->next;
    }
  }
  pthread_mutex_unlock(&g_arms_lock);
  SlotSync** pp = &s->syncs;
  while (*pp) {
    SlotSync* n = *pp;
    if (n->value <= done) {
      eglDestroySync(s->dpy, n->sync);
      *pp = n->next;
      free(n);
    } else {
      pp = &n->next;
    }
  }
}

int gesher_egl_mac_fence_wait_fd(int fd, int timeout_ms) {
  if (fd < 0) return GESHER_MAC_EINVAL;
  struct pollfd p = {fd, POLLIN, 0};
  int r = poll(&p, 1, timeout_ms);
  if (r < 0) return GESHER_MAC_EINVAL;
  if (r == 0) return 0;
  // Error condition on the descriptor is not a signal either.
  if (p.revents & POLLERR) return GESHER_MAC_EINVAL;
  // Closed / invalid descriptor: poll reports POLLNVAL, which is not a signal.
  if (p.revents & POLLNVAL) return GESHER_MAC_EINVAL;
  // Hangup with no data: the slot was destroyed before the signal (EOF), not a signal.
  if ((p.revents & POLLHUP) && !(p.revents & POLLIN)) return GESHER_MAC_ENODEV;
  return 1;
}
int gesher_egl_mac_fence_dup_fd(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 0); }
int gesher_egl_mac_fence_import_wait(int fd, int timeout_ms) {
  if (fd < 0) return 1;  // EGL_NO_NATIVE_FENCE_FD_ANDROID: nothing to wait for
  return gesher_egl_mac_fence_wait_fd(fd, timeout_ms);
}

// ------------------------------------------------------------------- contexts

unsigned gesher_egl_mac_share_requests(void) { return atomic_load(&g_share_requests); }

// Called by gesher_egl_mac_create_context (gesher_egl_mac.m) when share != NO_CONTEXT.
void gesher_egl_mac_note_share_request(void) {
  if (atomic_fetch_add(&g_share_requests, 1) == 0) {
    fprintf(stderr, "angle.egl_mac.share_group=requested: refused (one-context discipline, docs/angle.md)\n");
  }
}

EGLBoolean gesher_egl_mac_context_handoff_release(EGLDisplay dpy) {
  if (!have_context()) return EGL_TRUE;
  glFlush();
  return eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

// ------------------------------------------------------------- external shader

char* gesher_egl_mac_rewrite_external_shader(const char* src, int* rewrote_count) {
  if (rewrote_count) *rewrote_count = 0;
  if (!src || !strstr(src, "samplerExternalOES") ) {
    // `#extension GL_OES_EGL_image_external` without a sampler use: nothing to rewrite.
    return NULL;
  }
  size_t len = strlen(src);
  char* out = malloc(len * 3 + 64);  // worst case: every char a '#' that gains a "//" prefix
  if (out == NULL) return NULL;
  size_t o = 0;
  int count = 0;
  const char* p = src;
  while (*p) {
    if (strncmp(p, "samplerExternalOES", 18) == 0) {
      memcpy(out + o, "sampler2D", 9);
      o += 9;
      p += 18;
      count++;
      continue;
    }
    // `#extension GL_OES_EGL_image_external(_essl3) : require|enable` -> commented out.
    if (*p == '#' && (p == src || p[-1] == '\n' || p[-1] == ' ' || p[-1] == '\t')) {
      const char* q = p + 1;
      while (*q == ' ' || *q == '\t') q++;
      if (strncmp(q, "extension", 9) == 0) {
        q += 9;
        while (*q == ' ' || *q == '\t') q++;
        if (strncmp(q, "GL_OES_EGL_image_external", 25) == 0) {
          memcpy(out + o, "//", 2);
          o += 2;
          // the rest of the line (ends at '\n') is copied as a comment; if the
          // sampler rewrite later hits this line it is inside a comment: harmless.
          count++;
          // fall through: the '#' itself is copied below, so p always advances
        }
      }
    }
    out[o++] = *p++;
  }
  out[o] = 0;
  if (rewrote_count) *rewrote_count = count;
  return out;
}

// ----------------------------------------------------------------------- GLES1

typedef struct {
  const char* name;
  int hard;  // 1 = hard error (fixed-function drawing cannot work), 0 = warn (state/query)
} Gles1Entry;

static const Gles1Entry kGles1[] = {
    {"glEnableClientState", 1}, {"glDisableClientState", 1}, {"glVertexPointer", 1}, {"glColorPointer", 1},
    {"glTexCoordPointer", 1},   {"glNormalPointer", 1},      {"glMatrixMode", 1},     {"glLoadIdentity", 1},
    {"glLoadMatrixf", 1},       {"glMultMatrixf", 1},        {"glPushMatrix", 1},     {"glPopMatrix", 1},
    {"glOrthof", 1},            {"glFrustumf", 1},           {"glTranslatef", 1},     {"glRotatef", 1},
    {"glScalef", 1},            {"glTexEnvf", 1},            {"glTexEnvi", 1},        {"glColor4f", 1},
    {"glAlphaFunc", 1},         {"glFogf", 0},               {"glFogfv", 0},          {"glLightfv", 0},
    {"glMaterialfv", 0},        {"glShadeModel", 0},         {"glClipPlanef", 0},     {"glPointSize", 0},
    {"glGetTexEnviv", 0},       {"glGetLightfv", 0},         {"glClientActiveTexture", 1},
    {"glDrawTexfOES", 0},       {"glDrawTexiOES", 0},        {NULL, 0}};

int gesher_egl_mac_report_gles1_gaps(void (*sink)(const char* line, void* user), void* user) {
  int missing = 0;
  char line[160];
  for (const Gles1Entry* e = kGles1; e->name; e++) {
    if (eglGetProcAddress(e->name) == NULL) {
      snprintf(line, sizeof line, "angle.egl_mac.gles1.%s=missing (%s)", e->name, e->hard ? "hard-error" : "warn");
      if (sink) sink(line, user);
      missing++;
    }
  }
  return missing;
}

// ----------------------------------------------------------------------- caps

int gesher_egl_mac_print_caps(EGLDisplay dpy, void (*sink)(const char*, void*), void* user) {
  int n = 0;
  char line[512];
#define EMIT(...)                                  \
  do {                                             \
    snprintf(line, sizeof line, __VA_ARGS__);      \
    if (sink) sink(line, user);                    \
    n++;                                           \
  } while (0)
  for (const GesherMacFormat* f = kFormats; f->name; f++) {
    EMIT("angle.egl_mac.caps.format.%s=%s (%s)", f->name, f->zero_copy ? "zero-copy" : "fallback-only", f->note);
  }
  EMIT("angle.egl_mac.caps.format.yuv=unsupported (EGL_METAL_TEXTURE_ANGLE imports one plane; YUV conversion is the decode path's job)");
  const char* ext = eglQueryString(dpy, EGL_EXTENSIONS);
  const char* want[] = {"EGL_ANGLE_metal_texture_client_buffer", "EGL_ANGLE_metal_shared_event_sync",
                        "EGL_ANGLE_iosurface_client_buffer", "EGL_ANGLE_device_metal", "EGL_KHR_image_base",
                        "EGL_KHR_gl_texture_2D_image", "EGL_KHR_fence_sync", "EGL_ANDROID_native_fence_sync", NULL};
  for (int i = 0; want[i]; i++) EMIT("angle.egl_mac.caps.egl.%s=%s", want[i], has_ext(ext, want[i]) ? "yes" : "no");
  if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
    EMIT("angle.egl_mac.caps.gl=unavailable (no current context)");
    return n;
  }
  const char* gl_ext = (const char*)glGetString(GL_EXTENSIONS);
  EMIT("angle.egl_mac.caps.gl.version=%s", (const char*)glGetString(GL_VERSION));
  EMIT("angle.egl_mac.caps.gl.renderer=%s", (const char*)glGetString(GL_RENDERER));
  EMIT("angle.egl_mac.caps.gl.glsl=%s", (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));
  GLint v = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
  EMIT("angle.egl_mac.caps.gl.max_texture_size=%d", v);
  const char* gl_want[] = {"GL_OES_EGL_image", "GL_OES_EGL_image_external", "GL_OES_EGL_image_external_essl3",
                           "GL_KHR_texture_compression_astc_ldr", "GL_ANGLE_texture_compression_dxt5", NULL};
  for (int i = 0; gl_want[i]; i++) EMIT("angle.egl_mac.caps.gl.%s=%s", gl_want[i], has_ext(gl_ext, gl_want[i]) ? "yes" : "no");
  GLint nfmt = 0;
  glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &nfmt);
  EMIT("angle.egl_mac.caps.gl.compressed_format_count=%d", nfmt);
  int etc2 = 0, astc = 0, s3tc = 0;
  GLint fmts[256];
  if (nfmt > 256) nfmt = 256;
  glGetIntegerv(GL_COMPRESSED_TEXTURE_FORMATS, fmts);
  for (int i = 0; i < nfmt; i++) {
    GLint f = fmts[i];
    if (f >= 0x9270 && f <= 0x9279) etc2++;                    // GL_COMPRESSED_R11_EAC .. RGBA8_ETC2_EAC family
    else if (f >= 0x93B0 && f <= 0x93DD) astc++;               // ASTC 4x4 .. 12x12, RGBA and sRGB
    else if (f >= 0x83F0 && f <= 0x83F3) s3tc++;
  }
  EMIT("angle.egl_mac.caps.gl.compressed.etc2_eac=%d", etc2);
  EMIT("angle.egl_mac.caps.gl.compressed.astc_ldr=%d", astc);
  EMIT("angle.egl_mac.caps.gl.compressed.s3tc=%d", s3tc);
  return n;
#undef EMIT
}
