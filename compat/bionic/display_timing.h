// gesher: the display's real timing for AChoreographer (docs/native-libs.md,
// "NativeActivity"; roadmap #56 G07).
//
// On Android, SurfaceFlinger sends each app thread's choreographer the vsync of
// the display it is shown on. Gesher's windows are composed by Windows' desktop
// window manager onto the monitor the window is on, so the vsync source is that
// monitor: the DXGI output's vertical blank (IDXGIOutput::WaitForVBlank), at the
// refresh rate Windows reports for it (QueryDisplayConfig's exact rational rate,
// else EnumDisplaySettings' integer rate). The monitor is the one showing this
// process's window (its foreground window first), else the primary monitor;
// moving the window to another monitor, or a mode change, changes both.
//
// When there is no vertical blank to wait for (a session without a display
// output: RDP, WARP-only or headless), frames are paced by a high-resolution
// timer on the period Windows reports for the monitor. Only when Windows reports
// no rate at all is the period the documented 60 Hz default.
//
// The vsync thread runs only while a choreographer waits for a frame or watches
// the refresh rate: with nothing requested it does not wait for vertical blanks.
#pragma once

#include <cstddef>
#include <cstdint>

namespace gesher::bionic {

// The single source of refresh periods (Windows only; display_timing.cc): the rate
// Windows reports for a monitor (HMONITOR), for the monitor showing a window
// (HWND), and for the monitor showing a process's window (Windows process id; the
// system server answers for the calling app process this way).
int64_t PeriodForMonitor(void* monitor);
int64_t PeriodForWindow(void* window);
int64_t PeriodForProcess(uint32_t process);

// Where a period came from (for diagnostics and tests).
enum class RefreshSource { kDefault = 0, kDisplayConfig = 1, kDisplaySettings = 2 };

// The period of a refresh rate given as numerator/denominator Hz, rounded to the
// nearest nanosecond; 0 when the rate is not usable.
int64_t PeriodFromRate(uint64_t numerator, uint64_t denominator);

// Frame timelines delivered to AChoreographer_postVsyncCallback. Timeline i is
// the vsync i periods after the current one: its id is that vsync's, its
// deadline is that vsync, and its frame is presented at the composition one
// refresh later (the desktop window manager shows what was submitted before a
// vertical blank on the following one).
constexpr size_t kFrameTimelines = 3;
struct FrameTimeline {
  int64_t vsync_id;
  int64_t expected_presentation;
  int64_t deadline;
};
void BuildFrameTimelines(int64_t vsync_time, int64_t vsync_id, int64_t period,
                         FrameTimeline out[kFrameTimelines]);

// Decides whether a vertical-blank wait really waited: a wait that returns much
// sooner than a period after the previous one repeatedly is no vsync source.
class VblankCadence {
 public:
  // Returns false when this return time is not a plausible vertical blank.
  bool Accept(int64_t previous, int64_t now, int64_t period);
  // True after kMaxEarly consecutive implausible returns: stop using the output.
  bool Exhausted() const { return early_ >= kMaxEarly; }
  void Reset() { early_ = 0; }

 private:
  static constexpr int kMaxEarly = 3;
  int early_ = 0;
};

// The next time on a period grid anchored at `anchor` that is at or after `now`.
int64_t NextOnGrid(int64_t anchor, int64_t period, int64_t now);

struct VsyncEvent {
  int64_t time;    // CLOCK_MONOTONIC nanoseconds of the vertical blank (never in the future)
  int64_t id;      // increasing per vsync
  int64_t period;  // the monitor's refresh period at that vsync
  bool vblank;     // the output's vertical blank (false: the timer on the period)
};

class VsyncReceiver {
 public:
  virtual ~VsyncReceiver() = default;
  // On the vsync thread; the receiver hands the event to its own thread.
  virtual void OnVsync(const VsyncEvent& event) = 0;
  // The refresh period changed (another monitor or mode); on the display watcher thread.
  virtual void OnRefreshPeriod(int64_t period) = 0;
};

// The process's vsync source. Receivers live as long as the process (each is a
// thread's choreographer, which is never destroyed). A display watcher thread
// (a hidden window for WM_DISPLAYCHANGE and window events for this process's
// windows) keeps the monitor, its period and the window's visibility current; the
// vsync thread only waits for vertical blanks, and only while a frame is requested
// and not every window of this process is minimized.
class VsyncSource {
 public:
  static VsyncSource& Get();
  // One vsync for this receiver (as DisplayEventReceiver::requestNextVsync).
  virtual void RequestVsync(VsyncReceiver* receiver) = 0;
  // Start or stop telling this receiver about refresh period changes.
  virtual void WatchRefreshPeriod(VsyncReceiver* receiver, bool watch) = 0;
  // Withdraws a receiver's pending request and watch.
  virtual void Forget(VsyncReceiver* receiver) = 0;
  // The current period of the monitor showing this process's window.
  virtual int64_t CurrentPeriod() = 0;

 protected:
  ~VsyncSource() = default;
};

}  // namespace gesher::bionic
