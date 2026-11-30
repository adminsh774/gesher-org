// gesher: the Windows vsync source and refresh rate (display_timing.h).
//
// QueryDisplayConfig and EnumDisplaySettingsW need GDI declarations. Enable them
// only in this translation unit, before the first Windows include.
#undef NOGDI
#include <windows.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <gesher/builtin_library.h>
#include <jni.h>
#include <nativehelper/jni_macros.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "display_refresh_hook.h"
#include "display_timing.h"

namespace gesher::bionic {
namespace {

// Documented application-visible fallback, only when Windows reports no rate.
constexpr int64_t kDefaultPeriod = 16666667;

int64_t Now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<int64_t>(t.tv_sec) * 1000000000LL + t.tv_nsec;
}

bool IsGesherWindow(HWND window) {
  wchar_t name[32];
  return window != nullptr && GetClassNameW(window, name, 32) > 0 && std::wcscmp(name, L"GesherWindow") == 0;
}

// What a process's windows show: the monitor of its foreground window, else of a
// visible one; whether one is visible (not minimized, not hidden); whether any exists.
struct ProcessDisplay {
  HWND window = nullptr;   // the chosen window: foreground, else a non-minimized visible one
  HMONITOR monitor = nullptr;
  bool exists = false;
  bool visible = false;
  bool minimized = false;  // windows exist and every one is minimized
};

struct WindowSearch {
  DWORD process;
  HWND visible;
  bool exists;
  bool restored;  // a window that is not minimized (shown yet or not)
};

BOOL CALLBACK FindWindowOfProcess(HWND window, LPARAM parameter) {
  auto* search = reinterpret_cast<WindowSearch*>(parameter);
  DWORD owner = 0;
  GetWindowThreadProcessId(window, &owner);
  if (owner != search->process || !IsGesherWindow(window)) return TRUE;
  search->exists = true;
  if (!IsIconic(window)) search->restored = true;
  if (IsWindowVisible(window) && !IsIconic(window)) {
    search->visible = window;
    return FALSE;
  }
  return TRUE;
}

ProcessDisplay QueryProcess(DWORD process) {
  ProcessDisplay result;
  HWND window = GetForegroundWindow();
  DWORD owner = 0;
  if (window != nullptr) GetWindowThreadProcessId(window, &owner);
  if (owner == process && IsGesherWindow(window) && IsWindowVisible(window) && !IsIconic(window)) {
    result.exists = result.visible = true;
  } else {
    WindowSearch search{process, nullptr, false, false};
    EnumWindows(FindWindowOfProcess, reinterpret_cast<LPARAM>(&search));
    window = search.visible;
    result.exists = search.exists;
    result.visible = window != nullptr;
    result.minimized = search.exists && !search.restored;
  }
  result.window = window;
  if (window != nullptr) {
    result.monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
  } else {
    const POINT origin{0, 0};
    result.monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  }
  return result;
}

// The refresh period Windows reports for the monitor: QueryDisplayConfig's exact
// rational rate (59.94 Hz stays 59.94), else EnumDisplaySettings' integer rate.
int64_t MonitorPeriod(HMONITOR monitor, RefreshSource* source) {
  *source = RefreshSource::kDefault;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) return kDefaultPeriod;
  UINT32 paths = 0, modes = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes) == ERROR_SUCCESS && paths > 0) {
    std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr) ==
        ERROR_SUCCESS) {
      for (UINT32 i = 0; i < paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        name.header.size = sizeof(name);
        name.header.adapterId = path[i].sourceInfo.adapterId;
        name.header.id = path[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(name.viewGdiDeviceName, info.szDevice) != 0) continue;
        const auto& rate = path[i].targetInfo.refreshRate;
        const int64_t period = PeriodFromRate(rate.Numerator, rate.Denominator);
        if (period > 0) {
          *source = RefreshSource::kDisplayConfig;
          return period;
        }
      }
    }
  }
  DEVMODEW settings{};
  settings.dmSize = sizeof(settings);
  if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &settings) &&
      settings.dmDisplayFrequency > 1) {
    *source = RefreshSource::kDisplaySettings;
    return PeriodFromRate(settings.dmDisplayFrequency, 1);
  }
  return kDefaultPeriod;
}

