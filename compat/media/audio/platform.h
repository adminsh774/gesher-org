// Gesher media: what the audio engine needs from the host beyond the C++
// library: a tick count, a monotonic clock and the capture path's string type.
// Windows keeps its Win32 calls; Darwin (and any POSIX host) uses the C++
// clocks. The Darwin CoreAudio sink arrives in later audio slices.
#pragma once

#include <cstdint>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <gesher/clocks.h>
#else
#include <chrono>
#include <time.h>
#ifdef GESHER_MEDIA_STANDALONE
// The standalone Darwin audio build does not link gesher-base: the clocks
// the engine takes from <gesher/clocks.h> is the C++ steady clock here.
namespace gesher {
inline int64_t MonotonicNanos() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline int AndroidClockGettime(clockid_t, struct timespec* value) {
  const int64_t nanos = MonotonicNanos();
  value->tv_sec = nanos / 1000000000;
  value->tv_nsec = static_cast<long>(nanos % 1000000000);
  return 0;
}
}  // namespace gesher
#else
#include <gesher/clocks.h>
#endif
#endif

namespace gesher::media {

#ifdef _WIN32
// GESHER_AUDIO_CAPTURE is read and opened as UTF-16 on Windows.
using PathString = std::wstring;
inline uint64_t TickMs() { return GetTickCount64(); }
#else
using PathString = std::string;
inline uint64_t TickMs() {
  return static_cast<uint64_t>(gesher::MonotonicNanos() / 1000000);
}
#endif

}  // namespace gesher::media
