// Shared C/C++ Android CLOCK_MONOTONIC source. Unlike the host QPC clock,
// unbiased interrupt time excludes Windows sleep and hibernate.
#pragma once
#include <stdint.h>
#if defined(__APPLE__)
#include <time.h>
// Darwin's CLOCK_MONOTONIC excludes sleep (it is mach_absolute_time-based);
// CLOCK_MONOTONIC_RAW_APPROX would include it. Boottime uses
// mach_continuous_time through gesher_boottime_nanos (time_darwin.cc).
static inline int64_t gesher_monotonic_nanos(void) {
  struct timespec ts;
  clock_gettime(6 /* host CLOCK_MONOTONIC */, &ts);
  return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
#ifdef __cplusplus
extern "C"
#endif
int64_t gesher_boottime_nanos(void);
#else
#include <windows.h>

static inline int64_t gesher_monotonic_nanos(void) {
  ULONGLONG ticks;
  QueryUnbiasedInterruptTimePrecise(&ticks);
  return ticks > (ULONGLONG)(INT64_MAX / 100) ? INT64_MAX : (int64_t)ticks * 100;
}
#endif
