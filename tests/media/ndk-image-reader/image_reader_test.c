// Copyright 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

#ifndef IMAGE_READER_COMPONENT
#include <android/data_space.h>
#endif
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <android/rect.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <media/NdkImageReader.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef IMAGE_READER_COMPONENT
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#endif

#ifndef IMAGE_READER_STANDALONE
#include <jni.h>
#endif

enum { kWidth = 6, kHeight = 4 };
static int checks;
#define CHECK(expr) do { \
    ++checks; \
    if (!(expr)) { \
        fprintf(stderr, "NDK image reader check failed at line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

static uint32_t pixel(uint32_t color, int x, int y) {
    return color | (uint32_t)x | ((uint32_t)y << 8);
}

static uint32_t read_pixel(const uint8_t* pixels, int row_stride, int x, int y) {
    uint32_t result;
    memcpy(&result, pixels + y * row_stride + x * 4, sizeof(result));
    return result;
}

static void expect_buffer_lock_regions(AHardwareBuffer* buffer, int stride, uint32_t color) {
    const uint64_t usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    const ARect inner = {1, 1, kWidth - 1, kHeight - 1};
    const ARect outside[] = {{-1, 0, 2, 2}, {1, 1, kWidth + 1, kHeight}};
    const ARect empty[] = {{1, 1, 1, 2}, {2, 2, 1, 1}};
    // An unsignaled descriptor stays with the caller for a region outside the
    // buffer: GraphicBuffer::lockAsync refuses it before the mapper.
    int pending[2];
    CHECK(pipe(pending) == 0);
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); ++i) {
        void* data = NULL;
        AHardwareBuffer_Planes planes = {0};
        int32_t pixel_stride = -1, row_stride = -1;
        CHECK(AHardwareBuffer_lock(buffer, usage, pending[0], &outside[i], &data) == -EINVAL);
        CHECK(AHardwareBuffer_lockPlanes(buffer, usage, pending[0], &outside[i], &planes) == -EINVAL);
        CHECK(AHardwareBuffer_lockAndGetInfo(buffer, usage, pending[0], &outside[i], &data,
                                            &pixel_stride, &row_stride) == -EINVAL);
        CHECK(fcntl(pending[0], F_GETFD) >= 0);
    }
    CHECK(close(pending[0]) == 0);
    CHECK(close(pending[1]) == 0);
    // An empty region reaches the mapper, which takes ownership of the fence
    // (GraphicBufferMapper::lockAsync) and fails without waiting for it.
    for (size_t i = 0; i < sizeof(empty) / sizeof(empty[0]); ++i) {
        void* data = NULL;
        AHardwareBuffer_Planes planes = {0};
        int32_t pixel_stride = -1, row_stride = -1;
        int fences[3][2];
        for (int f = 0; f < 3; ++f) CHECK(pipe(fences[f]) == 0);
        CHECK(AHardwareBuffer_lock(buffer, usage, fences[0][0], &empty[i], &data) != 0);
        CHECK(AHardwareBuffer_lockPlanes(buffer, usage, fences[1][0], &empty[i], &planes) != 0);
        CHECK(AHardwareBuffer_lockAndGetInfo(buffer, usage, fences[2][0], &empty[i], &data,
                                            &pixel_stride, &row_stride) != 0);
        for (int f = 0; f < 3; ++f) {
            CHECK(fcntl(fences[f][0], F_GETFD) == -1 && errno == EBADF);
            CHECK(close(fences[f][1]) == 0);
        }
    }
    void* data = NULL;
    int32_t pixel_stride = -1, row_stride = -1;
    CHECK(AHardwareBuffer_lockAndGetInfo(buffer, usage, -1, &inner, &data,
                                        &pixel_stride, &row_stride) == 0);
    CHECK(data != NULL && pixel_stride == 4 && row_stride == stride);
    CHECK(read_pixel(data, row_stride, 1, 1) == pixel(color, 1, 1));
    CHECK(AHardwareBuffer_unlock(buffer, NULL) == 0);
    AHardwareBuffer_Planes planes = {0};
    CHECK(AHardwareBuffer_lockPlanes(buffer, usage, -1, &inner, &planes) == 0);
    CHECK(planes.planeCount == 1 && planes.planes[0].data != NULL);
    CHECK(planes.planes[0].pixelStride == 4 && planes.planes[0].rowStride == (uint32_t)stride);
    CHECK(read_pixel(planes.planes[0].data, stride, 1, 1) == pixel(color, 1, 1));
    CHECK(AHardwareBuffer_unlock(buffer, NULL) == 0);
}

