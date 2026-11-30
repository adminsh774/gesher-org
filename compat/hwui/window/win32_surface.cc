// Gesher: an ANativeWindow over a Win32 window. See win32_surface.h.
#include "win32_surface.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <limits>

#include <system/window.h>

#include "gesher_window.h"
// The display timing (compat/bionic/display_timing.cc); absent (null) in host fixtures.
extern "C" __attribute__((weak)) int64_t gesher_refresh_period_for_window(void* window);

namespace gesher {

// The surface's one buffer: pixels in system memory, `stride` pixels a row.
class Win32Surface::Buffer
    : public android::ANativeObjectBase<ANativeWindowBuffer, Win32Surface::Buffer,
                                        android::RefBase> {
 public:
  Buffer(int w, int h, int f) : pixels(static_cast<size_t>(w) * h, 0xff000000u) {
    width = w;
    height = h;
    stride = w;
    format = f;
    usage_deprecated = 0;
    layerCount = 1;
    reserved[0] = pixels.data();
    handle = nullptr;
    usage = 0;
  }

  std::vector<uint32_t> pixels;
};

namespace {

int BytesPerPixel(int format) {
  switch (format) {
    case HAL_PIXEL_FORMAT_RGBA_8888:
    case HAL_PIXEL_FORMAT_RGBX_8888:
    case HAL_PIXEL_FORMAT_BGRA_8888:
      return 4;
    default:
      return 0;
  }
}

}  // namespace

Win32Surface::Win32Surface(Window* window) : android::Surface(nullptr), window_(window) {
  // hostgraphics' Surface sets perform, dequeueBuffer and query; the rest of
  // ANativeWindow's hooks are this class's.
  ANativeWindow::setSwapInterval = HookSetSwapInterval;
  ANativeWindow::queueBuffer = HookQueueBuffer;
  ANativeWindow::cancelBuffer = HookCancelBuffer;
  ANativeWindow::dequeueBuffer_DEPRECATED = nullptr;
  ANativeWindow::lockBuffer_DEPRECATED = nullptr;
  ANativeWindow::queueBuffer_DEPRECATED = nullptr;
  ANativeWindow::cancelBuffer_DEPRECATED = nullptr;
  const_cast<float&>(ANativeWindow::xdpi) = 160;
  const_cast<float&>(ANativeWindow::ydpi) = 160;
  const_cast<int&>(ANativeWindow::minSwapInterval) = 0;
  const_cast<int&>(ANativeWindow::maxSwapInterval) = 1;
}

Win32Surface::~Win32Surface() {
  delete window_;
}

Win32Surface* Win32Surface::From(ANativeWindow* window) {
  // Only a Win32Surface has this queueBuffer hook.
  if (window == nullptr || window->common.magic != ANDROID_NATIVE_WINDOW_MAGIC ||
      window->queueBuffer != HookQueueBuffer) {
    return nullptr;
  }
  return static_cast<Win32Surface*>(getSelf(window));
}

void Win32Surface::SetSurfaceInsets(int left, int top, int right, int bottom) {
  std::lock_guard<std::mutex> lock(mutex_);
  inset_left_ = std::max(0, left); inset_top_ = std::max(0, top);
  inset_right_ = std::max(0, right); inset_bottom_ = std::max(0, bottom);
  window_contents_valid_ = false;
}

bool Win32Surface::HasSurfaceInsets() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return inset_left_ || inset_top_ || inset_right_ || inset_bottom_;
}

void Win32Surface::BufferSize(int* width, int* height) const {
  std::lock_guard<std::mutex> lock(mutex_);
  Size(width, height);
}

void Win32Surface::Size(int* width, int* height) const {
  if (requested_width_ > 0 && requested_height_ > 0) {
    *width = requested_width_;
    *height = requested_height_;
  } else if (user_width_ > 0 && user_height_ > 0) {
    *width = user_width_;
    *height = user_height_;
  } else {
    ConsumerSize(width, height);
  }
}

void Win32Surface::ConsumerSize(int* width, int* height) const {
  *width = static_cast<int>(std::min<int64_t>(std::numeric_limits<int>::max(),
      int64_t{window_->width()} + inset_left_ + inset_right_));
  *height = static_cast<int>(std::min<int64_t>(std::numeric_limits<int>::max(),
      int64_t{window_->height()} + inset_top_ + inset_bottom_));
}