using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);

// The DXGI output of a monitor, for its vertical blank.
IDXGIOutput* OutputFor(HMONITOR monitor) {
  static HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto create = dxgi ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1"))
                            : nullptr;
  if (create == nullptr || monitor == nullptr) return nullptr;
  IDXGIFactory1* factory = nullptr;
  if (FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
  IDXGIOutput* found = nullptr;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT a = 0; found == nullptr && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
    IDXGIOutput* output = nullptr;
    for (UINT o = 0; found == nullptr && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
      DXGI_OUTPUT_DESC desc{};
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop && desc.Monitor == monitor) {
        found = output;
      } else {
        output->Release();
      }
    }
    adapter->Release();
  }
  factory->Release();
  return found;
}

// Sleeps until a CLOCK_MONOTONIC time with a high-resolution waitable timer
// (the default timer granularity is far coarser than a refresh period).
void SleepUntil(int64_t deadline) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
  thread_local HANDLE timer =
      CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  for (;;) {
    const int64_t remaining = deadline - Now();
    if (remaining <= 0) return;
    if (timer != nullptr) {
      LARGE_INTEGER due;
      due.QuadPart = -std::max<int64_t>(1, remaining / 100);  // relative, 100 ns units
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
        continue;
      }
    }
    std::this_thread::sleep_for(std::chrono::nanoseconds(remaining));
  }
}

// The vertical blank's own time, when the desktop compositor reports one that the
// wait just returned from: DwmGetCompositionTimingInfo's qpcVBlank converted to
// CLOCK_MONOTONIC. Otherwise the wake-up time. Never later than `woke`.
int64_t VblankTime(int64_t woke) {
  using TimingFn = HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*);
  static HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto timing =
      dwm ? reinterpret_cast<TimingFn>(GetProcAddress(dwm, "DwmGetCompositionTimingInfo")) : nullptr;
  if (timing == nullptr) return woke;
  DWM_TIMING_INFO info{};
  info.cbSize = sizeof(info);
  LARGE_INTEGER counter, frequency;
  if (FAILED(timing(nullptr, &info)) || !QueryPerformanceCounter(&counter) ||
      !QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
    return woke;
  }
  const int64_t age_ticks = counter.QuadPart - static_cast<int64_t>(info.qpcVBlank);
  if (age_ticks < 0) return woke;
  const int64_t age = age_ticks * 1000000000LL / frequency.QuadPart;
  const int64_t time = Now() - age;
  // Only the vertical blank the wait returned from (within 2 ms before waking).
  return time <= woke && woke - time <= 2000000 ? time : woke;
}

// Keeps this process's monitor, period and visibility current, from a hidden
// window's WM_DISPLAYCHANGE / WM_SETTINGCHANGE and from window events of Gesher
// windows (moved, shown, hidden, minimized, restored), coalesced over 100 ms. It
// also keeps a generation that changes when the period shown to any process's
// window changes, for the system server's display listeners.
class DisplayWatcher {
 public:
  static DisplayWatcher& Get() {
    static auto* watcher = new DisplayWatcher;  // process lifetime
    watcher->Start();
    return *watcher;
  }

  struct State {
    HMONITOR monitor = nullptr;
    int64_t period = 0;
    bool suspended = false;  // windows exist and every one is minimized
  };

  State Current() {
    std::unique_lock<std::mutex> l(lock_);
    ready_.wait(l, [this] { return initialized_; });
    return state_;
  }

  // Blocks until the generation differs from `seen` or the timeout; returns it.
  int64_t WaitChange(int64_t seen, int timeout_ms) {
    std::unique_lock<std::mutex> l(lock_);
    ready_.wait(l, [this] { return initialized_; });
    changed_.wait_for(l, std::chrono::milliseconds(timeout_ms), [&] { return generation_ != seen; });
    return generation_;
  }

