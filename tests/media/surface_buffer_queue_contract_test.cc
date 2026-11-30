// BufferQueue slot, backpressure, cancellation and fence contracts on the
// complete QueueSurface, with actual hostgraphics native-window dispatch and
// Gesher's native fence descriptors (compat/posix). It needs Windows
// execution, not a display. docs/media.md, "Video" describes the contract.
#include "compat/media/surface/queue_surface.h"
#include "surface_frame_accounting.h"

#include <gesher/native_fence.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace {
using gesher::media::QueueSurface;
using Clock = std::chrono::steady_clock;
std::atomic<int> checks{0}, failures{0};

bool Check(bool okay, const char* reason) {
  ++checks;
  if (!okay) {
    ++failures;
    std::fprintf(stderr, "FAIL buffer queue: %s\n", reason);
  }
  return okay;
}

int64_t Millis(Clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
}

int SetDequeueTimeout(ANativeWindow* window, int64_t timeout_ns) {
  return window->perform(window, NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT, timeout_ns);
}

// A completed native fence descriptor, as eglDupNativeFenceFDANDROID exports one.
int CompletedFence() {
  HANDLE event = gesher::CreateNativeFenceEvent();
  if (event == nullptr) return -1;
  SetEvent(event);
  return gesher::ExportNativeFence(gesher::NativeFenceFromEvent(nullptr, event));
}

bool FenceOpen(int fd) { return fd >= 0 && gesher::LookupNativeFence(fd) != nullptr; }

// Runs `call` on another thread and reports whether it is still waiting after
// `settle`; the caller then lets it go and joins it with Finish.
struct Waiter {
  std::thread thread;
  std::atomic<bool> done{false};
  std::atomic<int> result{1};
  template <class Call> explicit Waiter(Call call)
      : thread([this, call] { result = call(); done = true; }) {}
  bool StillWaiting(int settle_ms = 100) {
    std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
    return !done;
  }
  int Finish() {
    thread.join();
    return result;
  }
};

