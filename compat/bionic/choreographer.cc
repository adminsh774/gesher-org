// gesher: libandroid's AChoreographer for an app's ELF libraries
// (docs/native-libs.md, "NativeActivity"; ADR 0032; roadmap #56 G07).
//
// On Android a thread's AChoreographer (frameworks/native/libs/nativedisplay)
// gets vsync events from SurfaceFlinger through a DisplayEventReceiver on the
// thread's Looper. Here the vsync is that of the monitor showing the app's
// window, from Windows (display_timing.h: the DXGI output's vertical blank at the
// refresh rate Windows reports, a timer on that rate when there is no vertical
// blank to wait for). Each thread's choreographer is a MessageHandler on that
// thread's Looper (ALooper_prepare's, or Java's on the main thread); without a
// Looper it runs its callbacks on a thread of its own. Callbacks are System V
// functions of loaded code.
//
//  - postFrameCallback(64)/postFrameCallbackDelayed(64): the callback runs at the
//    first vsync at or after the delay, with that vsync's time;
//  - postVsyncCallback: with an AChoreographerFrameCallbackData of the vsync's
//    frame timelines (display_timing.h: ids, deadlines, expected presentation);
//  - registerRefreshRateCallback: told the monitor's period once after it is
//    registered, then again each time the period changes (the window moved to
//    another monitor, or the mode changed), on the choreographer's thread.
//
// A vsync is requested only while callbacks are due, as Android's choreographer
// requests the next vsync: with no callbacks posted no vsync is waited for.

#include "display_timing.h"
#include "jni_bridge.h"
#include "shim_internal.h"

#include <gesher/bionic_shim.h>

#include <utils/Looper.h>
#include <utils/Timers.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace gesher::bionic {
namespace {

using android::Looper;
using android::sp;

using SysvFrameCallback = void(BIONIC_SYSV*)(int64_t frameTimeNanos, void* data);
// AChoreographerFrameCallbackData* first.
using SysvVsyncCallback = void(BIONIC_SYSV*)(const void* callbackData, void* data);
using SysvRefreshRateCallback = void(BIONIC_SYSV*)(int64_t vsyncPeriodNanos, void* data);

// What AChoreographerFrameCallbackData_* read.
struct FrameCallbackData {
  int64_t frame_time;
  FrameTimeline timelines[kFrameTimelines];
};

class Choreographer : public android::MessageHandler, public VsyncReceiver {
 public:
  explicit Choreographer(const sp<Looper>& looper) : looper_(looper) {
    if (looper_ == nullptr) {
      timer_thread_ = std::thread([this] { TimerLoop(); });
    }
  }

  ~Choreographer() override {
    VsyncSource::Get().Forget(this);
    {
      std::unique_lock<std::mutex> l(lock_);
      stopped_ = true;
      cv_.notify_all();
    }
    if (timer_thread_.joinable()) {
      timer_thread_.join();
    }
  }

  void post(bool vsync, void* fn, void* data, nsecs_t delay) {
    nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    std::unique_lock<std::mutex> _l(lock_);
    callbacks_.push_back({vsync, fn, data, now + std::max<nsecs_t>(delay, 0)});
    scheduleLocked();
  }

  void addRefreshRateCallback(void* fn, void* data) {
    bool first;
    {
      std::unique_lock<std::mutex> _l(lock_);
      for (const auto& r : refresh_) {
        if (r.fn == fn && r.data == data) return;
      }
      first = refresh_.empty();
      refresh_.push_back({fn, data, false});
    }
    // As AOSP's: the callback hears the current period once, then each change.
    if (first) VsyncSource::Get().WatchRefreshPeriod(this, true);
    const int64_t period = VsyncSource::Get().CurrentPeriod();
    std::unique_lock<std::mutex> _l(lock_);
    if (reported_period_ == 0) reported_period_ = period;
    signalRefreshLocked();
  }

  void removeRefreshRateCallback(void* fn, void* data) {
    bool last;
    {
      std::unique_lock<std::mutex> _l(lock_);
      auto same = [&](const Refresh& r) { return r.fn == fn && r.data == data; };
      size_t before = refresh_.size();
      refresh_.erase(std::remove_if(refresh_.begin(), refresh_.end(), same), refresh_.end());
      last = before > 0 && refresh_.empty();
    }
    if (last) VsyncSource::Get().WatchRefreshPeriod(this, false);
  }

  // VsyncReceiver, on the vsync thread.
  void OnVsync(const VsyncEvent& event) override {
    std::unique_lock<std::mutex> _l(lock_);
    vsync_requested_ = false;
    event_ = event;
    has_event_ = true;
    if (looper_ != nullptr) {
      looper_->sendMessage(sp<android::MessageHandler>::fromExisting(this), android::Message(kFrame));
    }
    cv_.notify_all();
  }

  void OnRefreshPeriod(int64_t period) override {
    std::unique_lock<std::mutex> _l(lock_);
    if (period == reported_period_) return;
    reported_period_ = period;
    for (auto& r : refresh_) r.told = false;
    signalRefreshLocked();
  }

