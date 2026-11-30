// gesher: platform-independent parts of the display timing (display_timing.h).
#include "display_timing.h"

namespace gesher::bionic {

int64_t PeriodFromRate(uint64_t numerator, uint64_t denominator) {
  if (numerator == 0 || denominator == 0) return 0;
  // 1e9 * denominator / numerator, rounded; rates below 1 Hz or above 1 MHz are not usable.
  const unsigned __int128 scaled = static_cast<unsigned __int128>(1000000000ULL) * denominator;
  const unsigned __int128 period = (scaled + numerator / 2) / numerator;
  if (period < 1000 || period > 1000000000ULL) return 0;
  return static_cast<int64_t>(period);
}

void BuildFrameTimelines(int64_t vsync_time, int64_t vsync_id, int64_t period,
                         FrameTimeline out[kFrameTimelines]) {
  for (size_t i = 0; i < kFrameTimelines; ++i) {
    const int64_t deadline = vsync_time + static_cast<int64_t>(i + 1) * period;
    out[i] = {vsync_id + static_cast<int64_t>(i), deadline + period, deadline};
  }
}

bool VblankCadence::Accept(int64_t previous, int64_t now, int64_t period) {
  if (previous == 0 || now - previous >= period / 2) {
    early_ = 0;
    return true;
  }
  ++early_;
  return false;
}

int64_t NextOnGrid(int64_t anchor, int64_t period, int64_t now) {
  if (period <= 0) return now;
  if (anchor == 0 || now <= anchor) return anchor == 0 ? now : anchor;
  const int64_t elapsed = now - anchor;
  const int64_t steps = (elapsed + period - 1) / period;
  return anchor + steps * period;
}

}  // namespace gesher::bionic
