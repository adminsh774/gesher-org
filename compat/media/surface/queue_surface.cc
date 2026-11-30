// Gesher media: a Surface whose frames stay in the process. See queue_surface.h.
#include "queue_surface.h"

#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <utility>

#include <gesher/native_fence.h>
#include <gesher/perf_trace.h>
#include <system/window.h>

// The display timing (compat/bionic/display_timing.cc); absent (null) in host fixtures.
extern "C" __attribute__((weak)) int64_t gesher_refresh_period_for_window(void* window);
namespace gesher::media {
namespace {

// A fence descriptor a producer hands the queue (queueBuffer's acquire fence,
// cancelBuffer's release fence) belongs to the queue from then on, as on
// Android. Gesher's fences are native fences (compat/posix/src/native_fence.cc,
// eglDupNativeFenceFDANDROID); a descriptor of another kind has nothing to wait for.
// False when the fence failed (its device was lost) rather than signalled.
bool WaitForFence(int fd) {
  if (fd < 0) return true;
  auto fence = LookupNativeFence(fd);
  return !fence || WaitNativeFence(fence, UINT64_MAX) == FenceStatus::kSignaled;
}

// Waits on a condition variable for `timeout_ns`, also for durations a clock
// cannot add to now() (up to INT64_MAX). Returns false when the time ran out.
bool WaitFor(std::condition_variable& condition, std::unique_lock<std::mutex>& lock,
             int64_t timeout_ns) {
  constexpr int64_t kChunk = int64_t{3600} * 1'000'000'000;  // an hour at a time
  int64_t remaining = timeout_ns;
  for (;;) {
    const int64_t chunk = std::min(remaining, kChunk);
    if (condition.wait_for(lock, std::chrono::nanoseconds(chunk)) == std::cv_status::no_timeout) {
      return true;
    }
    remaining -= chunk;
    if (remaining <= 0) return false;
  }
}

void CloseFence(int fd) {
  if (fd >= 0) close(fd);
}

}  // namespace

// Keep at most one returned pixel allocation, never a published frame. A
// consumer (including SkData or an externally promoted weak_ptr) may keep any
// frame immutable for as long as it needs. Only that frame's final destruction
// returns its pixels. The pool never calls back into QueueSurface while locked.
class QueueSurface::FramePool {
 public:
  void Configure(int width, int height) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (width_ == width && height_ == height) return;
    width_ = width;
    height_ = height;
    ++generation_;
    std::vector<uint32_t>().swap(spare_);
  }

  std::vector<uint32_t> Take(int width, int height, uint64_t* generation) {
    std::vector<uint32_t> pixels;
    std::lock_guard<std::mutex> lock(mutex_);
    *generation = generation_;
    if (!closed_ && width == width_ && height == height_) pixels.swap(spare_);
    return pixels;
  }

  void Return(SurfaceFrame* frame, uint64_t generation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!closed_ && generation == generation_ &&
        frame->width == width_ && frame->height == height_ && spare_.empty() &&
        frame->pixels.capacity() <= kMaxSpareBytes / sizeof(uint32_t)) {
      spare_.swap(frame->pixels);
    }
  }

  void Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    std::vector<uint32_t>().swap(spare_);
  }

 private:
  // A single 4K RGBA frame fits. Larger frames still work, without caching.
  static constexpr size_t kMaxSpareBytes = 32u << 20;
  std::mutex mutex_;
  int width_ = 0, height_ = 0;
  uint64_t generation_ = 0;
  bool closed_ = false;
  std::vector<uint32_t> spare_;
};

class QueueSurface::RecycledFrame : public SurfaceFrame {
 public:
  RecycledFrame(const std::shared_ptr<FramePool>& pool, int width, int height) : pool_(pool) {
    pixels = pool->Take(width, height, &generation_);
  }
  ~RecycledFrame() {
    if (auto pool = pool_.lock()) pool->Return(this, generation_);
  }

 private:
  // Outstanding readers cannot prolong the Surface or its spare allocation.
  std::weak_ptr<FramePool> pool_;
  uint64_t generation_ = 0;
};