  void handleMessage(const android::Message& message) override {
    EnterLoadedCode();
    if (message.what == kRefresh) {
      deliverRefresh();
      return;
    }
    if (message.what == kWake) {
      std::unique_lock<std::mutex> _l(lock_);
      wake_scheduled_ = 0;
      scheduleLocked();
      return;
    }
    VsyncEvent event;
    {
      std::unique_lock<std::mutex> _l(lock_);
      if (!has_event_) return;
      event = event_;
      has_event_ = false;
    }
    dispatchFrame(event);
  }

 private:
  static constexpr int kFrame = 1;
  static constexpr int kRefresh = 2;
  static constexpr int kWake = 3;

  struct Callback {
    bool vsync;
    void* fn;
    void* data;
    nsecs_t due;
  };
  struct Refresh {
    void* fn;
    void* data;
    bool told;
  };

  void signalRefreshLocked() {
    if (looper_ != nullptr) {
      looper_->sendMessage(sp<android::MessageHandler>::fromExisting(this), android::Message(kRefresh));
    }
    cv_.notify_all();
  }

  bool refreshPendingLocked() const {
    for (const auto& r : refresh_) {
      if (!r.told) return true;
    }
    return false;
  }

  void deliverRefresh() {
    std::vector<std::pair<void*, void*>> tell;
    int64_t period;
    {
      std::unique_lock<std::mutex> _l(lock_);
      period = reported_period_;
      for (auto& r : refresh_) {
        if (!r.told) {
          r.told = true;
          tell.emplace_back(r.fn, r.data);
        }
      }
    }
    for (const auto& r : tell) reinterpret_cast<SysvRefreshRateCallback>(r.first)(period, r.second);
  }

  // Runs the callbacks due by this vsync, with its time and timelines.
  void dispatchFrame(const VsyncEvent& event) {
    nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    std::vector<Callback> due;
    {
      std::unique_lock<std::mutex> _l(lock_);
      auto split = std::stable_partition(callbacks_.begin(), callbacks_.end(),
                                         [&](const Callback& c) { return c.due > now; });
      due.assign(split, callbacks_.end());
      callbacks_.erase(split, callbacks_.end());
    }
    if (!due.empty()) {
      FrameCallbackData frame{};
      frame.frame_time = event.time;
      BuildFrameTimelines(event.time, event.id, event.period, frame.timelines);
      for (const Callback& c : due) {
        if (c.vsync) {
          reinterpret_cast<SysvVsyncCallback>(c.fn)(&frame, c.data);
        } else {
          reinterpret_cast<SysvFrameCallback>(c.fn)(event.time, c.data);
        }
      }
    }
    std::unique_lock<std::mutex> _l(lock_);
    scheduleLocked();  // callbacks posted meanwhile, or delayed ones
  }

  // Requests a vsync when a callback is due, or wakes when the first delayed one is.
  void scheduleLocked() {
    if (callbacks_.empty()) return;
    nsecs_t first = callbacks_.front().due;
    for (const Callback& c : callbacks_) first = std::min(first, c.due);
    nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
    if (first <= now) {
      if (!vsync_requested_) {
        vsync_requested_ = true;
        VsyncSource::Get().RequestVsync(this);
      }
      return;
    }
    if (looper_ != nullptr) {
      if (wake_scheduled_ == 0 || wake_scheduled_ > first) {
        sp<android::MessageHandler> self = sp<android::MessageHandler>::fromExisting(this);
        if (wake_scheduled_ != 0) looper_->removeMessages(self, kWake);
        wake_scheduled_ = first;
        looper_->sendMessageAtTime(first, self, android::Message(kWake));
      }
    } else {
      cv_.notify_all();
    }
  }

  // A thread without a Looper: its callbacks run on this thread.
  void TimerLoop() {
    std::unique_lock<std::mutex> l(lock_);
    while (!stopped_) {
      if (refreshPendingLocked()) {
        l.unlock();
        EnterLoadedCode();
        deliverRefresh();
        l.lock();
        continue;
      }
      if (has_event_) {
        VsyncEvent event = event_;
        has_event_ = false;
        l.unlock();
        EnterLoadedCode();
        dispatchFrame(event);
        l.lock();
        continue;
      }
      if (callbacks_.empty() || vsync_requested_) {
        cv_.wait(l);
        continue;
      }
      nsecs_t first = callbacks_.front().due;
      for (const Callback& c : callbacks_) first = std::min(first, c.due);
      nsecs_t now = systemTime(SYSTEM_TIME_MONOTONIC);
      if (now < first) {
        cv_.wait_for(l, std::chrono::nanoseconds(first - now));
        continue;
      }
      scheduleLocked();
    }
  }