static void post_size(ANativeWindow* window, uint32_t color, int width, int height) {
    ANativeWindow_Buffer buffer = {0};
    CHECK(ANativeWindow_lock(window, &buffer, NULL) == 0);
    CHECK(buffer.width == width && buffer.height == height);
    CHECK(buffer.stride >= width && buffer.format == AIMAGE_FORMAT_RGBA_8888);
    CHECK(buffer.bits != NULL);
    for (int y = 0; y < buffer.height; ++y) {
        uint32_t* row = (uint32_t*)buffer.bits + y * buffer.stride;
        for (int x = 0; x < buffer.width; ++x) {
            row[x] = pixel(color, x, y);
        }
    }
    CHECK(ANativeWindow_unlockAndPost(window) == 0);
}

static void post(ANativeWindow* window, uint32_t color) {
    post_size(window, color, kWidth, kHeight);
}

static void wait_for_pixels(int fence) {
    CHECK(fence >= -1);
    if (fence >= 0) {
        struct pollfd poll_fd = {fence, POLLIN, 0};
        CHECK(poll(&poll_fd, 1, 5000) == 1 && (poll_fd.revents & POLLIN) != 0);
        CHECK(close(fence) == 0);
    }
}

static void expect_image(AImage* image, uint32_t color) {
    int32_t value = 0;
    int32_t row_stride = 0;
    int64_t timestamp = 0;
    uint8_t* data = NULL;
    int length = 0;
    AImageCropRect crop = {0};

    CHECK(image != NULL);
    CHECK(AImage_getWidth(image, &value) == AMEDIA_OK && value == kWidth);
    CHECK(AImage_getHeight(image, &value) == AMEDIA_OK && value == kHeight);
    CHECK(AImage_getFormat(image, &value) == AMEDIA_OK && value == AIMAGE_FORMAT_RGBA_8888);
    CHECK(AImage_getCropRect(image, &crop) == AMEDIA_OK);
    CHECK(crop.left == 0 && crop.top == 0 && crop.right == kWidth && crop.bottom == kHeight);
    CHECK(AImage_getTimestamp(image, &timestamp) == AMEDIA_OK && timestamp > 0);
    CHECK(AImage_getNumberOfPlanes(image, &value) == AMEDIA_OK && value == 1);
    CHECK(AImage_getPlanePixelStride(image, 0, &value) == AMEDIA_OK && value == 4);
    CHECK(AImage_getPlaneRowStride(image, 0, &row_stride) == AMEDIA_OK && row_stride >= kWidth * 4);
    CHECK(AImage_getPlaneData(image, 1, &data, &length) == AMEDIA_ERROR_INVALID_PARAMETER);
    CHECK(AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK);
    CHECK(data != NULL && length >= (kHeight - 1) * row_stride + kWidth * 4);
    uint32_t actual = read_pixel(data, row_stride, 0, 0);
    if (actual != pixel(color, 0, 0)) {
        fprintf(stderr, "RGBA first pixel: expected %08x, got %08x (stride %d, length %d)\n",
                pixel(color, 0, 0), actual, row_stride, length);
    }
    CHECK(actual == pixel(color, 0, 0));
    CHECK(read_pixel(data, row_stride, kWidth - 1, kHeight - 1) ==
          pixel(color, kWidth - 1, kHeight - 1));
}

struct CallbackTest {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    pthread_t caller;
    AImage* image;
    int status;
    int called;
    int same_thread;
};

static void on_image(void* opaque, AImageReader* reader) {
    struct CallbackTest* callback = opaque;
    AImage* image = NULL;
    const int status = AImageReader_acquireNextImage(reader, &image);
    pthread_mutex_lock(&callback->mutex);
    callback->image = image;
    callback->status = status;
    callback->same_thread = pthread_equal(callback->caller, pthread_self());
    callback->called = 1;
    pthread_cond_signal(&callback->changed);
    pthread_mutex_unlock(&callback->mutex);
}