class QueueSurface::Buffer
    : public android::ANativeObjectBase<ANativeWindowBuffer, QueueSurface::Buffer, android::RefBase> {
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
  ~Buffer() { CloseFence(release_fence); }

  std::vector<uint32_t> pixels;
  // The fence a cancelBuffer returned this storage with: the next dequeue
  // hands it to its producer (a CPU lock waits for it), as BufferQueue hands
  // out a slot's release fence. -1 when there is none.
  int release_fence = -1;
};

QueueSurface::QueueSurface(int default_width, int default_height, bool single_buffer_mode)
    : android::Surface(nullptr), single_buffer_mode_(single_buffer_mode),
      frame_pool_(std::make_shared<FramePool>()) {
  default_width_ = default_width > 0 ? default_width : 1;
  default_height_ = default_height > 0 ? default_height : 1;
  UpdateFrameGeometry();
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

QueueSurface::~QueueSurface() { frame_pool_->Close(); }

QueueSurface* QueueSurface::From(ANativeWindow* window) {
  if (window == nullptr || window->common.magic != ANDROID_NATIVE_WINDOW_MAGIC ||
      window->queueBuffer != HookQueueBuffer) {
    return nullptr;
  }
  return static_cast<QueueSurface*>(getSelf(window));
}

void QueueSurface::SetDefaultSize(int width, int height) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (width > 0) default_width_ = width;
  if (height > 0) default_height_ = height;
  UpdateFrameGeometry();
}

void QueueSurface::SetListener(std::function<void()> listener) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!abandoned_) listener_ = std::move(listener);
}

void QueueSurface::SetForwardingListener(std::function<int(const SurfaceFrame&)> listener) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!abandoned_) forwarding_listener_ = std::move(listener);
}

std::shared_ptr<const SurfaceFrame> QueueSurface::Latest() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return latest_;
}

void QueueSurface::ReleaseFrame(uint64_t frame_number) {
  if (!single_buffer_mode_) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (latest_ != nullptr && latest_->number == frame_number) {
    latest_.reset();
    WakeProducers();
  }
}

bool QueueSurface::SingleBufferOccupied() const {
  return single_buffer_mode_ &&
         (locked_buffer_ != nullptr || !dequeued_.empty() || latest_ != nullptr);
}

size_t QueueSurface::WritableBuffersInUse() const {
  return dequeued_.size() + (locked_buffer_ != nullptr ? 1 : 0);
}

int QueueSurface::WritableSlotError() const {
  // Android permits the producer to take the available slots before it queues
  // the first frame. This in-process queue returns WOULD_BLOCK while those
  // slots are occupied. The negotiated dequeue limit applies after publication.
  const size_t used = WritableBuffersInUse();
  // As BufferQueue's mBufferHasBeenQueued: a frame number used by a forwarded
  // frame the consumer refused does not count as a queued buffer.
  if (queued_frames_ == 0) return used >= kMaxWritableBuffers ? -EAGAIN : 0;
  return used >= max_dequeued_buffers_ ? -ENOSYS : 0;
}

bool QueueSurface::DequeueCanBlock() const {
  // BufferQueue's mDequeueBufferCannotBlock: an app's producer into a consumer
  // the app controls (an ImageReader's, a SurfaceTexture's) gets WOULD_BLOCK
  // until it sets a dequeue timeout; a SurfaceView's consumer is the window
  // composer, and its producer waits for a slot. Async mode never waits.
  return !async_mode_ && (dequeue_timeout_set_ || queues_to_composer_);
}

int QueueSurface::WaitForWritableSlot(std::unique_lock<std::mutex>& lock, bool cpu_lock) {
  // Only the producers' own slots (and a single buffer the consumer holds)
  // can be busy: a queued frame is copied and its slot returns at once. A
  // producer exceeding the negotiated limit is refused (INVALID_OPERATION)
  // without waiting, as BufferQueue refuses it. As BufferQueue does, each
  // wait reads the current timeout and waits up to it again.
  for (;;) {
    // Surface::lock rejects a second CPU lock before consulting the consumer.
    if (cpu_lock && locked_buffer_ != nullptr) return -ENOSYS;  // Android INVALID_OPERATION.
    if (abandoned_) return -ENODEV;
    const int error = SingleBufferOccupied() ? -EAGAIN : WritableSlotError();
    if (error != -EAGAIN || !DequeueCanBlock()) return error;
    if (dequeue_timeout_ns_ < 0) {
      slot_returned_.wait(lock);
    } else if (!WaitFor(slot_returned_, lock, dequeue_timeout_ns_)) {
      // A slot returned as the time ran out still counts.
      if (cpu_lock && locked_buffer_ != nullptr) return -ENOSYS;
      if (abandoned_) return -ENODEV;
      const int last = SingleBufferOccupied() ? -EAGAIN : WritableSlotError();
      return last == -EAGAIN ? -ETIMEDOUT : last;  // Android TIMED_OUT
    }
  }
}