void Win32Surface::EnsureBuffer() {
  int w, h;
  Size(&w, &h);
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  if (buffer_ == nullptr || buffer_->width != w || buffer_->height != h ||
      buffer_->format != format_) {
    android::sp<Buffer> fresh = android::sp<Buffer>::make(w, h, format_);
    if (buffer_ != nullptr && buffer_->format == format_) {
      // Keep what overlaps: the next frame may redraw only its dirty part.
      for (int y = 0; y < h && y < buffer_->height; y++) {
        memcpy(&fresh->pixels[static_cast<size_t>(y) * w],
               &buffer_->pixels[static_cast<size_t>(y) * buffer_->stride],
               static_cast<size_t>(w < buffer_->width ? w : buffer_->width) * 4);
      }
    }
    buffer_ = fresh;
    buffer_contents_valid_ = false;
    window_contents_valid_ = false;
  }
}

int Win32Surface::lock(ANativeWindow_Buffer* out, ARect* dirty) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (locked_) return -EINVAL;
  EnsureBuffer();
  locked_ = true;
  connected_to_cpu_ = true;
  out->width = buffer_->width;
  out->height = buffer_->height;
  out->stride = buffer_->stride;
  out->format = buffer_->format;
  out->bits = buffer_->pixels.data();
  memset(out->reserved, 0, sizeof out->reserved);
  if (dirty != nullptr) {
    // Only a previous frame with the same dimensions and format permits copyback.
    if (!buffer_contents_valid_) {
      *dirty = {0, 0, buffer_->width, buffer_->height};
    } else {
      dirty->left = std::max(0, dirty->left);
      dirty->top = std::max(0, dirty->top);
      dirty->right = std::min(buffer_->width, dirty->right);
      dirty->bottom = std::min(buffer_->height, dirty->bottom);
      if (dirty->left >= dirty->right || dirty->top >= dirty->bottom) *dirty = {0, 0, 0, 0};
    }
  }
  locked_dirty_ = dirty != nullptr ? PixelRect{dirty->left, dirty->top, dirty->right, dirty->bottom}
                                   : PixelRect{};
  return 0;
}

int Win32Surface::unlockAndPost() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!locked_) return -EINVAL;
  locked_ = false;
  PresentLocked(&locked_dirty_);
  return 0;
}

void Win32Surface::Present() {
  std::lock_guard<std::mutex> lock(mutex_);
  PresentLocked(nullptr);
}

void Win32Surface::PresentLocked(const PixelRect* dirty) {
  if (buffer_ == nullptr) return;
  buffer_contents_valid_ = true;
  int w, h, stride;
  uint64_t version = 0;
  uint8_t* dst = window_->Lock(&w, &h, &stride, &version);
  const bool swap = buffer_->format != HAL_PIXEL_FORMAT_BGRA_8888;
  const bool opaque = buffer_->format == HAL_PIXEL_FORMAT_RGBX_8888;
  int rows = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(h,
      int64_t{buffer_->height} - inset_top_ - inset_bottom_)));
  int cols = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(w,
      int64_t{buffer_->width} - inset_left_ - inset_right_)));
  PixelRect copy = PixelRect::Full(cols, rows);
  bool partial = false;
  if (dirty != nullptr && !dirty->empty() && window_contents_valid_ &&
      version == presented_window_version_) {
    // Crop producer damage by the surface insets, then by the destination.
    PixelRect clipped = dirty->Clip(buffer_->width, buffer_->height);
    PixelRect visible{clipped.left - inset_left_, clipped.top - inset_top_,
                      clipped.right - inset_left_, clipped.bottom - inset_top_};
    visible = visible.Clip(cols, rows);
    if (!visible.empty()) { copy = visible; partial = true; }
  }
  for (int y = copy.top; y < copy.bottom && !copy.empty(); y++) {
    const uint32_t* s = &buffer_->pixels[static_cast<size_t>(y + inset_top_) * buffer_->stride +
                                         inset_left_ + copy.left];
    uint32_t* d = reinterpret_cast<uint32_t*>(dst) + static_cast<size_t>(y) * stride + copy.left;
    if (!swap) {
      memcpy(d, s, static_cast<size_t>(copy.right - copy.left) * 4);
      continue;
    }
    // RGBA bytes (R in the low byte) to GDI's BGRA (B in the low byte).
    for (int x = 0; x < copy.right - copy.left; x++) {
      uint32_t p = s[x];
      uint32_t q = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
      d[x] = opaque ? (q | 0xff000000u) : q;
    }
  }
  // The Window version also detects a resize or another producer (GL readback,
  // for example) overwriting the retained destination between CPU frames.
  presented_window_version_ = version + 1;
  window_contents_valid_ = true;
  window_->UnlockAndPost(partial ? &copy : nullptr);
  frames_++;
}

