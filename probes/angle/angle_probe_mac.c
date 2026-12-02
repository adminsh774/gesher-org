// ANGLE on macOS: an EGL display on Metal, a pbuffer surface, an OpenGL ES 3.0
// context, and a dump of what it reports, as stable key=value lines (one per
// line, "angle.<group>.<name>=<value>", no spaces around "="):
//
//   angle.egl.version=1.5 ...        angle.gl.version=OpenGL ES 3.0 (ANGLE ...)
//   angle.gl.renderer=ANGLE (Apple, ANGLE Metal Renderer: Apple M1, ...)
//   angle.gl.extensions=GL_... GL_...          (space separated, sorted as reported)
//   angle.limit.max_texture_size=16384
//   angle.format.rgba16f.texture=1  angle.format.rgba16f.render=1 ...
//
// This is a separate file from angle_probe.c on purpose: angle_probe.c is the
// Windows check (D3D11 display attributes, WARP, pixel checks that fail the
// run); this one selects the Metal backend, has no Windows dependence, and its
// job is to RECORD capabilities for the Phase 3 EGL adapter design, not to
// pass or fail rendering. The shared EGL/GLES calls are plain C ABI.
//
// Exit status: 0 when an ES 3.0+ context on Metal was made current and the
// table was printed; 2 when there is no Metal display or no ES 3 context (the
// hosted-runner case: a paravirtual GPU), after printing angle.status=... and
// whatever was learned (EGL version, extensions) so CI can record it. Any
// other failure is 1.
//
//   angle_probe_mac [--es3-required]    --es3-required: exit 2 stays an error
//                                       (the default CI mode treats it as data)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#ifndef EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif

static void kv(const char *key, const char *value) {
  printf("%s=%s\n", key, value ? value : "(null)");
}

static void kv_int(const char *key, long long value) { printf("%s=%lld\n", key, value); }

static void limit(const char *name, GLenum pname) {
  GLint v = 0;
  glGetIntegerv(pname, &v);
  char key[96];
  snprintf(key, sizeof key, "angle.limit.%s", name);
  if (glGetError() != GL_NO_ERROR) {
    kv(key, "error");
    return;
  }
  kv_int(key, v);
}

// A format row: does glTexStorage2D accept it as a texture, and does a
// framebuffer with it as the attachment come out complete (color or depth)?
// 1 yes, 0 no. "texture" is storage creation only; sampling and filtering are
// not exercised here (this is a capability record, not a conformance test).
typedef struct {
  const char *name;
  GLenum internal_format;
  enum { COLOR, DEPTH, DEPTH_STENCIL, NONE } attach;
} Format;

static int try_texture(GLenum internal_format) {
  while (glGetError() != GL_NO_ERROR) {}
  GLuint tex;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, 16, 16);
  int ok = glGetError() == GL_NO_ERROR;
  glBindTexture(GL_TEXTURE_2D, 0);
  glDeleteTextures(1, &tex);
  return ok;
}

static int try_render(const Format *f) {
  if (f->attach == NONE) return 0;
  while (glGetError() != GL_NO_ERROR) {}
  GLuint fbo, rb;
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glGenRenderbuffers(1, &rb);
  glBindRenderbuffer(GL_RENDERBUFFER, rb);
  glRenderbufferStorage(GL_RENDERBUFFER, f->internal_format, 16, 16);
  int ok = glGetError() == GL_NO_ERROR;
  if (ok) {
    GLenum point = f->attach == COLOR           ? GL_COLOR_ATTACHMENT0
                   : f->attach == DEPTH         ? GL_DEPTH_ATTACHMENT
                                                : GL_DEPTH_STENCIL_ATTACHMENT;
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, point, GL_RENDERBUFFER, rb);
    if (f->attach != COLOR) {
      // A depth-only framebuffer needs no color attachment in ES 3.0.
      GLenum none = GL_NONE;
      glDrawBuffers(1, &none);
      glReadBuffer(GL_NONE);
    }
    ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDeleteFramebuffers(1, &fbo);
  glDeleteRenderbuffers(1, &rb);
  return ok;
}