void QueueSurface::WakeProducers() { slot_returned_.notify_all(); }

uint64_t QueueSurface::frames() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return frames_;
}

void QueueSurface::Abandon() {
  std::lock_guard<std::mutex> lock(mutex_);
  abandoned_ = true;
  listener_ = nullptr;
  forwarding_listener_ = nullptr;
  frame_pool_->Close();
  latest_.reset();
  // The idle buffer can be freed immediately (with any release fence it
  // kept). Outstanding producers retain their own storage until cancel,
  // queue or CPU unlock. A producer waiting for a slot gets NO_INIT.
  buffer_ = nullptr;
  WakeProducers();
}

int QueueSurface::PostFrame(int width, int height, int stride, const uint32_t* pixels,
                            int64_t timestamp_ns, int video_scaling_mode,
                            int32_t dataspace) {
  if (width <= 0 || height <= 0 || stride < width || pixels == nullptr ||
      (video_scaling_mode != 1 && video_scaling_mode != 2)) return -EINVAL;
  if (single_buffer_mode_) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (abandoned_) return -ENODEV;
    if (SingleBufferOccupied()) return -EAGAIN;
  }
  // The copy is made unlocked: a large frame does not hold up this surface's
  // own producer or its readers.
  auto f = std::make_shared<RecycledFrame>(frame_pool_, width, height);
  f->width = width;
  f->height = height;
  f->dataspace = dataspace;
  f->video_scaling_mode = video_scaling_mode;
  f->pixels.resize(static_cast<size_t>(width) * height);
  if (stride == width) {
    memcpy(f->pixels.data(), pixels, f->pixels.size() * sizeof(uint32_t));
  } else {
    for (int y = 0; y < height; y++) {
      memcpy(&f->pixels[static_cast<size_t>(y) * width], pixels + static_cast<size_t>(y) * stride,
             static_cast<size_t>(width) * 4);
    }
  }
  f->timestamp_ns = timestamp_ns == NATIVE_WINDOW_TIMESTAMP_AUTO
                        ? systemTime(SYSTEM_TIME_MONOTONIC) : timestamp_ns;
  Publication publication;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (abandoned_) return -ENODEV;
    if (SingleBufferOccupied()) return -EAGAIN;
    f->number = ++frames_;
    ++queued_frames_;
    std::shared_ptr<const SurfaceFrame> previous = latest_;
    latest_ = std::move(f);
    publication = {listener_, forwarding_listener_, forwarding_listener_ ? latest_ : nullptr,
                   nullptr};
    if (forwarding_listener_) {
      publication.withdraw = [this, frame = latest_, previous] {
        std::lock_guard<std::mutex> lock(mutex_);
        --queued_frames_;
        if (latest_ == frame) latest_ = previous;
      };
    }
  }
  return publication.Notify();
}

void QueueSurface::Size(int* width, int* height) const {
  if (requested_width_ > 0 && requested_height_ > 0) {
    *width = requested_width_;
    *height = requested_height_;
  } else if (user_width_ > 0 && user_height_ > 0) {
    *width = user_width_;
    *height = user_height_;
  } else {
    *width = default_width_;
    *height = default_height_;
  }
}

void QueueSurface::UpdateFrameGeometry() {
  int w, h;
  Size(&w, &h);
  frame_pool_->Configure(w, h);
}

void QueueSurface::EnsureBuffer() {
  int w, h;
  Size(&w, &h);
  if (buffer_ == nullptr || buffer_->width != w || buffer_->height != h ||
      buffer_->format != format_) {
    buffer_ = android::sp<Buffer>::make(w, h, format_);
    buffer_contents_valid_ = false;
  }
}