void Win32Surface::PresentPixels(const uint32_t* argb, int width, int height) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!(inset_left_ || inset_top_ || inset_right_ || inset_bottom_)) {
    window_->PresentPixels(argb, width, height);
    return;
  }
  int rows = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(window_->height(),
      int64_t{height} - inset_top_ - inset_bottom_)));
  int cols = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(window_->width(),
      int64_t{width} - inset_left_ - inset_right_)));
  if (!argb || rows == 0 || cols == 0) return;
  // PresentPixels consumes the view synchronously under our mutex. The source
  // remains owned by the caller; Window copies it into its own back buffer.
  window_->PresentPixels(argb + static_cast<size_t>(inset_top_) * width + inset_left_,
                         cols, rows, width);
}

int Win32Surface::dequeueBuffer(ANativeWindowBuffer** buffer, int* fence_fd) {
  std::lock_guard<std::mutex> lock(mutex_);
  EnsureBuffer();
  *buffer = buffer_.get();
  // Held until it is queued or cancelled: a resize may replace buffer_ while
  // the client draws into this one (hwui dequeues when its surface is set and
  // draws the next frame into that buffer).
  dequeued_.push_back(buffer_);
  if (fence_fd != nullptr) *fence_fd = -1;
  return 0;
}

android::sp<Win32Surface::Buffer> Win32Surface::TakeDequeued(ANativeWindowBuffer* buffer) {
  for (auto it = dequeued_.begin(); it != dequeued_.end(); ++it) {
    if (static_cast<ANativeWindowBuffer*>(it->get()) == buffer) {
      android::sp<Buffer> b = *it;
      dequeued_.erase(it);
      return b;
    }
  }
  return nullptr;
}

int Win32Surface::cancelBuffer(ANativeWindowBuffer* buffer, int) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (TakeDequeued(buffer) != nullptr) {
    // The producer may have modified the cancelled buffer. It no longer
    // proves that pixels outside a subsequent dirty region match the display.
    buffer_contents_valid_ = false;
    window_contents_valid_ = false;
  }
  queued_dirty_valid_ = false;
  return 0;
}

int Win32Surface::queueBuffer(ANativeWindowBuffer* buffer, int) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    android::sp<Buffer> queued = TakeDequeued(buffer);
    // The frame is in the buffer that was queued: it becomes the surface's
    // buffer (the next dequeue resizes it if the size changed meanwhile).
    if (queued != nullptr && queued != buffer_) {
      if (getenv("GESHER_WINDOW_DEBUG") != nullptr) {
        fprintf(stderr, "Win32Surface: frame %llu queued in a buffer of %dx%d, the surface's is %dx%d\n",
                static_cast<unsigned long long>(frames_ + 1), queued->width, queued->height,
                buffer_ != nullptr ? buffer_->width : 0, buffer_ != nullptr ? buffer_->height : 0);
      }
      buffer_ = queued;
      window_contents_valid_ = false;
    }
    if (getenv("GESHER_WINDOW_DEBUG") != nullptr && buffer_ != nullptr) {
      // Each frame for a while after the queued size changes: its size, the
      // window's, and where the buffer was never drawn (still opaque black).
      if (buffer_->width != last_queued_width_ || buffer_->height != last_queued_height_) {
        report_frames_ = 6;
        last_queued_width_ = buffer_->width;
        last_queued_height_ = buffer_->height;
      }
      if (report_frames_ > 0) {
        report_frames_--;
        size_t undrawn = 0;
        for (uint32_t p : buffer_->pixels) undrawn += p == 0xff000000u;
        fprintf(stderr, "Win32Surface: frame %llu: %dx%d buffer (user %dx%d), window %dx%d, %zu undrawn pixels;",
                static_cast<unsigned long long>(frames_ + 1), buffer_->width, buffer_->height,
                user_width_, user_height_, window_->width(), window_->height(), undrawn);
        for (int y = buffer_->height / 16; buffer_->height >= 8 && buffer_->width >= 8 &&
                                           y < buffer_->height;
             y += buffer_->height / 8) {
          fprintf(stderr, " |");
          for (int x = buffer_->width / 16; x < buffer_->width; x += buffer_->width / 8) {
            fprintf(stderr, " %06x", buffer_->pixels[static_cast<size_t>(y) * buffer_->stride + x] & 0xffffffu);
          }
        }
        fprintf(stderr, "\n");
      }
    }
    if (getenv("GESHER_WINDOW_DEBUG") != nullptr && buffer_ != nullptr && frames_ < 4) {
      size_t drawn = 0;
      for (uint32_t p : buffer_->pixels) drawn += p != 0xff000000u;
      fprintf(stderr, "Win32Surface: frame %llu: %zu of %zu pixels drawn (%dx%d, format %d)\n",
              static_cast<unsigned long long>(frames_ + 1), drawn, buffer_->pixels.size(),
              buffer_->width, buffer_->height, buffer_->format);
      // A few pixels (RGBA words, R in the low byte) across the buffer.
      for (int i = 1; i <= 7; i++) {
        int x = buffer_->width / 4, y = buffer_->height * i / 8;
        fprintf(stderr, "Win32Surface:   (%d,%d) %08x\n", x, y,
                buffer_->pixels[static_cast<size_t>(y) * buffer_->stride + x]);
      }
    }
    PixelRect damage;
    if (queued_dirty_valid_ && buffer_ != nullptr) {
      // native_window_set_surface_damage uses OpenGL's bottom-left origin.
      // Clamp before subtraction to avoid overflowing on arbitrary app input.
      PixelRect clipped = queued_dirty_.Clip(buffer_->width, buffer_->height);
      if (!clipped.empty()) {
        damage = {clipped.left, buffer_->height - clipped.bottom,
                  clipped.right, buffer_->height - clipped.top};
      }
    }
    queued_dirty_valid_ = false;  // the contract resets damage after every queue
    PresentLocked(&damage);
  }
  if (getenv("GESHER_WINDOW_DEBUG") != nullptr && frames_ <= 4) {
    std::vector<uint32_t> shown;
    int w = 0, h = 0;
    window_->ReadBackBuffer(&shown, &w, &h);
    if (w > 0 && h > 0) {
      fprintf(stderr, "Win32Surface:   the window's back buffer %dx%d, (%d,%d) %08x (BGRA)\n", w, h,
              w / 4, h / 8, shown[static_cast<size_t>(h / 8) * w + w / 4]);
    }
  }
  return 0;
}