  // The period shown to a process's window, from the cache the window events keep
  // (the system server answers display queries for app processes from it).
  //
  // Another process's window can move without any event this process hooks
  // (Win+Shift+Arrow, Snap, SetWindowPos produce only location changes), so each
  // call checks MonitorFromWindow on the cached window and re-reads the mode only
  // when the monitor changed; a detected change also tells the display listeners.
  // Limit: such a move is noticed at the next query for that process, so its
  // listeners hear about it then, not at the move itself.
  int64_t PeriodOf(DWORD process) {
    if (process == GetCurrentProcessId()) return Current().period;
    FollowOthers();
    Shown entry;
    bool cached = false;
    {
      std::unique_lock<std::mutex> l(lock_);
      ready_.wait(l, [this] { return initialized_; });
      auto it = cache_.find(process);
      if (it != cache_.end()) {
        entry = it->second;
        cached = true;
      }
    }
    DWORD owner = 0;
    if (cached && entry.window != nullptr && IsWindow(entry.window) &&
        GetWindowThreadProcessId(entry.window, &owner) && owner == process &&
        IsWindowVisible(entry.window) && !IsIconic(entry.window)) {
      const HMONITOR monitor = MonitorFromWindow(entry.window, MONITOR_DEFAULTTOPRIMARY);
      if (monitor == entry.monitor) return entry.period;
      entry.monitor = monitor;
      entry.period = PeriodForMonitor(monitor);
    } else {
      const ProcessDisplay display = QueryProcess(process);
      entry = Shown{display.window, display.monitor, PeriodForMonitor(display.monitor)};
    }
    std::lock_guard<std::mutex> l(lock_);
    cache_[process] = entry;
    // A process without a visible window is not followed (no needless wake-ups).
    if (entry.window == nullptr) return entry.period;
    auto it = shown_.find(process);
    if (it == shown_.end() || it->second != entry.period) {
      const bool changed = it != shown_.end();
      shown_[process] = entry.period;
      if (changed) {
        ++generation_;
        changed_.notify_all();
      }
    }
    return entry.period;
  }

  void SetListener(void (*listener)(const State& before, const State& after)) {
    std::lock_guard<std::mutex> l(lock_);
    listener_ = listener;
  }

 private:
  void Start() {
    std::call_once(started_, [this] { std::thread([this] { Loop(); }).detach(); });
  }

  // Only a process that answers for others (the system server's display service)
  // hooks other processes' windows, and only for low-rate events: moves that end,
  // minimize/restore, show/hide. This process's own moves are followed through
  // its own location changes.
  void FollowOthers() {
    std::call_once(follow_, [this] {
      std::unique_lock<std::mutex> l(lock_);
      ready_.wait(l, [this] { return initialized_; });
      following_.store(true, std::memory_order_release);
      if (window_ != nullptr) PostMessageW(window_, kFollowOthers, 0, 0);
    });
  }
  static constexpr UINT kFollowOthers = WM_APP + 1;

  static void CALLBACK OnEvent(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (object != OBJID_WINDOW || child != CHILDID_SELF || !IsGesherWindow(window)) return;
    DisplayWatcher& self = *instance_;
    if (self.window_ != nullptr) SetTimer(self.window_, 1, 100, nullptr);
  }