static void expect_listener(void) {
    AImageReader* reader = NULL;
    ANativeWindow* window = NULL;
    const uint32_t color = 0xffb60000u;
    struct CallbackTest callback = {
        .mutex = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
        .caller = pthread_self(),
    };
    AImageReader_ImageListener listener = {&callback, on_image};

    CHECK(AImageReader_newWithUsage(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888,
                                   AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, 2, &reader) == AMEDIA_OK);
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    CHECK(AImageReader_setImageListener(reader, &listener) == AMEDIA_OK);
    post(window, color);

    struct timespec limit;
    CHECK(clock_gettime(CLOCK_REALTIME, &limit) == 0);
    limit.tv_sec += 5;
    CHECK(pthread_mutex_lock(&callback.mutex) == 0);
    while (!callback.called) {
        CHECK(pthread_cond_timedwait(&callback.changed, &callback.mutex, &limit) == 0);
    }
    CHECK(callback.status == AMEDIA_OK && !callback.same_thread);
    CHECK(pthread_mutex_unlock(&callback.mutex) == 0);
    expect_image(callback.image, color);
    AHardwareBuffer* storage = NULL;
    CHECK(AImage_getHardwareBuffer(callback.image, &storage) == AMEDIA_OK && storage != NULL);
    AHardwareBuffer_Desc desc = {0};
    AHardwareBuffer_describe(storage, &desc);
    const uint64_t read_usage = desc.usage & AHARDWAREBUFFER_USAGE_CPU_READ_MASK;
#ifdef IMAGE_READER_COMPONENT
    CHECK(read_usage == AHARDWAREBUFFER_USAGE_CPU_READ_RARELY);
#else
    // The producer can add usage, which may promote Android's gralloc allocation.
    CHECK(read_usage == AHARDWAREBUFFER_USAGE_CPU_READ_RARELY ||
          read_usage == AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN);
#endif
    AImage_delete(callback.image);
    CHECK(AImageReader_setImageListener(reader, NULL) == AMEDIA_OK);
    AImageReader_delete(reader);
    CHECK(pthread_cond_destroy(&callback.changed) == 0);
    CHECK(pthread_mutex_destroy(&callback.mutex) == 0);
}

struct RemovalTest {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    pthread_t caller;
    AHardwareBuffer* expected;
    AHardwareBuffer* buffer;
    AImageReader* reader;
    int same_thread;
};

static void on_buffer_removed(void* opaque, AImageReader* reader, AHardwareBuffer* buffer) {
    struct RemovalTest* callback = opaque;
    pthread_mutex_lock(&callback->mutex);
    if (buffer == callback->expected && callback->buffer == NULL) {
        AHardwareBuffer_acquire(buffer);
        callback->buffer = buffer;
        callback->reader = reader;
        callback->same_thread = pthread_equal(callback->caller, pthread_self());
        pthread_cond_signal(&callback->changed);
    }
    pthread_mutex_unlock(&callback->mutex);
}

static void expect_removed_buffer(void) {
    AImageReader* reader = NULL;
    ANativeWindow* window = NULL;
    struct RemovalTest callback = {
        .mutex = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER,
        .caller = pthread_self(),
    };
    AImageReader_BufferRemovedListener listener = {&callback, on_buffer_removed};
    CHECK(AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888, 1, &reader) == AMEDIA_OK);
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    CHECK(AImageReader_setBufferRemovedListener(reader, &listener) == AMEDIA_OK);

    const uint32_t color = 0xff3e0000u;
    post(window, color);
    AImage* image = NULL;
    CHECK(AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK);
    AHardwareBuffer* borrowed = NULL;
    CHECK(AImage_getHardwareBuffer(image, &borrowed) == AMEDIA_OK && borrowed != NULL);
    AHardwareBuffer_acquire(borrowed);
    CHECK(pthread_mutex_lock(&callback.mutex) == 0);
    callback.expected = borrowed;
    CHECK(pthread_mutex_unlock(&callback.mutex) == 0);
    AImage_delete(image);

    // Android can keep the released buffer in a free slot. Changing producer
    // geometry forces the slot's old allocation to be removed when reused.
    for (int width = kWidth + 2; width <= kWidth + 10; width += 2) {
        CHECK(ANativeWindow_setBuffersGeometry(window, width, kHeight,
                                               AIMAGE_FORMAT_RGBA_8888) == 0);
        post_size(window, color, width, kHeight);
        CHECK(AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK);
        AImage_delete(image);
    }

    struct timespec limit;
    CHECK(clock_gettime(CLOCK_REALTIME, &limit) == 0);
    limit.tv_sec += 5;
    CHECK(pthread_mutex_lock(&callback.mutex) == 0);
    while (callback.buffer == NULL) {
        CHECK(pthread_cond_timedwait(&callback.changed, &callback.mutex, &limit) == 0);
    }
    CHECK(callback.reader == reader && callback.buffer == borrowed && !callback.same_thread);
    CHECK(pthread_mutex_unlock(&callback.mutex) == 0);
    CHECK(AImageReader_setBufferRemovedListener(reader, NULL) == AMEDIA_OK);
    AImageReader_delete(reader);
    AHardwareBuffer_release(borrowed);

    AHardwareBuffer_Desc desc = {0};
    AHardwareBuffer_describe(callback.buffer, &desc);
    CHECK(desc.width == kWidth && desc.height == kHeight);
    void* pixels = NULL;
    CHECK(AHardwareBuffer_lock(callback.buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                               -1, NULL, &pixels) == 0);
    CHECK(read_pixel(pixels, (int)desc.stride * 4, kWidth - 1, kHeight - 1) ==
          pixel(color, kWidth - 1, kHeight - 1));
    CHECK(AHardwareBuffer_unlock(callback.buffer, NULL) == 0);
    AHardwareBuffer_release(callback.buffer);
    CHECK(pthread_cond_destroy(&callback.changed) == 0);
    CHECK(pthread_mutex_destroy(&callback.mutex) == 0);
}

