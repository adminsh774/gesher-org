// Phase 3 slices 3+4 probe: AHardwareBuffer/IOSurface interop, fences, formats
// and caps through the adapter (compat/angle/egl_mac/gesher_egl_mac_interop.h).
// Output: key=value lines "angle.egl_mac.interop.<name>=<value>" plus the
// "angle.egl_mac.caps.*" and "angle.egl_mac.gles1.*" lines. Steps a paravirtual
// runner GPU cannot do print "unavailable (...)": the probe RECORDS capability.
// Exit 0 = ran (unavailable steps are data), 2 = no Metal display, 1 = a
// result contradicting the adapter's contract (negative control passed when it
// must fail, wrong pixel, share group accepted, ...).
#import <Foundation/Foundation.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <GLES3/gl3.h>
#include "gesher_egl_mac.h"
#include "gesher_egl_mac_interop.h"

static int g_fail = 0;
static void kv(const char* k, const char* v) { printf("angle.egl_mac.interop.%s=%s\n", k, v); }
static void kvf(const char* k, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void kvf(const char* k, const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  kv(k, buf);
}
static void contract(const char* k, const char* why) {
  printf("angle.egl_mac.interop.%s=CONTRACT FAILURE (%s)\n", k, why);
  g_fail = 1;
}
static void sink(const char* line, void* user) { (void)user; puts(line); }

static void put_rgba(void* base, size_t stride, uint32_t w, uint32_t h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  for (uint32_t y = 0; y < h; y++) {
    uint8_t* row = (uint8_t*)base + y * stride;
    for (uint32_t x = 0; x < w; x++) {
      row[x * 4 + 0] = r; row[x * 4 + 1] = g; row[x * 4 + 2] = b; row[x * 4 + 3] = a;
    }
  }
}

static GLuint compile(GLenum type, const char* src, char* log, size_t logn) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { glGetShaderInfoLog(s, (GLsizei)logn, NULL, log); return 0; }
  return s;
}