int QueueSurface::lock(ANativeWindow_Buffer* out, ARect* dirty) {
  int release_fence = -1;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (const int error = WaitForWritableSlot(lock, true); error != 0) return error;
    EnsureBuffer();
    locked_buffer_ = std::move(buffer_);
    release_fence = std::exchange(locked_buffer_->release_fence, -1);
    out->width = locked_buffer_->width;
    out->height = locked_buffer_->height;
    out->stride = locked_buffer_->stride;
    out->format = locked_buffer_->format;
    out->bits = locked_buffer_->pixels.data();
    memset(out->reserved, 0, sizeof out->reserved);
    if (dirty != nullptr) {
      // A new size/format has no previous frame to copy back. Otherwise preserve
      // the existing pixels outside the caller's damage, clipped to this buffer.
      if (!buffer_contents_valid_) {
        *dirty = {0, 0, locked_buffer_->width, locked_buffer_->height};
      } else {
        dirty->left = std::max(0, dirty->left);
        dirty->top = std::max(0, dirty->top);
        dirty->right = std::min(locked_buffer_->width, dirty->right);
        dirty->bottom = std::min(locked_buffer_->height, dirty->bottom);
        if (dirty->left >= dirty->right || dirty->top >= dirty->bottom) *dirty = {0, 0, 0, 0};
      }
    }
  }
  // Surface::lock waits for the slot's release fence before the CPU writes;
  // if the fence fails, it cancels the buffer and reports the failure.
  const bool ready = WaitForFence(release_fence);
  CloseFence(release_fence);
  if (!ready) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReturnUnwritten(std::move(locked_buffer_));
    return -EIO;
  }
  return 0;
}

int QueueSurface::unlockAndPost() {
  return UnlockAndPost(std::nullopt);
}

int QueueSurface::UnlockAndPostWithTimestamp(int64_t timestamp_ns, int video_scaling_mode) {
  if (video_scaling_mode != 1 && video_scaling_mode != 2) return -EINVAL;
  return UnlockAndPost(timestamp_ns, video_scaling_mode);
}

int QueueSurface::UnlockAndPost(std::optional<int64_t> timestamp_ns, int video_scaling_mode) {
  Publication publication;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (locked_buffer_ == nullptr) return -EINVAL;
    WakeProducers();
    if (abandoned_) {
      locked_buffer_ = nullptr;
      return -ENODEV;
    }
    buffer_ = std::move(locked_buffer_);
    publication = PublishLocked(timestamp_ns, video_scaling_mode);
  }
  return publication.Notify();
}

QueueSurface::Publication QueueSurface::PublishLocked(std::optional<int64_t> timestamp_ns,
                                                      int video_scaling_mode) {
  static gesher::perf::Site copy_site("queue surface: publish a queued frame (copy)");
  const int64_t start = gesher::perf::Now();
  if (buffer_ == nullptr) return {};
  buffer_contents_valid_ = true;
  auto f = std::make_shared<RecycledFrame>(frame_pool_, buffer_->width, buffer_->height);
  f->width = buffer_->width;
  f->height = buffer_->height;
  f->dataspace = dataspace_;
  f->video_scaling_mode = video_scaling_mode;
  const bool opaque = buffer_->format == HAL_PIXEL_FORMAT_RGBX_8888;
  const bool bgra = buffer_->format == HAL_PIXEL_FORMAT_BGRA_8888;
  f->pixels.resize(static_cast<size_t>(f->width) * f->height);
  if (!opaque && !bgra && buffer_->stride == f->width) {
    // Ordinary RGBA producer storage is already packed. Let memcpy handle
    // the complete frame instead of restarting its copy loop on every row.
    memcpy(f->pixels.data(), buffer_->pixels.data(), f->pixels.size() * sizeof(uint32_t));
  } else for (int y = 0; y < f->height; y++) {
    const uint32_t* s = &buffer_->pixels[static_cast<size_t>(y) * buffer_->stride];
    uint32_t* d = &f->pixels[static_cast<size_t>(y) * f->width];
    if (!opaque && !bgra) {
      memcpy(d, s, static_cast<size_t>(f->width) * 4);
      continue;
    }
    for (int x = 0; x < f->width; x++) {
      uint32_t p = s[x];
      if (bgra) p = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
      d[x] = opaque ? (p | 0xff000000u) : p;
    }
  }
  // A per-frame codec timestamp is data, including INT64_MIN. Only the native
  // producer's persistent setting gives that value its AUTO sentinel meaning.
  f->timestamp_ns = timestamp_ns.has_value() ? *timestamp_ns
      : timestamp_ns_ == NATIVE_WINDOW_TIMESTAMP_AUTO
          ? systemTime(SYSTEM_TIME_MONOTONIC) : timestamp_ns_;
  f->number = ++frames_;
  ++queued_frames_;
  std::shared_ptr<const SurfaceFrame> previous = latest_;
  latest_ = std::move(f);
  copy_site.Add(gesher::perf::Now() - start);
  if (!forwarding_listener_) return {listener_, nullptr, nullptr, nullptr};
  // A forwarded frame the remote consumer refuses (its single buffer is still
  // occupied, or it is gone) was not published and stops being the latest
  // frame. Its number stays used: frame numbers increase strictly, so two
  // producers racing after a refusal cannot hand a consumer N+1 before N.
  std::shared_ptr<const SurfaceFrame> frame = latest_;
  return {listener_, forwarding_listener_, frame, [this, frame, previous] {
            std::lock_guard<std::mutex> lock(mutex_);
            --queued_frames_;
            if (latest_ == frame) latest_ = previous;
          }};
}