#if defined(IMAGE_READER_STANDALONE) && !defined(IMAGE_READER_COMPONENT)
static int make_release_fence(void) {
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) {
        puts("NDK image reader: EGL display unavailable for release-fence check");
        return -1;
    }
    const char* extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (extensions == NULL || strstr(extensions, "EGL_ANDROID_native_fence_sync") == NULL) {
        CHECK(eglTerminate(display));
        puts("NDK image reader: EGL native release fence unavailable");
        return -1;
    }
    PFNEGLCREATESYNCKHRPROC create_sync =
        (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    PFNEGLDESTROYSYNCKHRPROC destroy_sync =
        (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    CHECK(create_sync != NULL && dup_fence != NULL && destroy_sync != NULL);

    const EGLint config_attributes[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE,
    };
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLint surface_attributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLConfig config;
    EGLint count = 0;
    CHECK(eglChooseConfig(display, config_attributes, &config, 1, &count) && count == 1);
    EGLSurface surface = eglCreatePbufferSurface(display, config, surface_attributes);
    CHECK(surface != EGL_NO_SURFACE);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    CHECK(context != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(display, surface, surface, context));
    glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    EGLSyncKHR sync = create_sync(display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    CHECK(sync != EGL_NO_SYNC_KHR);
    glFlush();
    const int fence = dup_fence(display, sync);
    CHECK(fence >= 0);
    CHECK(destroy_sync(display, sync));
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    CHECK(eglDestroySurface(display, surface));
    CHECK(eglTerminate(display));
    return fence;
}
#endif

#ifndef IMAGE_READER_COMPONENT
static int run_dataspace_test(void) {
    checks = 0;
    void* library = dlopen("libmediandk.so", RTLD_NOW | RTLD_LOCAL);
    CHECK(library != NULL);
    // Keep the fixture linkable for NDK 29 while testing this API 34 export.
    media_status_t (*get_dataspace)(const AImage*, int32_t*) =
        dlsym(library, "AImage_getDataSpace");
    CHECK(get_dataspace != NULL);

    AImageReader* reader = NULL;
    CHECK(AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888, 2, &reader) == AMEDIA_OK);
    ANativeWindow* window = NULL;
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);

    // A native CPU producer connects on its first lock. Finish that
    // connection before setting producer tags for the measured frames.
    post(window, 0xff000000);
    AImage* initial = NULL;
    CHECK(AImageReader_acquireNextImage(reader, &initial) == AMEDIA_OK);
    AImage_delete(initial);

    AImage* first = NULL;
    AImage* second = NULL;
    CHECK(ANativeWindow_setBuffersDataSpace(window, ADATASPACE_DISPLAY_P3) == 0);
    post(window, 0xff0000aa);
    CHECK(AImageReader_acquireNextImage(reader, &first) == AMEDIA_OK);
    CHECK(ANativeWindow_setBuffersDataSpace(window, ADATASPACE_SRGB_LINEAR) == 0);
    post(window, 0xffaa0000);
    CHECK(AImageReader_acquireNextImage(reader, &second) == AMEDIA_OK);

    int32_t actual = -1;
    CHECK(get_dataspace(first, &actual) == AMEDIA_OK);
    if (actual != ADATASPACE_DISPLAY_P3) fprintf(stderr, "First dataspace: %#x\n", actual);
    CHECK(actual == ADATASPACE_DISPLAY_P3);
    CHECK(get_dataspace(second, &actual) == AMEDIA_OK);
    if (actual != ADATASPACE_SRGB_LINEAR) fprintf(stderr, "Second dataspace: %#x\n", actual);
    CHECK(actual == ADATASPACE_SRGB_LINEAR);
    CHECK(get_dataspace(NULL, &actual) == AMEDIA_ERROR_INVALID_PARAMETER);
    CHECK(get_dataspace(second, NULL) == AMEDIA_ERROR_INVALID_PARAMETER);

    AImageReader_delete(reader);
    actual = ADATASPACE_SRGB_LINEAR;
    CHECK(get_dataspace(second, &actual) == AMEDIA_ERROR_INVALID_OBJECT && actual == -1);
    AImage_delete(second);
    AImage_delete(first);
    CHECK(dlclose(library) == 0);
    printf("NDK image reader dataspace: %d checks and retained producer tags passed\n", checks);
    return 0;
}