  static LRESULT CALLBACK OnMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_DISPLAYCHANGE || message == WM_SETTINGCHANGE) {
      SetTimer(window, 1, 100, nullptr);
      return 0;
    }
    if (message == kFollowOthers) {
      const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
      SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, OnEvent, 0, 0, flags);
      SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnEvent, 0, 0, flags);
      SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, OnEvent, 0, 0, flags);
      return 0;
    }
    if (message == WM_TIMER && wparam == 1) {
      KillTimer(window, 1);
      instance_->Recompute();
      return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
  }

  void Recompute() {
    const ProcessDisplay self = QueryProcess(GetCurrentProcessId());
    State next;
    next.monitor = self.monitor;
    next.period = PeriodForMonitor(self.monitor);
    // Only minimized windows stop vsync: a window not shown yet (before its first
    // frame) must still get vsync, or a redraw waiting for a frame never completes.
    next.suspended = self.minimized;
    // What every process's window is shown at, for listeners of other processes.
    std::map<DWORD, int64_t> shown;
    std::map<DWORD, Shown> windows;
    if (following_.load(std::memory_order_acquire)) {
      std::map<DWORD, bool> owners;
      EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
        if (!IsGesherWindow(window) || !IsWindowVisible(window)) return TRUE;
        DWORD owner = 0;
        GetWindowThreadProcessId(window, &owner);
        (*reinterpret_cast<std::map<DWORD, bool>*>(parameter))[owner] = true;
        return TRUE;
      }, reinterpret_cast<LPARAM>(&owners));
      std::map<HMONITOR, int64_t> periods;
      for (const auto& owner : owners) {
        // The same window choice as for this process: QueryProcess.
        const ProcessDisplay display = QueryProcess(owner.first);
        if (!periods.count(display.monitor)) periods[display.monitor] = PeriodForMonitor(display.monitor);
        shown[owner.first] = periods[display.monitor];
        windows[owner.first] = Shown{display.window, display.monitor, periods[display.monitor]};
      }
    }
    State before;
    void (*listener)(const State&, const State&);
    {
      std::lock_guard<std::mutex> l(lock_);
      before = state_;
      state_ = next;
      cache_ = std::move(windows);  // a display change or event re-reads every mode
      // This process's own rate is always part of what listeners follow, so a
      // single-process app's display listeners hear its window move to another rate.
      shown[GetCurrentProcessId()] = next.period;
      if (shown != shown_ || !initialized_) {
        shown_ = std::move(shown);
        ++generation_;
        changed_.notify_all();
      }
      initialized_ = true;
      ready_.notify_all();
      listener = listener_;
    }
    if (listener != nullptr) listener(before, next);
  }

  void Loop() {
    instance_ = this;
    HINSTANCE module = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.lpfnWndProc = OnMessage;
    cls.hInstance = module;
    cls.lpszClassName = L"GesherDisplayWatcher";
    RegisterClassW(&cls);
    // A hidden top-level window: message-only windows get no WM_DISPLAYCHANGE.
    window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"GesherDisplayWatcher", L"", WS_POPUP,
                              0, 0, 0, 0, nullptr, nullptr, module, nullptr);
    // This process's own windows only: their location changes (drags, snapping,
    // Win+Shift+Arrow, programmatic moves), minimize/restore and show/hide.
    const DWORD pid = GetCurrentProcessId();
    SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnEvent, pid, 0,
                    WINEVENT_OUTOFCONTEXT);
    SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, nullptr, OnEvent, pid, 0, WINEVENT_OUTOFCONTEXT);
    SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, OnEvent, pid, 0,
                    WINEVENT_OUTOFCONTEXT);
    Recompute();
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
  }

  static inline DisplayWatcher* instance_ = nullptr;
  std::once_flag started_;
  std::once_flag follow_;
  HWND window_ = nullptr;
  std::mutex lock_;
  std::condition_variable ready_, changed_;
  bool initialized_ = false;
  State state_;
  std::map<DWORD, int64_t> shown_;
  // Only a process answering for others (the system server): per process, the
  // window its rate was read from, that window's monitor and the monitor's period.
  struct Shown {
    HWND window = nullptr;
    HMONITOR monitor = nullptr;
    int64_t period = 0;
  };
  std::map<DWORD, Shown> cache_;
  std::atomic<bool> following_{false};
  int64_t generation_ = 0;
  void (*listener_)(const State&, const State&) = nullptr;
};

class WindowsVsyncSource;
// Published before the watcher can call OnDisplay (no window between the two).
std::atomic<WindowsVsyncSource*> g_source{nullptr};

class WindowsVsyncSource final : public VsyncSource {
 public:
  WindowsVsyncSource() {
    g_source.store(this, std::memory_order_release);
    DisplayWatcher::Get().SetListener(&WindowsVsyncSource::OnDisplay);
  }

  void RequestVsync(VsyncReceiver* receiver) override {
    std::lock_guard<std::mutex> l(lock_);
    if (std::find(waiting_.begin(), waiting_.end(), receiver) == waiting_.end()) waiting_.push_back(receiver);
    StartLocked();
    cv_.notify_all();
  }