  sp<Looper> looper_;
  std::mutex lock_;
  std::condition_variable cv_;
  std::thread timer_thread_;
  bool stopped_ = false;
  std::vector<Callback> callbacks_;
  std::vector<Refresh> refresh_;
  int64_t reported_period_ = 0;
  bool vsync_requested_ = false;
  bool has_event_ = false;
  VsyncEvent event_{};
  nsecs_t wake_scheduled_ = 0;
};

// One per thread, as AOSP's (a thread_local), for as long as the thread lives.
thread_local Choreographer* t_choreographer = nullptr;

Choreographer* C(void* choreographer) { return static_cast<Choreographer*>(choreographer); }

void* BIONIC_SYSV GetInstance() {
  if (t_choreographer == nullptr) {
    sp<Looper> looper = Looper::getForThread();
    t_choreographer = new Choreographer(looper);
    t_choreographer->incStrong(&t_choreographer);
  }
  return t_choreographer;
}

void BIONIC_SYSV PostFrameCallback(void* c, void* cb, void* data) {
  if (c == nullptr) c = GetInstance();
  if (c != nullptr) C(c)->post(false, cb, data, 0);
}
void BIONIC_SYSV PostFrameCallbackDelayed(void* c, void* cb, void* data, int64_t delayMillis) {
  if (c == nullptr) c = GetInstance();
  if (c != nullptr) C(c)->post(false, cb, data, ms2ns(delayMillis));
}
void BIONIC_SYSV PostFrameCallbackDelayed64(void* c, void* cb, void* data, uint32_t delayMillis) {
  if (c == nullptr) c = GetInstance();
  if (c != nullptr) C(c)->post(false, cb, data, ms2ns(static_cast<nsecs_t>(delayMillis)));
}
void BIONIC_SYSV PostVsyncCallback(void* c, void* cb, void* data) {
  if (c == nullptr) c = GetInstance();
  if (c != nullptr) C(c)->post(true, cb, data, 0);
}
void BIONIC_SYSV RegisterRefreshRateCallback(void* c, void* cb, void* data) {
  if (c == nullptr) c = GetInstance();
  if (c != nullptr) C(c)->addRefreshRateCallback(cb, data);
}
void BIONIC_SYSV UnregisterRefreshRateCallback(void* c, void* cb, void* data) {
  if (c != nullptr) C(c)->removeRefreshRateCallback(cb, data);
}

const FrameCallbackData* D(const void* d) { return static_cast<const FrameCallbackData*>(d); }
// AOSP aborts on an index out of range; return the last timeline's value instead
// of reading past the data.
size_t I(size_t index) { return std::min(index, kFrameTimelines - 1); }
int64_t BIONIC_SYSV DataGetFrameTimeNanos(const void* d) { return D(d)->frame_time; }
size_t BIONIC_SYSV DataGetFrameTimelinesLength(const void*) { return kFrameTimelines; }
size_t BIONIC_SYSV DataGetPreferredFrameTimelineIndex(const void*) { return 0; }
int64_t BIONIC_SYSV DataGetFrameTimelineVsyncId(const void* d, size_t i) { return D(d)->timelines[I(i)].vsync_id; }
int64_t BIONIC_SYSV DataGetFrameTimelineExpectedPresentationTimeNanos(const void* d, size_t i) {
  return D(d)->timelines[I(i)].expected_presentation;
}
int64_t BIONIC_SYSV DataGetFrameTimelineDeadlineNanos(const void* d, size_t i) {
  return D(d)->timelines[I(i)].deadline;
}

void Register() {
  struct Entry {
    const char* name;
    void* fn;
  };
#define E(name, fn) {name, reinterpret_cast<void*>(&fn)}
  static const Entry kEntries[] = {
      E("AChoreographer_getInstance", GetInstance),
      // `long` frame times are 64-bit on LP64 bionic: the 64 forms are the same.
      E("AChoreographer_postFrameCallback", PostFrameCallback),
      E("AChoreographer_postFrameCallback64", PostFrameCallback),
      E("AChoreographer_postFrameCallbackDelayed", PostFrameCallbackDelayed),
      E("AChoreographer_postFrameCallbackDelayed64", PostFrameCallbackDelayed64),
      E("AChoreographer_postVsyncCallback", PostVsyncCallback),
      E("AChoreographer_registerRefreshRateCallback", RegisterRefreshRateCallback),
      E("AChoreographer_unregisterRefreshRateCallback", UnregisterRefreshRateCallback),
      E("AChoreographerFrameCallbackData_getFrameTimeNanos", DataGetFrameTimeNanos),
      E("AChoreographerFrameCallbackData_getFrameTimelinesLength", DataGetFrameTimelinesLength),
      E("AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex",
        DataGetPreferredFrameTimelineIndex),
      E("AChoreographerFrameCallbackData_getFrameTimelineVsyncId", DataGetFrameTimelineVsyncId),
      E("AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos",
        DataGetFrameTimelineExpectedPresentationTimeNanos),
      E("AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos",
        DataGetFrameTimelineDeadlineNanos),
  };
#undef E
  for (const Entry& e : kEntries) AddBionicSymbol(e.name, e.fn);
}

[[maybe_unused]] const bool g_registered = (Register(), true);

}  // namespace
}  // namespace gesher::bionic