int QueueSurface::dequeueBuffer(ANativeWindowBuffer** buffer, int* fence_fd) {
  if (buffer == nullptr) return -EINVAL;
  int release_fence = -1;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (const int error = WaitForWritableSlot(lock, false); error != 0) return error;
    EnsureBuffer();
    release_fence = std::exchange(buffer_->release_fence, -1);
    *buffer = buffer_.get();
    dequeued_.push_back(std::move(buffer_));
  }
  // The slot's release fence goes to the producer, which waits for it before
  // writing. A caller that takes no fence (hwui's CPU pipeline) gets the
  // storage once it has signalled.
  if (fence_fd != nullptr) {
    *fence_fd = release_fence;
  } else {
    const bool ready = WaitForFence(release_fence);
    CloseFence(release_fence);
    if (!ready) {
      std::lock_guard<std::mutex> lock(mutex_);
      ReturnUnwritten(TakeDequeued(*buffer));
      *buffer = nullptr;
      return -EIO;
    }
  }
  return 0;
}

bool QueueSurface::TakeDisconnected(ANativeWindowBuffer* buffer) {
  const auto it = std::find_if(disconnected_.begin(), disconnected_.end(),
                               [buffer](const android::sp<Buffer>& held) {
    return static_cast<ANativeWindowBuffer*>(held.get()) == buffer;
  });
  if (it == disconnected_.end()) return false;
  disconnected_.erase(it);
  return true;
}

void QueueSurface::ReturnUnwritten(android::sp<Buffer> buffer) {
  WakeProducers();
  if (buffer == nullptr || abandoned_ || buffer_ != nullptr) return;
  buffer_ = std::move(buffer);
  buffer_contents_valid_ = false;
}

android::sp<QueueSurface::Buffer> QueueSurface::TakeDequeued(ANativeWindowBuffer* buffer) {
  const auto it = std::find_if(dequeued_.begin(), dequeued_.end(),
                               [buffer](const android::sp<Buffer>& slot) {
    return static_cast<ANativeWindowBuffer*>(slot.get()) == buffer;
  });
  if (it == dequeued_.end()) return nullptr;
  auto owned = std::move(*it);
  dequeued_.erase(it);
  return owned;
}

int QueueSurface::cancelBuffer(ANativeWindowBuffer* buffer, int fence_fd) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto cancelled = TakeDequeued(buffer);
  // As Surface::cancelBuffer does, a buffer this queue does not own is
  // BAD_VALUE, and returning an owned one succeeds after abandonment too.
  // The fence is the queue's either way.
  if (cancelled == nullptr) {
    CloseFence(fence_fd);
    // BufferQueue refuses a return after the producer disconnected (NO_INIT).
    return TakeDisconnected(buffer) ? -ENODEV : -EINVAL;
  }
  // The producer may still be writing until the fence signals: it stays with
  // the storage, and is closed with it if the storage is not kept.
  cancelled->release_fence = fence_fd;
  WakeProducers();
  if (abandoned_) return 0;
  // Only published pixels may back an incremental CPU frame.
  if (buffer_ == nullptr) {
    buffer_ = std::move(cancelled);
    buffer_contents_valid_ = false;
  }
  return 0;
}