  void WatchRefreshPeriod(VsyncReceiver* receiver, bool watch) override {
    std::lock_guard<std::mutex> l(lock_);
    auto it = std::find(watchers_.begin(), watchers_.end(), receiver);
    if (watch && it == watchers_.end()) watchers_.push_back(receiver);
    if (!watch && it != watchers_.end()) watchers_.erase(it);
  }

  void Forget(VsyncReceiver* receiver) override {
    std::lock_guard<std::mutex> l(lock_);
    waiting_.erase(std::remove(waiting_.begin(), waiting_.end(), receiver), waiting_.end());
    watchers_.erase(std::remove(watchers_.begin(), watchers_.end(), receiver), watchers_.end());
  }

  int64_t CurrentPeriod() override { return DisplayWatcher::Get().Current().period; }

 private:
  // On the display watcher thread: a new period is told to the refresh-rate
  // watchers there (never on the vsync thread); visibility wakes the vsync thread.
  static void OnDisplay(const DisplayWatcher::State& before, const DisplayWatcher::State& after);

  void StartLocked() {
    if (started_) return;
    started_ = true;
    std::thread([this] { Loop(); }).detach();  // process lifetime, as the receivers
  }

  int64_t WaitVblank(const DisplayWatcher::State& mode) {
    if (mode.monitor != output_monitor_ && output_ != nullptr) {
      output_->Release();
      output_ = nullptr;
    }
    const int64_t now = Now();
    if (output_ == nullptr && (now >= retry_output_at_ || mode.monitor != output_monitor_)) {
      output_monitor_ = mode.monitor;
      output_ = OutputFor(mode.monitor);
      cadence_.Reset();
      if (output_ == nullptr) retry_output_at_ = now + 1000000000LL;
    }
    if (output_ != nullptr) {
      if (SUCCEEDED(output_->WaitForVBlank())) {
        const int64_t woke = Now();
        if (cadence_.Accept(last_, woke, mode.period)) {
          vblank_ = true;
          return VblankTime(woke);
        }
        if (cadence_.Exhausted()) {
          // The output's wait does not follow its refresh: pace by the timer.
          output_->Release();
          output_ = nullptr;
          retry_output_at_ = woke + 5000000000LL;
        }
      } else {
        output_->Release();
        output_ = nullptr;
        retry_output_at_ = Now() + 1000000000LL;
      }
    }
    const int64_t next = NextOnGrid(last_, mode.period, Now());
    SleepUntil(next);
    vblank_ = false;
    return next;
  }

  void Loop() {
    DisplayWatcher& watcher = DisplayWatcher::Get();
    for (;;) {
      DisplayWatcher::State mode;
      {
        std::unique_lock<std::mutex> l(lock_);
        // Sleeps while nothing is requested, and while this process's windows are
        // all minimized or hidden (as Android gives an invisible app no vsync).
        for (;;) {
          mode = watcher.Current();
          if (!waiting_.empty() && !mode.suspended) break;
          cv_.wait(l);
        }
      }
      const int64_t time = WaitVblank(mode);
      last_ = std::max(last_ + 1, time);
      static const bool trace = GetEnvironmentVariableW(L"GESHER_TRACE_DISPLAY", nullptr, 0) > 0;
      if (trace && (vblank_ ? 1 : 0) != traced_) {
        traced_ = vblank_ ? 1 : 0;
        std::fprintf(stderr, "gesher display timing: vsync from %s, period %lld ns\n",
                     vblank_ ? "the monitor's vertical blank (DXGI output)"
                             : "a timer on the reported period (no vertical blank to wait for)",
                     static_cast<long long>(mode.period));
      }
      std::vector<VsyncReceiver*> due;
      {
        std::lock_guard<std::mutex> l(lock_);
        due.swap(waiting_);
      }
      const VsyncEvent event{last_, ++id_, mode.period, vblank_};
      for (VsyncReceiver* r : due) r->OnVsync(event);
    }
  }

 public:
  std::mutex lock_;
  std::condition_variable cv_;
  std::vector<VsyncReceiver*> waiting_;
  std::vector<VsyncReceiver*> watchers_;