void WouldBlockAndTimeout() {
  auto surface = android::sp<QueueSurface>::make(8, 8);
  ANativeWindow* window = surface.get();
  ANativeWindowBuffer *a = nullptr, *b = nullptr, *c = nullptr;
  int fence = -1;
  Check(window->dequeueBuffer(window, &a, &fence) == 0 && window->dequeueBuffer(window, &b, &fence) == 0,
        "the producer takes both initial slots");
  auto start = Clock::now();
  Check(window->dequeueBuffer(window, &c, &fence) == -EAGAIN && c == nullptr && Millis(start) < 50,
        "an app consumer's queue returns WOULD_BLOCK at once without a dequeue timeout");
  // setDequeueTimeout(negative) leaves mDequeueBufferCannotBlock as it was.
  Check(SetDequeueTimeout(window, -1) == 0, "set a negative dequeue timeout");
  start = Clock::now();
  Check(window->dequeueBuffer(window, &c, &fence) == -EAGAIN && c == nullptr && Millis(start) < 50,
        "a negative timeout keeps WOULD_BLOCK on an app consumer's queue");
  Check(SetDequeueTimeout(window, 60'000'000) == 0, "set a 60 ms dequeue timeout");
  start = Clock::now();
  Check(window->dequeueBuffer(window, &c, &fence) == -ETIMEDOUT && c == nullptr && Millis(start) >= 50,
        "with a timeout the dequeue waits for it and reports TIMED_OUT");
  ANativeWindow_Buffer cpu{};
  start = Clock::now();
  Check(surface->lock(&cpu, nullptr) == -ETIMEDOUT && Millis(start) >= 50,
        "a CPU lock waits for a slot like a dequeue");

  Check(window->setSwapInterval(window, 0) == 0, "swap interval 0 selects async mode");
  start = Clock::now();
  Check(window->dequeueBuffer(window, &c, &fence) == -EAGAIN && Millis(start) < 50,
        "async mode returns WOULD_BLOCK even with a dequeue timeout");
  Check(window->setSwapInterval(window, 1) == 0, "swap interval 1 leaves async mode");

  Check(SetDequeueTimeout(window, 5'000'000'000) == 0, "set a long dequeue timeout");
  ANativeWindowBuffer* waited = nullptr;
  Waiter waiter([&] { int f = -1; return window->dequeueBuffer(window, &waited, &f); });
  Check(waiter.StillWaiting(), "a dequeue with no free slot waits");
  auto* cancelled_pixels = a->reserved[0];
  Check(window->cancelBuffer(window, a, -1) == 0, "another thread cancels a slot");
  Check(waiter.Finish() == 0 && waited != nullptr && waited->reserved[0] == cancelled_pixels,
        "the cancelled slot goes to the waiting producer");

  // A timeout too long to add to the clock still waits, and a timeout set
  // while a producer waits does not end that wait at once.
  Check(SetDequeueTimeout(window, INT64_MAX) == 0, "set the largest dequeue timeout");
  ANativeWindowBuffer* longest = nullptr;
  Waiter unbounded([&] { int f = -1; return window->dequeueBuffer(window, &longest, &f); });
  Check(unbounded.StillWaiting(), "an INT64_MAX timeout waits instead of timing out at once");
  Check(SetDequeueTimeout(window, 3'000'000'000) == 0, "change the timeout while a producer waits");
  Check(unbounded.StillWaiting(), "the waiting producer waits again with the new timeout");
  Check(window->cancelBuffer(window, waited, -1) == 0, "return a slot to the waiter");
  Check(unbounded.Finish() == 0 && longest != nullptr, "the waiter with a changed timeout gets the slot");
  waited = longest;

  Check(SetDequeueTimeout(window, -1) == 0, "no timeout: wait as long as it takes");
  ANativeWindowBuffer* lost = nullptr;
  Waiter abandoned([&] { int f = -1; return window->dequeueBuffer(window, &lost, &f); });
  Check(abandoned.StillWaiting(), "an untimed dequeue waits");
  surface->Abandon();
  Check(abandoned.Finish() == -ENODEV && lost == nullptr, "abandonment wakes it with NO_INIT");
  Check(window->cancelBuffer(window, b, -1) == 0 && window->cancelBuffer(window, waited, -1) == 0,
        "outstanding slots still return after abandonment");
}

void ComposerAndSingleBuffer() {
  // A SurfaceView's queue (its consumer is the window composer) waits by default.
  auto surface = android::sp<QueueSurface>::make(8, 8);
  surface->SetQueuesToWindowComposer(true);
  ANativeWindow* window = surface.get();
  ANativeWindowBuffer *a = nullptr, *b = nullptr, *c = nullptr;
  int fence = -1;
  Check(window->dequeueBuffer(window, &a, &fence) == 0 && window->dequeueBuffer(window, &b, &fence) == 0,
        "composer queue: both initial slots");
  Waiter waiter([&] { int f = -1; return window->dequeueBuffer(window, &c, &f); });
  Check(waiter.StillWaiting(), "composer queue: a dequeue waits for a slot without a timeout");
  Check(window->queueBuffer(window, a, -1) == 0, "queue one slot");
  // After the first queue the negotiated limit (one dequeued buffer) applies,
  // and BufferQueue refuses a producer over it rather than waiting.
  Check(waiter.Finish() == -ENOSYS && c == nullptr,
        "a waiter over the negotiated limit after the first queue gets INVALID_OPERATION");
  Check(window->cancelBuffer(window, b, -1) == 0, "return the other slot");

  // disconnect frees the producer's slots and wakes a waiting producer; the
  // buffers it held stay valid memory, and returning them is NO_INIT.
  auto view = android::sp<QueueSurface>::make(8, 8);
  view->SetQueuesToWindowComposer(true);
  ANativeWindow* view_window = view.get();
  ANativeWindowBuffer *held_a = nullptr, *held_b = nullptr, *after = nullptr;
  Check(view_window->dequeueBuffer(view_window, &held_a, &fence) == 0 &&
            view_window->dequeueBuffer(view_window, &held_b, &fence) == 0,
        "disconnect: the producer holds both slots");
  Waiter blocked([&] { int f = -1; return view_window->dequeueBuffer(view_window, &after, &f); });
  Check(blocked.StillWaiting(), "disconnect: a third producer waits");
  Check(view_window->perform(view_window, NATIVE_WINDOW_API_DISCONNECT, NATIVE_WINDOW_API_EGL) == 0,
        "disconnect the producer");
  Check(blocked.Finish() == 0 && after != nullptr, "disconnect frees the slots and wakes the waiter");
  static_cast<uint32_t*>(held_a->reserved[0])[0] = 0xff000001;  // still writable memory
  const uint64_t frames_before = view->frames();
  Check(view_window->queueBuffer(view_window, held_a, -1) == -ENODEV && view->frames() == frames_before,
        "a buffer dequeued before the disconnect is not published (NO_INIT)");
  Check(view_window->cancelBuffer(view_window, held_b, -1) == -ENODEV,
        "cancelling a buffer dequeued before the disconnect is NO_INIT");
  Check(view_window->queueBuffer(view_window, held_a, -1) == -EINVAL, "a second return is BAD_VALUE");
  Check(view_window->cancelBuffer(view_window, after, -1) == 0, "the new producer's slot returns");

  // A single-buffer SurfaceTexture: the consumer holds the buffer until it releases it.
  auto single = android::sp<QueueSurface>::make(8, 8, true);
  ANativeWindow* one = single.get();
  ANativeWindowBuffer* buffer = nullptr;
  Check(one->dequeueBuffer(one, &buffer, &fence) == 0 && one->queueBuffer(one, buffer, -1) == 0,
        "single buffer: publish a frame");
  buffer = nullptr;
  Check(one->dequeueBuffer(one, &buffer, &fence) == -EAGAIN,
        "single buffer held by the consumer: WOULD_BLOCK without a timeout");
  Check(SetDequeueTimeout(one, 5'000'000'000) == 0, "single buffer: set a timeout");
  Waiter held([&] { int f = -1; return one->dequeueBuffer(one, &buffer, &f); });
  Check(held.StillWaiting(), "single buffer: the producer waits while the consumer holds it");
  auto latest = single->Latest();
  single->ReleaseFrame(latest ? latest->number : 0);
  Check(held.Finish() == 0 && buffer != nullptr, "the consumer's release lets the producer dequeue");
  if (buffer != nullptr) one->cancelBuffer(one, buffer, -1);
}

void Fences() {
  auto surface = android::sp<QueueSurface>::make(8, 8);
  auto other = android::sp<QueueSurface>::make(8, 8);
  ANativeWindow* window = surface.get();
  ANativeWindow* foreign_window = other.get();
  ANativeWindowBuffer *buffer = nullptr, *foreign = nullptr;
  int fence = -1;

  Check(window->dequeueBuffer(window, &buffer, &fence) == 0 && fence == -1,
        "fresh storage has no release fence");
  int acquire = CompletedFence();
  Check(FenceOpen(acquire), "export a completed native fence");
  static_cast<uint32_t*>(buffer->reserved[0])[0] = 0xff102030;
  Check(window->queueBuffer(window, buffer, acquire) == 0 && !FenceOpen(acquire),
        "queueBuffer waits for its acquire fence and closes it");
  auto latest = surface->Latest();
  Check(latest && latest->pixels[0] == 0xff102030, "the frame read after the fence is the producer's");

  Check(foreign_window->dequeueBuffer(foreign_window, &foreign, &fence) == 0, "dequeue a foreign buffer");
  int stray = CompletedFence();
  Check(window->queueBuffer(window, foreign, stray) == -EINVAL && !FenceOpen(stray),
        "a refused queue still takes and closes its fence");
  stray = CompletedFence();
  Check(window->cancelBuffer(window, foreign, stray) == -EINVAL && !FenceOpen(stray),
        "a refused cancel still takes and closes its fence");
  foreign_window->cancelBuffer(foreign_window, foreign, -1);

  // cancelBuffer's fence is the slot's release fence: the next dequeue hands it out.
  buffer = nullptr;
  Check(window->dequeueBuffer(window, &buffer, &fence) == 0, "dequeue for a cancel");
  int release = CompletedFence();
  Check(window->cancelBuffer(window, buffer, release) == 0 && FenceOpen(release),
        "cancel keeps its release fence with the storage");
  int handed = -1;
  ANativeWindowBuffer* again = nullptr;
  Check(window->dequeueBuffer(window, &again, &handed) == 0 && again == buffer && handed == release &&
            FenceOpen(handed),
        "the next dequeue of that storage returns its release fence to the producer");
  if (handed >= 0) close(handed);

  release = CompletedFence();
  Check(window->cancelBuffer(window, again, release) == 0, "cancel with a fence again");
  ANativeWindow_Buffer cpu{};
  Check(surface->lock(&cpu, nullptr) == 0 && !FenceOpen(release),
        "a CPU lock waits for the release fence and closes it");
  Check(surface->unlockAndPost() == 0, "post the CPU frame");

  buffer = nullptr;
  Check(window->dequeueBuffer(window, &buffer, &fence) == 0, "dequeue for a fenceless caller");
  release = CompletedFence();
  window->cancelBuffer(window, buffer, release);
  buffer = nullptr;
  Check(window->dequeueBuffer(window, &buffer, nullptr) == 0 && !FenceOpen(release),
        "a dequeue that takes no fence waits for it and closes it");
  release = CompletedFence();
  window->cancelBuffer(window, buffer, release);
  surface->Abandon();
  Check(!FenceOpen(release), "abandonment closes the fence kept with the idle storage");

  auto dropped = android::sp<QueueSurface>::make(8, 8);
  ANativeWindow* dropped_window = dropped.get();
  buffer = nullptr;
  dropped_window->dequeueBuffer(dropped_window, &buffer, &fence);
  release = CompletedFence();
  dropped_window->cancelBuffer(dropped_window, buffer, release);
  dropped = nullptr;
  Check(!FenceOpen(release), "destroying the queue closes a kept release fence");
}

// Several producers dequeue, write a pattern into the whole buffer, then
// queue or cancel it, or draw through the CPU lock; a consumer reads every
// frame. A frame mixing two patterns would be a buffer written while read,
// or one storage handed to two producers at once.
void ConcurrentChurn() {
  constexpr int kSize = 64, kProducers = 4, kIterations = 400;
  const size_t baseline = accounting::live;
  std::weak_ptr<const gesher::media::SurfaceFrame> last_weak;
  std::atomic<uint64_t> queued{0}, notified{0}, torn{0}, foreign_pattern{0}, regressions{0},
      double_owned{0}, unexpected{0};
  {
    auto surface = android::sp<QueueSurface>::make(kSize, kSize);
    ANativeWindow* window = surface.get();
    surface->SetListener([&] { ++notified; });
    Check(window->perform(window, NATIVE_WINDOW_SET_BUFFER_COUNT, 3) == 0, "allow two dequeued buffers");
    Check(SetDequeueTimeout(window, 2'000'000'000) == 0, "producers wait for slots");
    std::mutex owned_mutex;
    std::set<void*> owned;
    std::atomic<bool> stop{false};
    std::thread consumer([&] {
      uint64_t last = 0;
      while (!stop) {
        auto frame = surface->Latest();
        if (!frame) { std::this_thread::yield(); continue; }
        const uint32_t pattern = frame->pixels[0];
        if (!std::all_of(frame->pixels.begin(), frame->pixels.end(),
                         [pattern](uint32_t p) { return p == pattern; })) ++torn;
        if ((pattern >> 24) == 0 || (pattern >> 24) > kProducers) ++foreign_pattern;
        if (frame->number < last) ++regressions;
        last = frame->number;
      }
    });
    std::vector<std::thread> producers;
    for (int id = 1; id <= kProducers; ++id) {
      producers.emplace_back([&, id] {
        for (int n = 0; n < kIterations; ++n) {
          const uint32_t pattern = (static_cast<uint32_t>(id) << 24) | static_cast<uint32_t>(n + 1);
          if (n % 5 == 4) {
            ANativeWindow_Buffer cpu{};
            const int status = surface->lock(&cpu, nullptr);
            if (status == -ENOSYS || status == -ETIMEDOUT) { std::this_thread::yield(); continue; }
            if (status != 0) { ++unexpected; continue; }
            std::fill_n(static_cast<uint32_t*>(cpu.bits), static_cast<size_t>(cpu.stride) * cpu.height,
                        pattern);
            if (surface->unlockAndPost() == 0) ++queued; else ++unexpected;
            continue;
          }
          ANativeWindowBuffer* buffer = nullptr;
          int fence = -1;
          const int status = window->dequeueBuffer(window, &buffer, &fence);
          // Over the negotiated limit BufferQueue refuses at once; try again.
          if (status == -ENOSYS || status == -ETIMEDOUT) { std::this_thread::yield(); continue; }
          if (status != 0 || buffer == nullptr) { ++unexpected; continue; }
          if (fence >= 0) close(fence);
          {
            std::lock_guard<std::mutex> lock(owned_mutex);
            if (!owned.insert(buffer->reserved[0]).second) ++double_owned;
          }
          auto* pixels = static_cast<uint32_t*>(buffer->reserved[0]);
          for (int i = 0; i < buffer->stride * buffer->height; ++i) {
            pixels[i] = pattern;
            if ((i & 1023) == 0) std::this_thread::yield();  // widen any race window
          }
          {
            std::lock_guard<std::mutex> lock(owned_mutex);
            owned.erase(buffer->reserved[0]);
          }
          const bool cancel = n % 3 == 2;
          const int returned = cancel ? window->cancelBuffer(window, buffer, n % 2 ? CompletedFence() : -1)
                                      : window->queueBuffer(window, buffer, n % 2 ? CompletedFence() : -1);
          if (returned != 0) ++unexpected;
          else if (!cancel) ++queued;
        }
      });
    }
    for (auto& producer : producers) producer.join();
    stop = true;
    consumer.join();
    Check(torn == 0, "no frame mixes two producers' writes (no tearing)");
    Check(foreign_pattern == 0, "every frame holds a pattern a producer queued");
    Check(regressions == 0, "frame numbers never go back");
    Check(double_owned == 0, "no storage is handed to two producers at once");
    Check(unexpected == 0, "dequeue, queue, cancel and CPU lock report only Android's statuses");
    Check(queued > 0 && surface->frames() == queued && notified == queued,
          "each queued frame is published once and notified once");
    last_weak = surface->Latest();
    surface->Abandon();
  }
  Check(last_weak.expired(), "no frame outlives the queue and its readers");
  Check(accounting::live == baseline, "abandonment and destruction free every slot's pixels");
}
}  // namespace

int main() {
  WouldBlockAndTimeout();
  ComposerAndSingleBuffer();
  Fences();
  ConcurrentChurn();
  std::printf("buffer queue contracts: %d checks, %d failures\n", checks.load(), failures.load());
  return failures != 0;
}