int main(void) {
  @autoreleasepool {
    setvbuf(stdout, NULL, _IONBF, 0);
    kv("probe", "angle_egl_mac_interop_probe 1");
    EGLint err = 0;
    EGLDisplay dpy = gesher_egl_mac_acquire_display(&err);
    if (dpy == EGL_NO_DISPLAY) { kvf("display", "unavailable (no Metal display, egl error 0x%x)", err); return 2; }
    kv("display", "ok");

    // One context, surfaceless (or a 1x1 pbuffer). Single-context discipline.
    const EGLint cfg_attribs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                  EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig config = NULL;
    EGLint num = 0;
    int relax = 0;
    eglBindAPI(EGL_OPENGL_ES_API);
    if (!gesher_egl_mac_choose_config(dpy, cfg_attribs, &config, 1, &num, &relax) || num < 1) {
      kv("context", "unavailable (no pbuffer ES3 config)");
      gesher_egl_mac_print_caps(dpy, sink, NULL);
      gesher_egl_mac_release_display(dpy);
      return 0;
    }
    const EGLint es3[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = gesher_egl_mac_create_context(dpy, config, EGL_NO_CONTEXT, es3);
    if (ctx == EGL_NO_CONTEXT) {
      kvf("context", "unavailable (ES 3.0 context, egl error 0x%x)", eglGetError());
      gesher_egl_mac_release_display(dpy);
      return 0;
    }
    const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface pbuf = eglCreatePbufferSurface(dpy, config, pb);
    if (!eglMakeCurrent(dpy, pbuf, pbuf, ctx)) {
      kvf("context", "unavailable (eglMakeCurrent, egl error 0x%x)", eglGetError());
      gesher_egl_mac_release_display(dpy);
      return 0;
    }
    kv("context", "ok (single, thread-owned)");

    // ---- negative control: two-context / share group is refused and counted.
    EGLContext shared = gesher_egl_mac_create_context(dpy, config, ctx, es3);
    EGLint share_err = eglGetError();
    if (shared != EGL_NO_CONTEXT) { contract("neg.two_context", "share group accepted"); eglDestroyContext(dpy, shared); }
    else kvf("neg.two_context", "refused (egl error 0x%x, share requests=%u)", share_err, gesher_egl_mac_share_requests());

    // ---- slice 4: formats and caps (table + ANGLE + GL).
    gesher_egl_mac_print_caps(dpy, sink, NULL);
    int gles1_missing = gesher_egl_mac_report_gles1_gaps(sink, NULL);
    kvf("gles1.missing_count", "%d", gles1_missing);

    // ---- negative control: no IOSurface behind the buffer.
    EGLint e2 = 0;
    GesherMacImage* none = gesher_egl_mac_image_create(dpy, 0x3140 /*EGL_NATIVE_BUFFER_ANDROID*/, NULL, NULL, &e2);
    if (none) contract("neg.no_iosurface", "image created from NULL buffer");
    else kvf("neg.no_iosurface", "refused (egl error 0x%x)", e2);
    GesherMacBuffer* ignored = NULL;
    int rc = gesher_egl_mac_buffer_alloc(dpy, 8, 8, GESHER_AHB_R5G6B5_UNORM, &ignored);
    kvf("neg.no_zero_copy_format", "R5G6B5 alloc rc=%d (expect %d ENOTSUP)", rc, GESHER_MAC_ENOTSUP);
    if (rc != GESHER_MAC_ENOTSUP) { contract("neg.no_zero_copy_format", "R5G6B5 allocated"); }

    // ---- per-format zero-copy chain: alloc -> CPU write -> EGLImage -> texture -> FBO readback.
    for (const GesherMacFormat* f = gesher_egl_mac_formats(); f->name; f++) {
      if (!f->zero_copy) continue;
      char key[96];
      snprintf(key, sizeof key, "format.%s", f->name);
      GesherMacBuffer* b = NULL;
      rc = gesher_egl_mac_buffer_alloc(dpy, 16, 8, f->ahb_format, &b);
      if (rc != 0) { kvf(key, "unavailable (IOSurface alloc rc=%d)", rc); continue; }
      GesherMacImage* im = gesher_egl_mac_image_create(dpy, 0x3140, b, NULL, &e2);
      if (!im) { kvf(key, "unavailable (EGLImage over MTLTexture, egl error 0x%x)", e2); gesher_egl_mac_buffer_free(b); continue; }
      kvf(key, "image ok");
      gesher_egl_mac_image_destroy(dpy, im);
      gesher_egl_mac_buffer_free(b);
    }

    // ---- R10G10B10A2 zero-copy: discriminating pixel R10=1023 G10=512 B10=0 A2=3.
    // Android word 0xC00803FF (R[0-9] G[10-19] B[20-29] A[30-31]); l10r/BGR10A2 word
    // 0xFFF80000 (B[0-9] G[10-19] R[20-29] A[30-31]). A readback word of 0xC00803FF means
    // no swap happened: contract failure.
    {
      GesherMacBuffer* rb = NULL;
      GesherMacImage* ri = NULL;
      if (gesher_egl_mac_buffer_alloc(dpy, 16, 8, GESHER_AHB_R10G10B10A2_UNORM, &rb) == 0 &&
          (ri = gesher_egl_mac_image_create(dpy, 0x3140, rb, NULL, &e2)) != NULL) {
        size_t rstride = 0;
        GLuint rtex = 0, rfbo = 0;
        glGenTextures(1, &rtex);
        glBindTexture(GL_TEXTURE_2D, rtex);
        int rbrc = gesher_egl_mac_image_bind_texture(ri, GL_TEXTURE_2D);
        glGenFramebuffers(1, &rfbo);
        glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtex, 0);
        GLenum rfs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (rbrc == 0 && rfs == GL_FRAMEBUFFER_COMPLETE) {
          // CPU -> GL
          uint32_t* w = (uint32_t*)gesher_egl_mac_buffer_lock(rb, &rstride);
          if (!w) contract("r10.cpu_to_gl", "IOSurface lock failed");
          else {
            for (uint32_t y = 0; y < 8; y++) {
              uint32_t* row = (uint32_t*)((uint8_t*)w + y * rstride);
              for (uint32_t x = 0; x < 16; x++) row[x] = 0xC00803FFu;
            }
            gesher_egl_mac_buffer_unlock(rb);
            uint8_t rp[4] = {0};
            glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rp);
            kvf("r10.cpu_to_gl", "%u,%u,%u,%u (expect px0<=1, 127<=px1<=129, px2>=254, px3==255)", rp[0], rp[1], rp[2], rp[3]);
            if (!(rp[0] <= 1 && rp[1] >= 127 && rp[1] <= 129 && rp[2] >= 254 && rp[3] == 255))
              contract("r10.cpu_to_gl", "Android R10G10B10A2 word not seen with R/B swapped by GL");
          }
          // GL -> CPU
          glClearColor(1.f, 0.5f, 0.f, 1.f);
          glClear(GL_COLOR_BUFFER_BIT);
          glFinish();
          w = (uint32_t*)gesher_egl_mac_buffer_lock(rb, &rstride);
          if (!w) contract("r10.gl_to_cpu", "IOSurface lock failed");
          else {
            uint32_t word = *(volatile uint32_t*)((uint8_t*)w + 1 * rstride + 4);
            gesher_egl_mac_buffer_unlock(rb);
            uint32_t a2 = word >> 30, r = (word >> 20) & 0x3FF, g = (word >> 10) & 0x3FF, b = word & 0x3FF;
            kvf("r10.gl_to_cpu", "word=0x%08X A=%u R=%u G=%u B=%u (expect 0xFFF80000: A=3 R in [1022,1023] G in [511,512] B in [0,1])", word, a2, r, g, b);
            if (word == 0xC00803FFu) contract("r10.gl_to_cpu", "no swap: readback word equals the Android layout");
            else if (!(a2 == 3 && r >= 1022 && g >= 511 && g <= 512 && b <= 1)) contract("r10.gl_to_cpu", "readback word differs from the l10r contract");
          }
        } else {
          kvf("r10.zero_copy", "unavailable (bind rc=%d, framebuffer status 0x%x)", rbrc, rfs);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &rfbo);
        glDeleteTextures(1, &rtex);
        gesher_egl_mac_image_destroy(dpy, ri);
      } else {
        kvf("r10.zero_copy", "unavailable (alloc/image; egl error 0x%x)", e2);
      }
      if (rb) gesher_egl_mac_buffer_free(rb);
    }

    // ---- Fallback controls: RGBA8 uploads fine; BGRA8 and R10G10B10A2 are refused (no swizzle).
    {
      static const struct { const char* key; uint32_t fmt; int expect; } kCtl[] = {
          {"fallback_rgba8", GESHER_AHB_R8G8B8A8_UNORM, 0},
          {"fallback_refusal_bgra8", GESHER_AHB_BGRA8_PRIVATE, GESHER_MAC_ENOTSUP},
          {"fallback_refusal_r10", GESHER_AHB_R10G10B10A2_UNORM, GESHER_MAC_ENOTSUP}};
      for (unsigned i = 0; i < 3; i++) {
        GesherMacBuffer* cb = NULL;
        if (gesher_egl_mac_buffer_alloc(dpy, 16, 8, kCtl[i].fmt, &cb) != 0) { kvf(kCtl[i].key, "unavailable (alloc)"); continue; }
        GLuint ct = 0;
        glGenTextures(1, &ct);
        glBindTexture(GL_TEXTURE_2D, ct);
        int urc = gesher_egl_mac_buffer_upload_to_texture(cb, GL_TEXTURE_2D);
        kvf(kCtl[i].key, "upload rc=%d (expect %d)", urc, kCtl[i].expect);
        if (urc != kCtl[i].expect) contract(kCtl[i].key, "fallback upload result differs from the contract");
        if (kCtl[i].expect == GESHER_MAC_ENOTSUP) {
          // Readback must refuse the same formats (no swizzle / packed-10-bit readback).
          int rrc = gesher_egl_mac_buffer_readback(cb);
          char rk[64];
          snprintf(rk, sizeof rk, "%s_readback", kCtl[i].key);
          kvf(rk, "readback rc=%d (expect %d ENOTSUP)", rrc, GESHER_MAC_ENOTSUP);
          if (rrc != GESHER_MAC_ENOTSUP) contract(rk, "fallback readback did not refuse the format");
        }
        glDeleteTextures(1, &ct);
        gesher_egl_mac_buffer_free(cb);
      }
    }

    // ---- RGBA8: render into the buffer via EGLImage, read it back through the IOSurface.
    GesherMacBuffer* buf = NULL;
    GesherMacImage* image = NULL;
    if (gesher_egl_mac_buffer_alloc(dpy, 16, 8, GESHER_AHB_R8G8B8A8_UNORM, &buf) == 0 &&
        (image = gesher_egl_mac_image_create(dpy, 0x3140, buf, NULL, &e2)) != NULL) {
      size_t stride = 0;
      void* p = gesher_egl_mac_buffer_lock(buf, &stride);
      if (!p) { contract("cpu_producer_lock", "IOSurface lock failed before the CPU write"); }
      else put_rgba(p, stride, 16, 8, 255, 0, 0, 255);  // CPU producer: red
      if (p) gesher_egl_mac_buffer_unlock(buf);
      GLuint tex = 0, fbo = 0;
      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      int brc = gesher_egl_mac_image_bind_texture(image, GL_TEXTURE_2D);
      kvf("bind_texture", "rc=%d", brc);
      glGenFramebuffers(1, &fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, fbo);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
      GLenum fs = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (brc == 0 && fs == GL_FRAMEBUFFER_COMPLETE) {
        uint8_t px[4] = {0};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        kvf("cpu_to_gl_pixel", "%u,%u,%u,%u (expect 255,0,0,255)", px[0], px[1], px[2], px[3]);
        if (px[0] != 255 || px[1] != 0 || px[2] != 0) contract("cpu_to_gl_pixel", "GL did not see the CPU-written IOSurface");

        // Channel-order proof: pure blue through the same chain. A BGRA/RGBA swap would
        // show as px[0]=255,px[2]=0 (red-for-blue); the red pixel alone cannot tell
        // a swap from a correct path only on channel 0 vs 2 if both were symmetric.
        {
          void* bp = gesher_egl_mac_buffer_lock(buf, &stride);
          if (!bp) contract("blue_roundtrip", "IOSurface lock failed before the blue write");
          else {
            put_rgba(bp, stride, 16, 8, 0, 0, 255, 255);
            gesher_egl_mac_buffer_unlock(buf);
            uint8_t bpx[4] = {0};
            glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bpx);
            kvf("blue_roundtrip", "%u,%u,%u,%u (expect 0,0,255,255)", bpx[0], bpx[1], bpx[2], bpx[3]);
            if (bpx[0] != 0 || bpx[1] != 0 || bpx[2] != 255 || bpx[3] != 255) contract("blue_roundtrip", "blue did not round-trip: channel order broken");
          }
        }

        // GL producer: green into the buffer, fence it, wait, read through the IOSurface.
        GesherMacFenceSlot* slot = gesher_egl_mac_fence_slot_create(dpy);
        glClearColor(0.f, 1.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        int fd = slot ? gesher_egl_mac_fence_arm_gl(slot, NULL, NULL, NULL) : GESHER_MAC_ENODEV;
        if (fd < 0) {
          kvf("gl_fence", "unavailable (arm rc=%d: EGL_ANGLE_metal_shared_event_sync)", fd);
          glFinish();
        } else {
          int dup_fd = gesher_egl_mac_fence_dup_fd(fd);
          int w1 = gesher_egl_mac_fence_wait_fd(dup_fd, 5000);
          kvf("gl_fence", "signaled=%d (dup fd %s)", w1, dup_fd >= 0 ? "ok" : "failed");
          if (w1 != 1) contract("gl_fence", "GL fence never signaled within 5 s");
          close(dup_fd);
          close(fd);
        }
        if (slot) { gesher_egl_mac_fence_slot_collect(slot); gesher_egl_mac_fence_slot_destroy(slot); }
        p = gesher_egl_mac_buffer_lock(buf, &stride);
        if (!p) { contract("gl_to_cpu_pixel", "IOSurface lock failed"); p = NULL; }
        // Copy the pixel before unlock: the mapping is invalid afterwards.
        uint8_t qbuf[4] = {0, 0, 0, 0};
        if (p) memcpy(qbuf, (const uint8_t*)p + 1 * stride + 4, 4);
        const uint8_t* q = qbuf;
        kvf("gl_to_cpu_pixel", "%u,%u,%u,%u (expect 0,255,0,255)", q[0], q[1], q[2], q[3]);
        int zc_ok = (q[0] == 0 && q[1] == 255 && q[2] == 0);
        if (p) gesher_egl_mac_buffer_unlock(buf);
        if (!zc_ok) contract("gl_to_cpu_pixel", "render into EGLImage not visible through the IOSurface");

        // Readback parity: the fallback path must see the same bytes.
        uint8_t px2[4] = {0};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
        kvf("neg.readback_parity", "glReadPixels=%u,%u,%u,%u vs IOSurface=%u,%u,%u,%u (fallback count %u)", px2[0], px2[1], px2[2],
            px2[3], q[0], q[1], q[2], q[3], gesher_egl_mac_fallback_count());
        if (px2[0] != q[0] || px2[1] != q[1] || px2[2] != q[2]) contract("neg.readback_parity", "paths disagree");
      } else {
        kvf("render_into_buffer", "unavailable (bind rc=%d, framebuffer status 0x%x)", brc, fs);
      }

      // GL_OES_EGL_image_external gap: shim compiles and samples the frame.
      static const char* kFrag =
          "#version 300 es\n#extension GL_OES_EGL_image_external_essl3 : require\nprecision mediump float;\n"
          "uniform samplerExternalOES u_tex;\nout vec4 c;\nvoid main(){ c = texture(u_tex, vec2(0.5)); }\n";
      static const char* kVert =
          "#version 300 es\nvoid main(){ vec2 p = vec2((gl_VertexID & 1) * 4 - 1, (gl_VertexID >> 1) * 4 - 1);"
          " gl_Position = vec4(p, 0.0, 1.0); }\n";
      int rewrites = 0;
      char* fixed = gesher_egl_mac_rewrite_external_shader(kFrag, &rewrites);
      if (!fixed) { contract("external_sampler", "rewrite returned NULL for a shader that uses samplerExternalOES"); }
      else {
        char log[512] = "";
        GLuint vs = compile(GL_VERTEX_SHADER, kVert, log, sizeof log);
        GLuint fsh = vs ? compile(GL_FRAGMENT_SHADER, fixed, log, sizeof log) : 0;
        if (!fsh) {
          kvf("external_sampler", "unavailable (compile failed: %.120s)", log);
        } else {
          GLuint prog = glCreateProgram();
          glAttachShader(prog, vs);
          glAttachShader(prog, fsh);
          glLinkProgram(prog);
          // Sample the (now green) texture into a second RGBA8 texture.
          GLuint dst = 0, dfbo = 0;
          glGenTextures(1, &dst);
          glBindTexture(GL_TEXTURE_2D, dst);
          glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
          glGenFramebuffers(1, &dfbo);
          glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
          glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
          glViewport(0, 0, 4, 4);
          glActiveTexture(GL_TEXTURE0);
          glBindTexture(GL_TEXTURE_2D, tex);
          glUseProgram(prog);
          glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
          GLuint vao = 0;
          glGenVertexArrays(1, &vao);
          glBindVertexArray(vao);
          glDrawArrays(GL_TRIANGLES, 0, 3);
          uint8_t px[4] = {0};
          glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
          kvf("external_sampler", "rewrites=%d sampled=%u,%u,%u,%u (expect a frame colour, green after the GL clear)", rewrites,
              px[0], px[1], px[2], px[3]);
          if (glGetError() != GL_NO_ERROR) kv("external_sampler.gl_error", "yes");
          glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        free(fixed);
      }
      glDeleteFramebuffers(1, &fbo);
      glDeleteTextures(1, &tex);
      gesher_egl_mac_image_destroy(dpy, image);
    } else {
      kvf("render_into_buffer", "unavailable (buffer or EGLImage, egl error 0x%x)", e2);
    }

    // ---- negative control: pixel-format mismatch between IOSurface and texture view.
    if (buf) {
      int mrc = gesher_egl_mac_image_create_mismatched_for_test(dpy, buf, &e2);
      if (mrc == GESHER_MAC_OK) contract("neg.format_mismatch", "Metal accepted a mismatched pixel format view");
      else kvf("neg.format_mismatch", "refused (rc=%d)", mrc);
      gesher_egl_mac_buffer_free(buf);
    }

    // ---- CPU-signalled fence: timeout then signal, plus an on_signal callback fence.
    GesherMacFenceSlot* slot = gesher_egl_mac_fence_slot_create(dpy);
    if (!slot) {
      kv("fence", "unavailable (no MTLSharedEvent)");
    } else {
      uint64_t v1 = 0;
      int fd = gesher_egl_mac_fence_arm_cpu(slot, NULL, NULL, &v1);
      int w0 = gesher_egl_mac_fence_wait_fd(fd, 150);
      if (w0 != 0) contract("neg.fence_timeout", "fence signaled before anyone signalled it");
      else kv("neg.fence_timeout", "timed out as expected (150 ms)");
      gesher_egl_mac_fence_signal_cpu(slot, v1);
      int w1 = gesher_egl_mac_fence_wait_fd(fd, 3000);
      kvf("fence.cpu_roundtrip", "signaled=%d value=%llu", w1, (unsigned long long)v1);
      if (w1 != 1) contract("fence.cpu_roundtrip", "signal did not reach the fd");
      close(fd);
      gesher_egl_mac_fence_slot_destroy(slot);
    }

    // ---- context handoff and a GL-touching call without a context.
    gesher_egl_mac_context_handoff_release(dpy);
    GesherMacBuffer* hb = NULL;
    if (gesher_egl_mac_buffer_alloc(dpy, 4, 4, GESHER_AHB_R8G8B8A8_UNORM, &hb) == 0) {
      int arc = gesher_egl_mac_buffer_readback(hb);
      kvf("neg.no_context", "fallback without a current context rc=%d (expect %d EACCES)", arc, GESHER_MAC_EACCES);
      if (arc != GESHER_MAC_EACCES) contract("neg.no_context", "fallback ran off the context thread");
      gesher_egl_mac_buffer_free(hb);
    }
    kv("frame_pacing", "not in this probe: CVDisplayLink -> AChoreographer with 60 Hz kqueue fallback belongs to the composer");

    eglDestroySurface(dpy, pbuf);
    eglDestroyContext(dpy, ctx);
    gesher_egl_mac_release_display(dpy);
    kv("status", g_fail ? "contract failure" : "ok");
  }
  return g_fail;
}
