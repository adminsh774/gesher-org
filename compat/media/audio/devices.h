// Gesher media: audio device enumeration and routing (slice 4 of the Darwin
// audio port).
//
// DeviceBackend is what the host knows: which devices exist, which one is the
// system default for each direction, and a callback when either changes
// (CoreAudio's property listeners on Darwin, devices_coreaudio.cc). The
// DeviceRouter on top is portable logic: it answers "which device should a
// stream of this direction be on right now" from the user's selection (or the
// default), debounces the churn of a hot-plug, and counts effective changes so
// a sink or a source that polls Route() knows when to reopen.
//
// Rules the router keeps (tests/mac/audio_routing_test.cc proves each):
//  * An explicit selection wins while that device exists; when it is unplugged
//    the route falls back to the default, and returns to the selection if the
//    device comes back (the selection is kept, not forgotten).
//  * A change of target takes effect only after it has been the same for
//    `settle_ms` (default 100): an unplug-then-default-change pair, or two
//    changes in a row, produce one reopen, never a flap through a transient.
//  * A device that vanishes AND is the current target takes effect at once:
//    the stream on it is already dead, waiting helps nobody.
//  * No device at all is target 0 (the callers' "none" sink / unavailable).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gesher::media {

enum class Direction { kOutput = 0, kInput = 1 };

struct DeviceInfo {
  uint64_t id = 0;           // the host's id (CoreAudio AudioObjectID); never 0
  Direction direction = Direction::kOutput;
  std::string name;
  int android_type = 0;      // AUDIO_DEVICE_OUT_* or AUDIO_DEVICE_IN_*, as AudioDeviceInfo shows it
  uint32_t sample_rate = 0;  // nominal; 0 unknown
  uint32_t channels = 0;     // 0 unknown
  bool is_default = false;   // filled by the router, not the backend
};

class DeviceBackend {
 public:
  virtual ~DeviceBackend() = default;
  // Every device with at least one channel in `dir`.
  virtual std::vector<DeviceInfo> List(Direction dir) = 0;
  // The system default for `dir`; 0 when there is none.
  virtual uint64_t DefaultDevice(Direction dir) = 0;
  // `changed` is called, from any thread, whenever the list or a default may
  // have changed. It must be cheap and must not call back into the backend.
  virtual void SetChangeCallback(std::function<void()> changed) = 0;
};

class DeviceRouter {
 public:
  // `now_ms` is the router's clock (TickMs in production, fake in tests).
  DeviceRouter(DeviceBackend* backend, std::function<uint64_t()> now_ms, uint64_t settle_ms = 100);
  ~DeviceRouter();

  // The devices of `dir` as they are now, the system default flagged.
  std::vector<DeviceInfo> Devices(Direction dir);

  // Pins `dir` to `id`; 0 follows the system default again. False (and no
  // change) when `id` is not a device of `dir` right now.
  bool Select(Direction dir, uint64_t id);
  uint64_t Selected(Direction dir) const;

  // The device a stream of `dir` should be on, after the settle rule; 0 none.
  uint64_t Route(Direction dir);
  // Counts effective changes of Route(dir) (the first resolution counts).
  uint64_t RouteGeneration(Direction dir);

  // For a stream that is on `current` (0 none): true, with `*target`, when it
  // should reopen on another device now.
  bool ShouldReopen(Direction dir, uint64_t current, uint64_t* target);

 private:
  struct Side {
    uint64_t selected = 0;
    uint64_t effective = 0;   // Route()
    uint64_t pending = 0;     // a different candidate, waiting out the settle time
    uint64_t pending_since = 0;
    bool has_pending = false;
    bool resolved = false;
    uint64_t generation = 0;
  };
  // Caller holds mu_ (Refresh is the sole caller); do not lock here, mu_ is non-recursive.
  uint64_t Candidate(Direction dir, const std::vector<DeviceInfo>& devices, uint64_t def) const;
  void Refresh(Direction dir);

  DeviceBackend* backend_;
  std::function<uint64_t()> now_ms_;
  uint64_t settle_ms_;
  mutable std::mutex mu_;
  std::mutex refresh_mu_;  // serializes Refresh (snapshot through apply); taken before mu_
  Side side_[2];
  std::atomic<bool> dirty_[2] = {true, true};
};

#ifdef __APPLE__
// The CoreAudio backend (devices_coreaudio.cc); null with `error` set when the
// system has no audio object to ask.
std::unique_ptr<DeviceBackend> OpenCoreAudioDevices(std::string* error);
// The process's router over the CoreAudio backend (TickMs clock, 100 ms settle),
// made on first use; null when the backend cannot be made.
DeviceRouter* SystemDeviceRouter();
#endif

}  // namespace gesher::media