 private:
  bool started_ = false;
  // Vsync thread only.
  IDXGIOutput* output_ = nullptr;
  HMONITOR output_monitor_ = nullptr;
  int64_t retry_output_at_ = 0;
  VblankCadence cadence_;
  int64_t last_ = 0;
  bool vblank_ = false;
  int traced_ = -1;
  int64_t id_ = 0;
};

void WindowsVsyncSource::OnDisplay(const DisplayWatcher::State& before, const DisplayWatcher::State& after) {
  WindowsVsyncSource* source = g_source.load(std::memory_order_acquire);
  if (source == nullptr) return;
  std::vector<VsyncReceiver*> watchers;
  {
    std::lock_guard<std::mutex> l(source->lock_);
    if (before.period != 0 && before.period != after.period) watchers = source->watchers_;
    if (before.suspended != after.suspended) source->cv_.notify_all();
  }
  for (VsyncReceiver* r : watchers) r->OnRefreshPeriod(after.period);
}

}  // namespace

int64_t PeriodForMonitor(void* monitor) {
  RefreshSource source;
  return MonitorPeriod(static_cast<HMONITOR>(monitor), &source);
}

int64_t PeriodForWindow(void* window) {
  HMONITOR monitor = window != nullptr ? MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTOPRIMARY)
                                       : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  return PeriodForMonitor(monitor);
}

int64_t PeriodForProcess(uint32_t process) {
  return PeriodForMonitor(QueryProcess(static_cast<DWORD>(process)).monitor);
}

VsyncSource& VsyncSource::Get() {
  static auto* source = [] {
    auto* s = new WindowsVsyncSource;  // process lifetime
    return s;
  }();
  return *source;
}

namespace {

// com.gesher.app.DeviceProfile's display refresh rate: the monitor of the calling
// process's window (the system server passes the Binder caller), from the same
// source as the choreographer's vsync (libgesher_display.so, a built-in library).
jlong RefreshPeriodFor(JNIEnv*, jclass, jint process) {
  return static_cast<jlong>(DisplayWatcher::Get().PeriodOf(
      process > 0 ? static_cast<DWORD>(process) : GetCurrentProcessId()));
}

jlong WaitDisplayChange(JNIEnv*, jclass, jlong seen, jint timeout) {
  return static_cast<jlong>(DisplayWatcher::Get().WaitChange(seen, timeout > 0 ? timeout : 0));
}

const JNINativeMethod kDisplayMethods[] = {
    {"nativeRefreshPeriodFor", "(I)J", NATIVEHELPER_SYSV_JNI_ENTRY(RefreshPeriodFor)},
    {"nativeWaitDisplayChange", "(JI)J", NATIVEHELPER_SYSV_JNI_ENTRY(WaitDisplayChange)},
};

jint OnLoad(JavaVM* vm, void*) {
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  jclass c = env->FindClass("com/gesher/app/DeviceProfile");
  if (c == nullptr) return JNI_ERR;
  int result = env->RegisterNatives(c, kDisplayMethods, sizeof(kDisplayMethods) / sizeof(kDisplayMethods[0]));
  env->DeleteLocalRef(c);
  return result == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}

int64_t HookPeriod(void* window) {
  return window != nullptr ? PeriodForWindow(window) : VsyncSource::Get().CurrentPeriod();
}
[[maybe_unused]] const bool g_hook = [] {
  RefreshPeriodHook().store(&HookPeriod, std::memory_order_release);
  return true;
}();

const gesher_builtin_symbol kDisplaySymbols[] = {{"JNI_OnLoad", reinterpret_cast<void*>(&OnLoad)}};
[[maybe_unused]] const bool g_display_library = [] {
  gesher_register_builtin_library("libgesher_display.so", kDisplaySymbols, 1);
  return true;
}();

}  // namespace
}  // namespace gesher::bionic

// For sources that host fixtures inline without their includes (compat/media/
// surface/queue_surface.cc declares it weak): the same period as the hook.
extern "C" int64_t gesher_refresh_period_for_window(void* window) {
  return window != nullptr ? gesher::bionic::PeriodForWindow(window)
                           : gesher::bionic::VsyncSource::Get().CurrentPeriod();
}
