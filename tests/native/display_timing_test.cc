// Contracts of compat/bionic/display_timing (roadmap #56 G07).
//
// Without arguments: the platform-independent helpers (periods from rational
// rates, frame timelines, the vertical-blank cadence filter, the timer grid).
// With "live" on Windows: the production VsyncSource against this machine's
// display: 120 requested vsyncs must arrive with increasing ids and times, about
// one reported refresh period apart, and the period must be the rate Windows
// reports for the monitor. tools/test_display_timing_contracts.py builds it.
#include "compat/bionic/display_timing.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace gesher::bionic;

static int checks = 0, failures = 0;
static void Check(bool condition, const char* message) {
  ++checks;
  if (!condition) {
    ++failures;
    std::fprintf(stderr, "FAIL display timing: %s\n", message);
  }
}

static void Helpers() {
  Check(PeriodFromRate(60, 1) == 16666667, "60 Hz");
  Check(PeriodFromRate(120, 1) == 8333333, "120 Hz");
  Check(PeriodFromRate(144, 1) == 6944444, "144 Hz");
  Check(PeriodFromRate(60000, 1001) == 16683333, "59.94 Hz stays fractional");
  Check(PeriodFromRate(143856, 1000) == 6951396, "143.856 Hz");
  Check(PeriodFromRate(0, 1) == 0 && PeriodFromRate(60, 0) == 0, "unusable rate");
  Check(PeriodFromRate(1, 10) == 0, "a rate below 1 Hz is not used");

  FrameTimeline t[kFrameTimelines];
  BuildFrameTimelines(1000000000, 41, 8333333, t);
  bool ordered = true;
  for (size_t i = 0; i < kFrameTimelines; ++i) {
    ordered &= t[i].deadline > 1000000000 && t[i].expected_presentation > t[i].deadline;
    ordered &= t[i].expected_presentation - t[i].deadline == 8333333;
    if (i > 0) {
      ordered &= t[i].vsync_id == t[i - 1].vsync_id + 1;
      ordered &= t[i].deadline - t[i - 1].deadline == 8333333;
    }
  }
  Check(ordered, "timelines: one period apart, deadline before presentation, ids increasing");
  Check(t[0].vsync_id == 41 && t[0].deadline == 1000000000 + 8333333, "first timeline is the next vsync");

  VblankCadence cadence;
  Check(cadence.Accept(0, 5, 16666667), "first wait accepted");
  Check(cadence.Accept(100000000, 116000000, 16666667), "a period later accepted");
  Check(!cadence.Accept(116000000, 117000000, 16666667), "an immediate return is not a vblank");
  Check(!cadence.Exhausted(), "one early return is tolerated");
  cadence.Accept(117000000, 118000000, 16666667);
  cadence.Accept(118000000, 119000000, 16666667);
  Check(cadence.Exhausted(), "repeated early returns stop using the output");
  cadence.Reset();
  Check(!cadence.Exhausted(), "reset");

  Check(NextOnGrid(0, 16666667, 500) == 500, "no anchor: now");
  Check(NextOnGrid(1000, 100, 1000) == 1000, "anchor itself");
  Check(NextOnGrid(1000, 100, 1001) == 1100, "next grid point");
  Check(NextOnGrid(1000, 100, 1350) == 1400, "grid point after a gap");
  Check(NextOnGrid(1000, 100, 900) == 1000, "anchor in the future");
}

#ifdef GESHER_DISPLAY_TIMING_LIVE
#undef NOGDI  // EnumDisplaySettingsW, to compare with what Windows reports
#include <windows.h>
#include <gesher/builtin_library.h>
// The production translation unit registers libgesher_display.so with Gesher's
// loader; this standalone fixture has none.
extern "C" void gesher_register_builtin_library(const char*, const gesher_builtin_symbol*, size_t) {}

namespace {
class Receiver : public VsyncReceiver {
 public:
  void OnVsync(const VsyncEvent& event) override {
    std::lock_guard<std::mutex> l(lock);
    events.push_back(event);
    cv.notify_all();
  }
  void OnRefreshPeriod(int64_t) override {}
  std::mutex lock;
  std::condition_variable cv;
  std::vector<VsyncEvent> events;
};
}  // namespace

static void Live() {
  VsyncSource& source = VsyncSource::Get();
  const int64_t period = source.CurrentPeriod();
  DEVMODEW mode{};
  mode.dmSize = sizeof(mode);
  const DWORD hz = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) ? mode.dmDisplayFrequency : 0;
  std::printf("display timing: period %lld ns (%.3f Hz); EnumDisplaySettings %lu Hz\n",
              static_cast<long long>(period), 1e9 / period, static_cast<unsigned long>(hz));
  if (hz > 1) Check(std::abs(1e9 / period - hz) <= 1.0, "period is the rate Windows reports");
  else Check(period == 16666667, "documented default without a reported rate");
  Receiver receiver;
  for (int i = 0; i < 120; ++i) {
    source.RequestVsync(&receiver);
    std::unique_lock<std::mutex> l(receiver.lock);
    if (!receiver.cv.wait_for(l, std::chrono::seconds(2), [&] { return receiver.events.size() > size_t(i); })) {
      Check(false, "vsync arrives");
      return;
    }
  }
  bool increasing = true;
  int64_t min_gap = INT64_MAX;
  for (size_t i = 1; i < receiver.events.size(); ++i) {
    increasing &= receiver.events[i].id > receiver.events[i - 1].id;
    increasing &= receiver.events[i].time > receiver.events[i - 1].time;
    min_gap = std::min(min_gap, receiver.events[i].time - receiver.events[i - 1].time);
  }
  const double mean = double(receiver.events.back().time - receiver.events.front().time) /
                      double(receiver.events.size() - 1);
  size_t vblanks = 0;
  for (const VsyncEvent& e : receiver.events) vblanks += e.vblank ? 1 : 0;
  std::printf("display timing: 120 vsyncs (%zu from the output's vertical blank, %zu from the timer), "
              "mean %.3f ms apart, closest %.3f ms\n",
              vblanks, receiver.events.size() - vblanks, mean / 1e6, min_gap / 1e6);
  Check(increasing, "vsync ids and times increase");
  Check(mean >= 0.9 * period && mean <= 1.5 * period, "vsyncs about one refresh period apart");
  Check(min_gap >= period / 2, "no two vsyncs closer than half a period");
}
#endif

int main(int argc, char** argv) {
  Helpers();
#ifdef GESHER_DISPLAY_TIMING_LIVE
  if (argc > 1 && std::strcmp(argv[1], "live") == 0) Live();
#else
  (void)argc;
  (void)argv;
#endif
  if (failures) {
    std::fprintf(stderr, "display timing: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("display timing: all %d checks passed\n", checks);
  return 0;
}
