// gesher: the one refresh-period source for code outside libandroid's
// display timing (roadmap #56 G07).
//
// compat/bionic/display_timing.cc installs PeriodForWindow here at static
// initialization in every Gesher process. Surfaces and pacing code ask it for the
// refresh period of the monitor showing their window (nullptr: this process's
// window), instead of keeping their own constant or integer-rate query. Standalone
// test executables that do not link the display timing see no hook (0).
#pragma once

#include <atomic>
#include <cstdint>

namespace gesher {

using RefreshPeriodFn = int64_t (*)(void* window);

inline std::atomic<RefreshPeriodFn>& RefreshPeriodHook() {
  static std::atomic<RefreshPeriodFn> hook{nullptr};
  return hook;
}

// The refresh period in nanoseconds of the monitor showing `window`, or 0 when no
// display timing is linked into this executable.
inline int64_t RefreshPeriodFor(void* window) {
  RefreshPeriodFn fn = RefreshPeriodHook().load(std::memory_order_acquire);
  return fn != nullptr ? fn(window) : 0;
}

}  // namespace gesher