static GLuint compile_shader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    CHECK(compiled == GL_TRUE);
    return shader;
}

static GLuint private_sample_program(void) {
    GLuint vertex = compile_shader(GL_VERTEX_SHADER,
        "attribute vec2 pos; void main() { gl_Position = vec4(pos, 0.0, 1.0); }");
    GLuint fragment = compile_shader(GL_FRAGMENT_SHADER,
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float; uniform samplerExternalOES source;"
        "void main() { gl_FragColor = texture2D(source, vec2(0.5)); }");
    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "pos");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    CHECK(linked == GL_TRUE);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return program;
}

static void check_private_pixels(GLuint program, int red) {
    const GLfloat vertices[] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
    glUseProgram(program);
    glUniform1i(glGetUniformLocation(program, "source"), 0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(0);
    glClearColor(0.0f, 1.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    uint8_t pixel[4] = {};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(glGetError() == GL_NO_ERROR);
    if ((red && (pixel[0] < 250 || pixel[2] > 5)) ||
        (!red && (pixel[0] > 5 || pixel[2] < 250)) || pixel[1] > 5 || pixel[3] < 250) {
        fprintf(stderr, "NDK PRIVATE ImageReader: wanted %s, got RGBA %u %u %u %u\n",
                red ? "red" : "blue", pixel[0], pixel[1], pixel[2], pixel[3]);
        exit(1);
    }
}

static int run_private_test(void) {
    checks = 0;
    AImageReader* reader = NULL;
    const uint64_t gpu_usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    CHECK(AImageReader_newWithUsage(kWidth, kHeight, AIMAGE_FORMAT_PRIVATE,
              gpu_usage, 2, &reader) == AMEDIA_OK);
    ANativeWindow* window = NULL;
    int32_t format = 0;
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    CHECK(AImageReader_getFormat(reader, &format) == AMEDIA_OK && format == AIMAGE_FORMAT_PRIVATE);

    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(display != EGL_NO_DISPLAY && eglInitialize(display, NULL, NULL));
    const EGLint config_attributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig config;
    EGLint count = 0;
    CHECK(eglChooseConfig(display, config_attributes, &config, 1, &count) && count == 1);
    EGLSurface surface = eglCreateWindowSurface(display, config, window, NULL);
    CHECK(surface != EGL_NO_SURFACE);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    CHECK(context != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(display, surface, surface, context));

    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC native_buffer =
        (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    PFNEGLCREATEIMAGEKHRPROC create_image =
        (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy_image =
        (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    CHECK(native_buffer != NULL && create_image != NULL && destroy_image != NULL && bind_image != NULL);
    GLuint program = private_sample_program();
    GLuint textures[2] = {};
    EGLImageKHR egl_images[2] = {};
    AImage* images[2] = {};
    glGenTextures(2, textures);
    for (int i = 0; i < 2; ++i) {
        glClearColor(i == 0, 0.0f, i == 1, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        CHECK(eglSwapBuffers(display, surface));
        int fence = -2;
        CHECK(AImageReader_acquireNextImageAsync(reader, &images[i], &fence) == AMEDIA_OK);
        wait_for_pixels(fence);
        int32_t value = -1;
        uint8_t* data = NULL;
        int length = 0;
        CHECK(AImage_getFormat(images[i], &value) == AMEDIA_OK && value == AIMAGE_FORMAT_PRIVATE);
        CHECK(AImage_getWidth(images[i], &value) == AMEDIA_OK && value == kWidth);
        CHECK(AImage_getHeight(images[i], &value) == AMEDIA_OK && value == kHeight);
        CHECK(AImage_getNumberOfPlanes(images[i], &value) == AMEDIA_OK && value == 0);
        CHECK(AImage_getPlaneData(images[i], 0, &data, &length) == AMEDIA_IMGREADER_CANNOT_LOCK_IMAGE);
        CHECK(AImage_getPlaneRowStride(images[i], 0, &value) == AMEDIA_IMGREADER_CANNOT_LOCK_IMAGE);
        CHECK(AImage_getPlanePixelStride(images[i], 0, &value) == AMEDIA_IMGREADER_CANNOT_LOCK_IMAGE);
        AHardwareBuffer* buffer = NULL;
        CHECK(AImage_getHardwareBuffer(images[i], &buffer) == AMEDIA_OK && buffer != NULL);
        AHardwareBuffer_Desc desc = {};
        AHardwareBuffer_describe(buffer, &desc);
        CHECK((desc.usage & gpu_usage) != 0);
        void* mapped = NULL;
        CHECK(AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
                                   -1, NULL, &mapped) != 0);
        EGLClientBuffer client = native_buffer(buffer);
        CHECK(client != NULL);
        const EGLint image_attributes[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        egl_images[i] = create_image(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                     client, image_attributes);
        CHECK(egl_images[i] != EGL_NO_IMAGE_KHR);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, textures[i]);
        bind_image(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)egl_images[i]);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        check_private_pixels(program, i == 0);
    }
    // The reader still owns the first image. The following frame did not overwrite it.
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, textures[0]);
    check_private_pixels(program, 1);
    glDeleteTextures(2, textures);
    glDeleteProgram(program);
    for (int i = 0; i < 2; ++i) {
        CHECK(destroy_image(display, egl_images[i]));
        AImage_delete(images[i]);
    }
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    CHECK(eglDestroySurface(display, surface));
    CHECK(eglTerminate(display));
    AImageReader_delete(reader);
    printf("NDK PRIVATE image reader: %d checks and red/blue/retained GPU pixels passed\n", checks);
    return 0;
}
#endif

struct RemovalCount {
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int calls;
    int blocked;  // while set, a removal callback waits (a stalled consumer)
};

static void count_removed(void* opaque, AImageReader* reader, AHardwareBuffer* buffer) {
    (void)reader;
    (void)buffer;
    struct RemovalCount* count = opaque;
    pthread_mutex_lock(&count->mutex);
    ++count->calls;
    while (count->blocked) pthread_cond_wait(&count->changed, &count->mutex);
    pthread_mutex_unlock(&count->mutex);
}

// Android reuses a released BufferQueue slot for a later frame of the same
// geometry; the buffer is not removed, so per-buffer EGLImages stay valid.
static void expect_pooled_buffer(void) {
    AImageReader* reader = NULL;
    ANativeWindow* window = NULL;
    struct RemovalCount count = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0};
    AImageReader_BufferRemovedListener listener = {&count, count_removed};
    CHECK(AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888, 2, &reader) == AMEDIA_OK);
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    CHECK(AImageReader_setBufferRemovedListener(reader, &listener) == AMEDIA_OK);
    AHardwareBuffer* previous = NULL;
    int reused = 0;
    for (uint32_t frame = 0; frame < 4; ++frame) {
        const uint32_t color = 0xff200000u + (frame << 16);
        post(window, color);
        AImage* image = NULL;
        CHECK(AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK);
        expect_image(image, color);
        AHardwareBuffer* buffer = NULL;
        CHECK(AImage_getHardwareBuffer(image, &buffer) == AMEDIA_OK && buffer != NULL);
        reused += buffer == previous;
        previous = buffer;
        AImage_delete(image);
    }
#ifndef IMAGE_READER_STANDALONE
    // Gesher writes each frame into the buffer released longest ago.
    CHECK(reused == 3);
#else
    (void)reused;
#endif
    CHECK(AImageReader_setBufferRemovedListener(reader, NULL) == AMEDIA_OK);
    pthread_mutex_lock(&count.mutex);
    CHECK(count.calls == 0);
    pthread_mutex_unlock(&count.mutex);
    AImageReader_delete(reader);
    puts("NDK image reader: pooled buffer reused");
}

static int post_status(ANativeWindow* window, uint32_t color, int width) {
    if (ANativeWindow_setBuffersGeometry(window, width, kHeight, AIMAGE_FORMAT_RGBA_8888) != 0) return -1;
    ANativeWindow_Buffer buffer = {0};
    if (ANativeWindow_lock(window, &buffer, NULL) != 0) return -1;
    for (int y = 0; y < buffer.height; ++y) {
        uint32_t* row = (uint32_t*)buffer.bits + y * buffer.stride;
        for (int x = 0; x < buffer.width; ++x) row[x] = pixel(color, x, y);
    }
    return ANativeWindow_unlockAndPost(window);
}

// A reader that refuses a frame (its stalled removal callbacks hold too many
// buffers) must not wedge the producer: a later frame is still published.
__attribute__((unused)) static void expect_refused_frame_recovers(void) {
    AImageReader* reader = NULL;
    ANativeWindow* window = NULL;
    struct RemovalCount count = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 1};
    AImageReader_BufferRemovedListener listener = {&count, count_removed};
    CHECK(AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888, 2, &reader) == AMEDIA_OK);
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    CHECK(AImageReader_setBufferRemovedListener(reader, &listener) == AMEDIA_OK);
    int refused = 0;
    // Three rotating producer sizes: the buffer each frame recycles from the
    // three queued frames never matches the next frame's size, so every post
    // retires pooled buffers whose removal callbacks the stalled listener holds.
    for (int i = 0; i < 64 && refused == 0; ++i) {
        refused = post_status(window, 0xff400000u, kWidth + 2 * (i % 3));
    }
    if (refused != -EAGAIN) fprintf(stderr, "NDK image reader: refusal status %d\n", refused);
    CHECK(refused == -EAGAIN);
    pthread_mutex_lock(&count.mutex);
    count.blocked = 0;
    pthread_cond_broadcast(&count.changed);
    pthread_mutex_unlock(&count.mutex);
    const uint32_t color = 0xff5a0000u;
    int status = -1;
    for (int attempt = 0; attempt < 200 && status != 0; ++attempt) {
        status = post_status(window, color, kWidth);
        if (status == -EAGAIN) {
            const struct timespec pause = {0, 10000000};
            nanosleep(&pause, NULL);
        }
    }
    CHECK(status == 0);
    AImage* image = NULL;
    CHECK(AImageReader_acquireLatestImage(reader, &image) == AMEDIA_OK);
    expect_image(image, color);
    AImage_delete(image);
    CHECK(AImageReader_setBufferRemovedListener(reader, NULL) == AMEDIA_OK);
    AImageReader_delete(reader);
    puts("NDK image reader: refused frame recovered");
}