int QueueSurface::queueBuffer(ANativeWindowBuffer* buffer, int fence_fd) {
  // The copy below is the consumer's read of the buffer, and a consumer does
  // not read a buffer before its acquire fence signals. Until then the
  // buffer is still the producer's, so the wait holds no lock.
  WaitForFence(fence_fd);
  CloseFence(fence_fd);
  Publication publication;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto queued = TakeDequeued(buffer);
    // Surface finds the buffer's slot before the queue reports abandonment.
    // A buffer dequeued before the producer disconnected is not published.
    if (queued == nullptr) return TakeDisconnected(buffer) ? -ENODEV : -EINVAL;
    WakeProducers();
    if (abandoned_) return -ENODEV;
    buffer_ = std::move(queued);
    publication = PublishLocked(std::nullopt);
  }
  return publication.Notify();
}

int QueueSurface::setSwapInterval(int interval) {
  // Surface::setSwapInterval: interval 0 (or less, clamped to the minimum)
  // puts the queue in async mode, where a dequeue never waits.
  std::lock_guard<std::mutex> lock(mutex_);
  async_mode_ = interval <= 0;
  WakeProducers();
  return 0;
}

int QueueSurface::query(int what, int* value) const {
  std::lock_guard<std::mutex> lock(mutex_);
  switch (what) {
    case NATIVE_WINDOW_WIDTH:
      *value = default_width_;
      return 0;
    case NATIVE_WINDOW_DEFAULT_WIDTH:
      *value = user_width_ > 0 ? user_width_ : default_width_;
      return 0;
    case NATIVE_WINDOW_HEIGHT:
      *value = default_height_;
      return 0;
    case NATIVE_WINDOW_DEFAULT_HEIGHT:
      *value = user_height_ > 0 ? user_height_ : default_height_;
      return 0;
    case NATIVE_WINDOW_FORMAT:
      *value = format_;
      return 0;
    case NATIVE_WINDOW_DATASPACE:
      *value = dataspace_;
      return 0;
    case NATIVE_WINDOW_DEFAULT_DATASPACE:
      *value = 0;  // No consumer-provided dataspace.
      return 0;
    case NATIVE_WINDOW_MIN_UNDEQUEUED_BUFFERS:
      *value = 1;
      return 0;
    case NATIVE_WINDOW_QUEUES_TO_WINDOW_COMPOSER:
      *value = queues_to_composer_ ? 1 : 0;
      return 0;
    case NATIVE_WINDOW_CONCRETE_TYPE:
      *value = NATIVE_WINDOW_SURFACE;
      return 0;
    case NATIVE_WINDOW_IS_VALID:
      *value = abandoned_ ? 0 : 1;
      return 0;
    case NATIVE_WINDOW_MAX_BUFFER_COUNT:
      // The buffers the queue backs: two producer slots plus the latest frame.
      // NATIVE_WINDOW_SET_BUFFER_COUNT accepts larger counts (up to Android's
      // 64 slots) and clamps them to this, so a producer never gets more.
      *value = single_buffer_mode_ ? 1 : kMaxWritableBuffers + 1;
      return 0;
    default:
      *value = 0;
      return 0;
  }
}