static void format_row(const Format *f) {
  char key[96];
  snprintf(key, sizeof key, "angle.format.%s.texture", f->name);
  kv_int(key, try_texture(f->internal_format));
  snprintf(key, sizeof key, "angle.format.%s.render", f->name);
  kv_int(key, try_render(f));
}

// ES 3.0 required sized formats (spec table 3.2..3.4) and the compressed ones.
static const Format kFormats[] = {
    {"rgba8", GL_RGBA8, COLOR},
    {"rgba16f", GL_RGBA16F, COLOR},
    {"rgba32f", GL_RGBA32F, COLOR},
    {"rg16f", GL_RG16F, COLOR},
    {"r16f", GL_R16F, COLOR},
    {"r32f", GL_R32F, COLOR},
    {"r11f_g11f_b10f", GL_R11F_G11F_B10F, COLOR},
    {"rgb10_a2", GL_RGB10_A2, COLOR},
    {"srgb8_alpha8", GL_SRGB8_ALPHA8, COLOR},
    {"depth_component16", GL_DEPTH_COMPONENT16, DEPTH},
    {"depth_component24", GL_DEPTH_COMPONENT24, DEPTH},
    {"depth_component32f", GL_DEPTH_COMPONENT32F, DEPTH},
    {"depth24_stencil8", GL_DEPTH24_STENCIL8, DEPTH_STENCIL},
    {"depth32f_stencil8", GL_DEPTH32F_STENCIL8, DEPTH_STENCIL},
    // ETC2/EAC: required by ES 3.0 (storage creation must succeed).
    {"etc2_rgb8", GL_COMPRESSED_RGB8_ETC2, NONE},
    {"etc2_srgb8", GL_COMPRESSED_SRGB8_ETC2, NONE},
    {"etc2_rgb8_punchthrough_a1", GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2, NONE},
    {"etc2_rgba8_eac", GL_COMPRESSED_RGBA8_ETC2_EAC, NONE},
    {"eac_r11", GL_COMPRESSED_R11_EAC, NONE},
    {"eac_rg11", GL_COMPRESSED_RG11_EAC, NONE},
    // ASTC LDR (GL_KHR_texture_compression_astc_ldr): extension, not core ES 3.0.
    {"astc_4x4", GL_COMPRESSED_RGBA_ASTC_4x4_KHR, NONE},
    {"astc_6x6", GL_COMPRESSED_RGBA_ASTC_6x6_KHR, NONE},
    {"astc_8x8", GL_COMPRESSED_RGBA_ASTC_8x8_KHR, NONE},
    {"astc_12x12", GL_COMPRESSED_RGBA_ASTC_12x12_KHR, NONE},
};

static void dump_extension_list(const char *key, const char *list) {
  printf("%s=%s\n", key, list ? list : "");
}

static int finish(int code, int es3_required) {
  if (code == 2 && !es3_required) {
    // Recorded as data: the job must not fail on a runner without a usable GPU.
    return 0;
  }
  return code;
}