int Win32Surface::setSwapInterval(int) {
  return 0;
}

int Win32Surface::query(int what, int* value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  int w, h;
  switch (what) {
    case NATIVE_WINDOW_WIDTH:
      ConsumerSize(&w, &h);
      *value = w;
      return 0;
    case NATIVE_WINDOW_DEFAULT_WIDTH:
      ConsumerSize(&w, &h);
      *value = user_width_ > 0 ? user_width_ : w;
      return 0;
    case NATIVE_WINDOW_HEIGHT:
      ConsumerSize(&w, &h);
      *value = h;
      return 0;
    case NATIVE_WINDOW_DEFAULT_HEIGHT:
      ConsumerSize(&w, &h);
      *value = user_height_ > 0 ? user_height_ : h;
      return 0;
    case NATIVE_WINDOW_FORMAT: {
      *value = format_;
      return 0;
    }
    case NATIVE_WINDOW_MIN_UNDEQUEUED_BUFFERS:
      *value = 1;
      return 0;
    case NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER:
      *value = 1;
      return 0;
    case NATIVE_WINDOW_CONCRETE_TYPE:
      *value = NATIVE_WINDOW_SURFACE;
      return 0;
    case NATIVE_WINDOW_IS_VALID:
      *value = 1;
      return 0;
    case NATIVE_WINDOW_MAX_BUFFER_COUNT:
      *value = 1;
      return 0;
    default:
      // Transform hints, consumer state, buffer age, data space, ...: none.
      *value = 0;
      return 0;
  }
}