int QueueSurface::perform(int operation, va_list args) {
  switch (operation) {
    case NATIVE_WINDOW_LOCK: {
      auto* out = va_arg(args, ANativeWindow_Buffer*);
      auto* dirty = va_arg(args, ARect*);
      return lock(out, dirty);
    }
    case NATIVE_WINDOW_UNLOCK_AND_POST:
      return unlockAndPost();
    case NATIVE_WINDOW_SET_BUFFER_COUNT: {
      const int count = va_arg(args, int);
      std::lock_guard<std::mutex> lock(mutex_);
      if (abandoned_) return -ENODEV;
      if (single_buffer_mode_) return count == 0 || count == 1 ? 0 : -EINVAL;
      // The consumer reserves one slot. Zero restores Android's one-dequeue
      // default. Android accepts counts up to its 64 BufferQueue slots; this
      // queue backs two producer slots, so a larger count is clamped to them.
      constexpr int kBufferQueueSlots = 64;
      if (count != 0 && (count < 2 || count > kBufferQueueSlots)) return -EINVAL;
      const size_t limit =
          count == 0 ? 1 : std::min(static_cast<size_t>(count - 1), kMaxWritableBuffers);
      if (WritableBuffersInUse() > limit) return -EINVAL;
      max_dequeued_buffers_ = limit;
      WakeProducers();
      return 0;
    }
    case NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT: {
      // BufferQueueProducer::setDequeueTimeout: a timeout that is not
      // negative makes a dequeue wait for a slot, at most that long, and then
      // report TIMED_OUT instead of WOULD_BLOCK (mDequeueBufferCannotBlock =
      // timeout >= 0 ? false : unchanged). A waiting producer waits again
      // with the new timeout.
      const int64_t timeout = va_arg(args, int64_t);
      std::lock_guard<std::mutex> lock(mutex_);
      if (timeout >= 0) dequeue_timeout_set_ = true;
      dequeue_timeout_ns_ = timeout < 0 ? -1 : timeout;
      WakeProducers();
      return 0;
    }
    case NATIVE_WINDOW_API_DISCONNECT: {
      // BufferQueueProducer::disconnect frees the producer's slots and wakes
      // producers waiting for one. Buffers it still holds stay valid memory
      // until it returns them, which is then refused with NO_INIT.
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& held : dequeued_) disconnected_.push_back(std::move(held));
      dequeued_.clear();
      WakeProducers();
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_FORMAT: {
      int format = va_arg(args, int);
      if (format == 0) format = HAL_PIXEL_FORMAT_RGBA_8888;
      if (format != HAL_PIXEL_FORMAT_RGBA_8888 && format != HAL_PIXEL_FORMAT_RGBX_8888 &&
          format != HAL_PIXEL_FORMAT_BGRA_8888) {
        return -EINVAL;
      }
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
      UpdateFrameGeometry();
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_GEOMETRY: {
      int w = va_arg(args, int);
      int h = va_arg(args, int);
      int format = va_arg(args, int);
      if (w < 0 || h < 0 || ((w == 0) != (h == 0))) return -EINVAL;
      std::lock_guard<std::mutex> lock(mutex_);
      // The legacy dispatch sets producer dimensions before setting format.
      requested_width_ = w;
      requested_height_ = h;
      UpdateFrameGeometry();
      if (format == 0) format = HAL_PIXEL_FORMAT_RGBA_8888;
      if (format != HAL_PIXEL_FORMAT_RGBA_8888 && format != HAL_PIXEL_FORMAT_RGBX_8888 &&
          format != HAL_PIXEL_FORMAT_BGRA_8888) return -EINVAL;
      format_ = format;
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_DATASPACE: {
      const int32_t dataspace = va_arg(args, int);
      std::lock_guard<std::mutex> lock(mutex_);
      dataspace_ = dataspace;
      return 0;
    }
    case NATIVE_WINDOW_SET_BUFFERS_TIMESTAMP: {
      int64_t t = va_arg(args, int64_t);
      std::lock_guard<std::mutex> lock(mutex_);
      timestamp_ns_ = t;
      return 0;
    }
    case NATIVE_WINDOW_GET_REFRESH_CYCLE_DURATION:
      *va_arg(args, int64_t*) = [] { int64_t p = gesher_refresh_period_for_window != nullptr ? gesher_refresh_period_for_window(nullptr) : 0; return p > 0 ? p : int64_t{16666667}; }();
      return 0;
    case NATIVE_WINDOW_GET_NEXT_FRAME_ID: {
      std::lock_guard<std::mutex> lock(mutex_);
      *va_arg(args, uint64_t*) = frames_ + 1;
      return 0;
    }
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
      return 0;
  }
}

int QueueSurface::HookSetSwapInterval(ANativeWindow* window, int interval) {
  return static_cast<QueueSurface*>(getSelf(window))->setSwapInterval(interval);
}

int QueueSurface::HookQueueBuffer(ANativeWindow* window, ANativeWindowBuffer* buffer, int fence_fd) {
  return static_cast<QueueSurface*>(getSelf(window))->queueBuffer(buffer, fence_fd);
}

int QueueSurface::HookCancelBuffer(ANativeWindow* window, ANativeWindowBuffer* buffer,
                                   int fence_fd) {
  return static_cast<QueueSurface*>(getSelf(window))->cancelBuffer(buffer, fence_fd);
}

}  // namespace gesher::media
