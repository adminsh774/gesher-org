// gesher-base internals on Darwin: UTF-8 paths throughout, and the Android
// monotonic clock (excludes suspend) over clock_gettime(CLOCK_MONOTONIC),
// which Darwin bases on mach_absolute_time and so also excludes suspend.
#include "../internal.h"

#include <time.h>

namespace gesher {

HostPath Widen(const char* utf8) {
  return utf8 == nullptr ? HostPath() : HostPath(utf8);
}

std::string Narrow(const HostPath& host) { return host; }

uint64_t MonotonicMicros() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
         static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
}

uint64_t DeadlineAfter(int timeout_ms) {
  if (timeout_ms < 0) return ~uint64_t{0};
  return MonotonicMicros() + static_cast<uint64_t>(timeout_ms) * 1000ULL;
}

int MillisUntil(uint64_t deadline) {
  uint64_t now = MonotonicMicros();
  if (now >= deadline) return 0;
  uint64_t micros = deadline - now;
  return static_cast<int>((micros + 999) / 1000);
}

}  // namespace gesher