int Win32Surface::perform(int operation, va_list args) {
  switch (operation) {
    case NATIVE_WINDOW_LOCK: {
      auto* out = va_arg(args, ANativeWindow_Buffer*);
      auto* dirty = va_arg(args, ARect*);
      return lock(out, dirty);
    }
    case NATIVE_WINDOW_UNLOCK_AND_POST:
      return unlockAndPost();
    case NATIVE_WINDOW_API_CONNECT:
    case NATIVE_WINDOW_API_DISCONNECT: {
      const int api = va_arg(args, int);
      std::lock_guard<std::mutex> lock(mutex_);
      connected_to_cpu_ = operation == NATIVE_WINDOW_API_CONNECT && api == NATIVE_WINDOW_API_CPU;
      queued_dirty_valid_ = false;
      return 0;
    }
    case NATIVE_WINDOW_SET_SURFACE_DAMAGE: {
      const auto* rects = va_arg(args, const android_native_rect_t*);
      const size_t count = va_arg(args, size_t);
      std::lock_guard<std::mutex> lock(mutex_);
      queued_dirty_ = {};
      // AOSP ignores this hint for CPU connections; lock() supplies their
      // damage separately in top-left coordinates.
      queued_dirty_valid_ = count != 0 && !connected_to_cpu_;
      if (connected_to_cpu_) return 0;
      if (count != 0 && rects == nullptr) { queued_dirty_valid_ = false; return -EINVAL; }
      for (size_t i = 0; i < count; ++i) {
        PixelRect rect{rects[i].left, rects[i].bottom, rects[i].right, rects[i].top};
        if (rect.empty()) { queued_dirty_valid_ = false; break; }
        queued_dirty_.Unite(rect);
      }
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_FORMAT: {
      int format = va_arg(args, int);
      if (format == 0) format = HAL_PIXEL_FORMAT_RGBA_8888;  // the default
      if (BytesPerPixel(format) == 0) return -EINVAL;
      std::lock_guard<std::mutex> lock(mutex_);
      format_ = format;
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_USER_DIMENSIONS:
    case NATIVE_WINDOW_SET_BUFFERS_DIMENSIONS: {
      int w = va_arg(args, int);
      int h = va_arg(args, int);
      if (w < 0 || h < 0 || ((w == 0) != (h == 0))) return -EINVAL;
      std::lock_guard<std::mutex> lock(mutex_);
      if (operation == NATIVE_WINDOW_SET_BUFFERS_USER_DIMENSIONS) {
        user_width_ = w;
        user_height_ = h;
      } else {
        requested_width_ = w;
        requested_height_ = h;
      }
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_GEOMETRY: {
      int w = va_arg(args, int);
      int h = va_arg(args, int);
      int format = va_arg(args, int);
      if (w < 0 || h < 0 || ((w == 0) != (h == 0))) return -EINVAL;
      std::lock_guard<std::mutex> lock(mutex_);
      requested_width_ = w;
      requested_height_ = h;
      if (format == 0) format = HAL_PIXEL_FORMAT_RGBA_8888;
      if (BytesPerPixel(format) == 0) return -EINVAL;
      format_ = format;
      return 0;
    }
    case NATIVE_WINDOW_GET_REFRESH_CYCLE_DURATION:
      {
        // The monitor showing this app's window, from the one display timing source.
        int64_t period = gesher_refresh_period_for_window != nullptr
            ? gesher_refresh_period_for_window(nullptr) : 0;  // this process's (its one app) window
        *va_arg(args, int64_t*) = period > 0 ? period : 16666667;
      }
      return 0;
    case NATIVE_WINDOW_GET_NEXT_FRAME_ID:
      *va_arg(args, uint64_t*) = frames_ + 1;
      return 0;
    case NATIVE_WINDOW_GET_CONSUMER_USAGE64:
      *va_arg(args, uint64_t*) = 0;
      return 0;
    case NATIVE_WINDOW_GET_LAST_DEQUEUE_START:
    case NATIVE_WINDOW_GET_LAST_DEQUEUE_DURATION:
    case NATIVE_WINDOW_GET_LAST_QUEUE_DURATION:
      *va_arg(args, int64_t*) = 0;
      return 0;
    case NATIVE_WINDOW_GET_COMPOSITOR_TIMING:
    case NATIVE_WINDOW_GET_FRAME_TIMESTAMPS:
    case NATIVE_WINDOW_GET_LAST_QUEUED_BUFFER:
    case NATIVE_WINDOW_GET_LAST_QUEUED_BUFFER2:
      return -ENOSYS;
    default:
      // Connections, crop, transforms, timestamps, data space, interceptors,
      // frame rate: accepted, and nothing to do without a compositor.
      return 0;
  }
}

int Win32Surface::HookSetSwapInterval(ANativeWindow* window, int interval) {
  return static_cast<Win32Surface*>(getSelf(window))->setSwapInterval(interval);
}

int Win32Surface::HookQueueBuffer(ANativeWindow* window, ANativeWindowBuffer* buffer,
                                  int fence_fd) {
  return static_cast<Win32Surface*>(getSelf(window))->queueBuffer(buffer, fence_fd);
}

int Win32Surface::HookCancelBuffer(ANativeWindow* window, ANativeWindowBuffer* buffer,
                                   int fence_fd) {
  return static_cast<Win32Surface*>(getSelf(window))->cancelBuffer(buffer, fence_fd);
}

}  // namespace gesher