int main(int argc, char **argv) {
  int es3_required = argc > 1 && strcmp(argv[1], "--es3-required") == 0;
  setvbuf(stdout, NULL, _IONBF, 0);
  kv("angle.probe", "angle_probe_mac 1");

  PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
      (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
  if (!get_platform_display) {
    kv("angle.status", "no eglGetPlatformDisplayEXT");
    return 1;
  }
  const EGLint display_attribs[] = {
      EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE,
      EGL_NONE,
  };
  EGLDisplay dpy =
      get_platform_display(EGL_PLATFORM_ANGLE_ANGLE, (void *)EGL_DEFAULT_DISPLAY, display_attribs);
  if (dpy == EGL_NO_DISPLAY) {
    kv("angle.status", "no Metal display");
    kv_int("angle.egl.error", eglGetError());
    return finish(2, es3_required);
  }
  EGLint major = 0, minor = 0;
  if (!eglInitialize(dpy, &major, &minor)) {
    kv("angle.status", "eglInitialize failed");
    kv_int("angle.egl.error", eglGetError());
    return finish(2, es3_required);
  }
  char version[32];
  snprintf(version, sizeof version, "%d.%d", major, minor);
  kv("angle.egl.version", version);
  kv("angle.egl.version_string", eglQueryString(dpy, EGL_VERSION));
  kv("angle.egl.vendor", eglQueryString(dpy, EGL_VENDOR));
  dump_extension_list("angle.egl.extensions", eglQueryString(dpy, EGL_EXTENSIONS));
  dump_extension_list("angle.egl.client_extensions", eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS));

  const EGLint config_attribs[] = {
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_NONE,
  };
  EGLConfig config;
  EGLint n = 0;
  if (!eglChooseConfig(dpy, config_attribs, &config, 1, &n) || n < 1) {
    kv("angle.status", "no ES 3 pbuffer config");
    kv_int("angle.egl.error", eglGetError());
    return finish(2, es3_required);
  }
  const EGLint surface_attribs[] = {EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE};
  EGLSurface surface = eglCreatePbufferSurface(dpy, config, surface_attribs);
  if (surface == EGL_NO_SURFACE) {
    kv("angle.status", "eglCreatePbufferSurface failed");
    kv_int("angle.egl.error", eglGetError());
    return 1;
  }
  eglBindAPI(EGL_OPENGL_ES_API);
  const EGLint context_attribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attribs);
  if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, surface, surface, ctx)) {
    kv("angle.status", "no ES 3.0 context");
    kv_int("angle.egl.error", eglGetError());
    return finish(2, es3_required);
  }

  kv("angle.gl.vendor", (const char *)glGetString(GL_VENDOR));
  kv("angle.gl.renderer", (const char *)glGetString(GL_RENDERER));
  const char *gl_version = (const char *)glGetString(GL_VERSION);
  kv("angle.gl.version", gl_version);
  kv("angle.gl.glsl", (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));
  dump_extension_list("angle.gl.extensions", (const char *)glGetString(GL_EXTENSIONS));
  GLint gl_major = 0, gl_minor = 0;
  glGetIntegerv(GL_MAJOR_VERSION, &gl_major);
  glGetIntegerv(GL_MINOR_VERSION, &gl_minor);
  kv_int("angle.gl.major", gl_major);
  kv_int("angle.gl.minor", gl_minor);

  limit("max_texture_size", GL_MAX_TEXTURE_SIZE);
  limit("max_3d_texture_size", GL_MAX_3D_TEXTURE_SIZE);
  limit("max_array_texture_layers", GL_MAX_ARRAY_TEXTURE_LAYERS);
  limit("max_cube_map_texture_size", GL_MAX_CUBE_MAP_TEXTURE_SIZE);
  limit("max_renderbuffer_size", GL_MAX_RENDERBUFFER_SIZE);
  limit("max_draw_buffers", GL_MAX_DRAW_BUFFERS);
  limit("max_color_attachments", GL_MAX_COLOR_ATTACHMENTS);
  limit("max_samples", GL_MAX_SAMPLES);
  limit("max_vertex_attribs", GL_MAX_VERTEX_ATTRIBS);
  limit("max_vertex_uniform_vectors", GL_MAX_VERTEX_UNIFORM_VECTORS);
  limit("max_fragment_uniform_vectors", GL_MAX_FRAGMENT_UNIFORM_VECTORS);
  limit("max_varying_vectors", GL_MAX_VARYING_VECTORS);
  limit("max_vertex_texture_image_units", GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS);
  limit("max_texture_image_units", GL_MAX_TEXTURE_IMAGE_UNITS);
  limit("max_uniform_buffer_bindings", GL_MAX_UNIFORM_BUFFER_BINDINGS);
  limit("max_transform_feedback_separate_attribs", GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS);
  limit("num_program_binary_formats", GL_NUM_PROGRAM_BINARY_FORMATS);

  for (size_t i = 0; i < sizeof kFormats / sizeof kFormats[0]; i++) format_row(&kFormats[i]);

  int es3 = gl_version && strncmp(gl_version, "OpenGL ES 3.", 12) == 0 && gl_major >= 3;
  kv("angle.status", es3 ? "ok" : "context is not ES 3");

  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, ctx);
  eglDestroySurface(dpy, surface);
  eglTerminate(dpy);
  return es3 ? 0 : finish(2, es3_required);
}
