// gesher-base: system resume notifications on Darwin, via IOKit power
// management (resolved at runtime so gesher-base needs no IOKit link).
// A dedicated thread runs the notification port's run loop; observers
// are called on kIOMessageSystemHasPoweredOn. If IOKit is unavailable,
// Start fails with ENOSYS and callers must not promise BOOTTIME wakeups.
#include <errno.h>
#include <stdint.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "host_libc.h"

#include <gesher/resume.h>

namespace gesher {

struct ResumeObserver {
  std::mutex mutex;
  void (*callback)(void*) = nullptr;
  void* context = nullptr;
  bool active = false;
};

namespace {

constexpr uint32_t kIoMessageSystemHasPoweredOn = 0xe0000300;
[[maybe_unused]] constexpr uint32_t kIoMessageSystemWillSleep = 0xe0000280;

std::mutex g_mutex;
std::vector<std::shared_ptr<ResumeObserver>> g_observers;
std::atomic<bool> g_started{false};
void* g_connect = nullptr;
void* g_port = nullptr;
uint32_t g_notifier = 0;

using IoPmRegisterFn = void* (*)(void*, void**, void (*)(void*, void*, uint32_t, void*),
                                  uint32_t*);
using IoNotificationPortGetRunLoopSourceFn = void* (*)(void*);
using CfRunLoopGetCurrentFn = void* (*)();
using CfRunLoopAddSourceFn = void (*)(void*, void*, void*);
using CfRunLoopRunFn = void (*)();
using IoAllowPowerChangeFn = int (*)(void*, void*);

extern "C" void PowerCallback(void*, void*, uint32_t message_type, void* message_argument) {
  if (message_type == kIoMessageSystemHasPoweredOn) {
    std::vector<std::shared_ptr<ResumeObserver>> observers;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      observers = g_observers;
    }
    for (auto& observer : observers) {
      std::lock_guard<std::mutex> lock(observer->mutex);
      if (observer->active && observer->callback != nullptr) {
        observer->callback(observer->context);
      }
    }
  }
  if (g_connect != nullptr) {
    static IoAllowPowerChangeFn allow = host::Resolve<IoAllowPowerChangeFn>("IOAllowPowerChange");
    if (allow != nullptr) allow(g_connect, message_argument);
  }
}

bool StartPowerThread() {
  bool expected = false;
  if (!g_started.compare_exchange_strong(expected, true)) return true;
  auto register_fn = host::Resolve<IoPmRegisterFn>("IOPMRegisterForSystemPower");
  auto source_fn =
      host::Resolve<IoNotificationPortGetRunLoopSourceFn>("IONotificationPortGetRunLoopSource");
  auto current_fn = host::Resolve<CfRunLoopGetCurrentFn>("CFRunLoopGetCurrent");
  auto add_fn = host::Resolve<CfRunLoopAddSourceFn>("CFRunLoopAddSource");
  auto run_fn = host::Resolve<CfRunLoopRunFn>("CFRunLoopRun");
  if (register_fn == nullptr || source_fn == nullptr || current_fn == nullptr ||
      add_fn == nullptr || run_fn == nullptr) {
    g_started.store(false);
    return false;
  }
  std::thread([register_fn, source_fn, current_fn, add_fn, run_fn] {
    g_connect = register_fn(nullptr, &g_port, PowerCallback, &g_notifier);
    if (g_connect == nullptr) {
      g_started.store(false);
      return;
    }
    void* source = source_fn(g_port);
    // kCFRunLoopDefaultMode is a CFStringRef global in CoreFoundation.
    auto mode = host::Resolve<void**>("kCFRunLoopDefaultMode");
    add_fn(current_fn(), source, mode != nullptr ? *mode : nullptr);
    run_fn();
  }).detach();
  return true;
}

}  // namespace

ResumeSubscription::~ResumeSubscription() { Reset(); }

int ResumeSubscription::Start(void (*callback)(void*), void* context) {
  if (callback == nullptr) return EINVAL;
  if (!StartPowerThread()) return ENOSYS;
  auto observer = std::make_shared<ResumeObserver>();
  observer->callback = callback;
  observer->context = context;
  observer->active = true;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_observers.push_back(observer);
  }
  observer_ = observer;
  return 0;
}

void ResumeSubscription::Reset() {
  if (observer_ == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(observer_->mutex);
    observer_->active = false;
    observer_->callback = nullptr;
    observer_->context = nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<std::shared_ptr<ResumeObserver>> kept;
    for (auto& observer : g_observers) {
      if (observer != observer_) kept.push_back(observer);
    }
    g_observers = kept;
  }
  observer_.reset();
}

}  // namespace gesher