static int run_test(void) {
    checks = 0;
    void* library = dlopen("libmediandk.so", RTLD_NOW | RTLD_LOCAL);
    CHECK(library != NULL);
    CHECK(dlsym(library, "AImageReader_new") != NULL);
    CHECK(dlsym(library, "AImage_getHardwareBuffer") != NULL);
    CHECK(dlsym(library, "AImage_deleteAsync") != NULL);
    CHECK(dlsym(library, "AImageReader_acquireNextImageAsync") != NULL);
    CHECK(dlsym(library, "AImageReader_acquireLatestImageAsync") != NULL);
    CHECK(dlsym(library, "AImageReader_setBufferRemovedListener") != NULL);
    CHECK(dlclose(library) == 0);

    AImageReader* reader = NULL;
    CHECK(AImageReader_new(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888, 2, &reader) == AMEDIA_OK);
    CHECK(reader != NULL);
    int32_t value = 0;
    CHECK(AImageReader_getWidth(reader, &value) == AMEDIA_OK && value == kWidth);
    CHECK(AImageReader_getHeight(reader, &value) == AMEDIA_OK && value == kHeight);
    CHECK(AImageReader_getMaxImages(reader, &value) == AMEDIA_OK && value == 2);
    CHECK(AImageReader_getFormat(reader, &value) == AMEDIA_OK && value == AIMAGE_FORMAT_RGBA_8888);
    CHECK(AImageReader_getWindow(reader, NULL) == AMEDIA_ERROR_INVALID_PARAMETER);

    ANativeWindow* window = NULL;
    CHECK(AImageReader_getWindow(reader, &window) == AMEDIA_OK && window != NULL);
    ANativeWindow_acquire(window);
    AImage* first = NULL;
    CHECK(AImageReader_acquireNextImage(reader, &first) == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE);
    const uint32_t red = 0xff7c0000u;
    const uint32_t green = 0xff350000u;
    const uint32_t blue = 0xffa10000u;
    post(window, red);
    int fence = -2;
    CHECK(AImageReader_acquireNextImageAsync(reader, &first, &fence) == AMEDIA_OK);
    wait_for_pixels(fence);
    expect_image(first, red);

    post(window, green);
    AImage* second = NULL;
    CHECK(AImageReader_acquireLatestImage(reader, &second) == AMEDIA_OK);
    expect_image(second, green);
    expect_image(first, red);
    post(window, blue);

    AImage* third = NULL;
    CHECK(AImageReader_acquireNextImage(reader, &third) == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED);
    CHECK(third == NULL);
    int release_fence = -1;
#if defined(IMAGE_READER_STANDALONE) && !defined(IMAGE_READER_COMPONENT)
    release_fence = make_release_fence();
#endif
    AImage_deleteAsync(second, release_fence);
    if (release_fence >= 0) puts("NDK image reader: released through an EGL native fence");
    CHECK(AImageReader_acquireNextImage(reader, &third) == AMEDIA_OK);
    expect_image(third, blue);
    AImage_delete(third);
    AImage_delete(first);

    const uint32_t fourth = 0xff190000u;
    const uint32_t fifth = 0xffe60000u;
    post(window, fourth);
    post(window, fifth);
    AImage* latest = NULL;
    fence = -2;
    CHECK(AImageReader_acquireLatestImageAsync(reader, &latest, &fence) == AMEDIA_OK);
    wait_for_pixels(fence);
    expect_image(latest, fifth);
    AHardwareBuffer* retained = NULL;
    CHECK(AImage_getHardwareBuffer(latest, &retained) == AMEDIA_OK && retained != NULL);
    AHardwareBuffer_acquire(retained);
    AImage* missing = NULL;
    CHECK(AImageReader_acquireNextImage(reader, &missing) == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE);

    AImageReader_delete(reader);
    CHECK(AImage_getWidth(latest, &value) == AMEDIA_ERROR_INVALID_OBJECT);
    AImage_delete(latest);
    ANativeWindow_Buffer window_buffer = {0};
    CHECK(ANativeWindow_lock(window, &window_buffer, NULL) != 0);
    ANativeWindow_release(window);

    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(retained, &desc);
    CHECK(desc.width == kWidth && desc.height == kHeight && desc.stride >= kWidth);
    CHECK(desc.format == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM);
    expect_buffer_lock_regions(retained, (int)desc.stride * 4, fifth);
    void* mapped = NULL;
    CHECK(AHardwareBuffer_lock(retained, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &mapped) == 0);
    CHECK(read_pixel(mapped, (int)desc.stride * 4, 0, 0) == pixel(fifth, 0, 0));
    CHECK(read_pixel(mapped, (int)desc.stride * 4, kWidth - 1, kHeight - 1) ==
          pixel(fifth, kWidth - 1, kHeight - 1));
    CHECK(AHardwareBuffer_unlock(retained, NULL) == 0);
    AHardwareBuffer_release(retained);

    expect_listener();
    expect_removed_buffer();
    expect_pooled_buffer();
    {
        // A combination of supported consumer usages is accepted.
        AImageReader* combined = NULL;
        ANativeWindow* combined_window = NULL;
        CHECK(AImageReader_newWithUsage(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888,
                                        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE,
                                        2, &combined) == AMEDIA_OK);
        CHECK(AImageReader_getWindow(combined, &combined_window) == AMEDIA_OK);
        const uint32_t combined_color = 0xff6b0000u;
        post(combined_window, combined_color);
        AImage* combined_image = NULL;
        CHECK(AImageReader_acquireNextImage(combined, &combined_image) == AMEDIA_OK);
        expect_image(combined_image, combined_color);
        AImage_delete(combined_image);
        AImageReader_delete(combined);
#ifndef IMAGE_READER_STANDALONE
        // A usage bit these buffers cannot provide is refused, not reported.
        combined = NULL;
        CHECK(AImageReader_newWithUsage(kWidth, kHeight, AIMAGE_FORMAT_RGBA_8888,
                                        AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                            AHARDWAREBUFFER_USAGE_PROTECTED_CONTENT,
                                        2, &combined) == AMEDIA_ERROR_INVALID_PARAMETER &&
              combined == NULL);
#endif
    }
#ifndef IMAGE_READER_STANDALONE
    // Gesher refuses frames while stalled removal callbacks hold buffers;
    // Android's producer would block in dequeue instead.
    expect_refused_frame_recovers();
#endif
    printf("NDK image reader: %d checks passed\n", checks);
    return 0;
}

#ifdef IMAGE_READER_STANDALONE
#ifdef IMAGE_READER_COMPONENT
int main(void) {
    return run_test();
}
#else
int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "private") == 0) return run_private_test();
    if (argc > 1 && strcmp(argv[1], "dataspace") == 0) return run_dataspace_test();
    return run_test();
}
#endif
#else
JNIEXPORT jint JNICALL Java_gesher_NdkImageReaderTest_nativeRunDataSpace(JNIEnv* env, jclass cls) {
    (void)env;
    (void)cls;
    return run_dataspace_test();
}

JNIEXPORT jint JNICALL Java_gesher_NdkImageReaderTest_nativeRunPrivate(JNIEnv* env, jclass cls) {
    (void)env;
    (void)cls;
    return run_private_test();
}

JNIEXPORT jint JNICALL Java_gesher_NdkImageReaderTest_nativeRun(JNIEnv* env, jclass cls) {
    (void)env;
    (void)cls;
    return run_test();
}
#endif
