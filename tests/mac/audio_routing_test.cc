// Gesher media: audio slice 4 test, device routing and the shared input/output gain.
//
//   audio_routing_test router    the DeviceRouter over a scripted fake backend (portable)
//   audio_routing_test state     master/capture volume and mute in the shared state (portable)
//   audio_routing_test capture   the capture engine applies the shared input gain and the
//                                microphone mute (host build only: needs the test source)
//   audio_routing_test hardware  Darwin: enumerate the real CoreAudio devices, check the
//                                invariants, print them (a hosted runner may have none)
//   audio_routing_test           router + state (+ capture on the host)
//
// Exit 0 when every check passed. Built by macos-probe.yml directly (macOS):
//   clang++ -std=gnu++20 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio
//     tests/mac/audio_routing_test.cc compat/media/audio/{devices,devices_coreaudio,shared_state,capture,
//     capture_coreaudio,engine,sink_file,sink_coreaudio}.cc -framework AudioToolbox -framework CoreAudio
//     -framework CoreFoundation -o audio_routing_test
// and on the Linux host with the host stubs:
//   c++ -std=gnu++20 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio -pthread
//     tests/mac/audio_routing_test.cc compat/media/audio/{devices,shared_state,capture,engine,sink_file}.cc
//     -o audio_routing_test

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "capture.h"
#include "devices.h"
#include "shared_state.h"

using namespace gesher::media;

namespace {

int failures = 0;

void Expect(bool ok, const std::string& what) {
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) failures++;
}

// A scripted backend: the test plugs and unplugs devices and moves the defaults.
class FakeBackend : public DeviceBackend {
 public:
  void Plug(Direction dir, uint64_t id, const std::string& name) {
    DeviceInfo d;
    d.id = id;
    d.direction = dir;
    d.name = name;
    devices_[static_cast<int>(dir)].push_back(d);
    Notify();
  }
  void Unplug(Direction dir, uint64_t id) {
    auto& v = devices_[static_cast<int>(dir)];
    for (size_t i = 0; i < v.size(); i++) {
      if (v[i].id == id) {
        v.erase(v.begin() + static_cast<long>(i));
        break;
      }
    }
    Notify();
  }
  void SetDefault(Direction dir, uint64_t id) {
    default_[static_cast<int>(dir)] = id;
    Notify();
  }
  int queries = 0;
  std::vector<DeviceInfo> List(Direction dir) override {
    queries++;
    return devices_[static_cast<int>(dir)];
  }
  uint64_t DefaultDevice(Direction dir) override { return default_[static_cast<int>(dir)]; }
  void SetChangeCallback(std::function<void()> changed) override { changed_ = std::move(changed); }
  bool has_callback() const { return static_cast<bool>(changed_); }

 private:
  void Notify() {
    if (changed_) changed_();
  }
  std::vector<DeviceInfo> devices_[2];
  uint64_t default_[2] = {0, 0};
  std::function<void()> changed_;
};


// A backend whose List() on the thread that set `slow` returns its snapshot
// late: the shape of a refresher that took its snapshot, was descheduled, and
// applies it after a newer refresher has already run.
thread_local bool g_slow_thread = false;
thread_local bool g_slow_have_default = false;
thread_local uint64_t g_slow_default = 0;
class SlowBackend : public FakeBackend {
 public:
  // The slow thread reads the default once, holds it while it dawdles, and keeps
  // answering with that value: its whole snapshot is of the moment it started.
  uint64_t DefaultDevice(Direction dir) override {
    if (!g_slow_thread) return FakeBackend::DefaultDevice(dir);
    if (!g_slow_have_default) {
      g_slow_default = FakeBackend::DefaultDevice(dir);
      g_slow_have_default = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return g_slow_default;
  }
};

int RouterConcurrent() {
  const Direction out = Direction::kOutput;
  uint64_t now = 1000;
  auto clock = [&] { return now; };
  SlowBackend fake;
  fake.Plug(out, 10, "Built-in Speakers");
  fake.Plug(out, 20, "USB DAC");
  fake.SetDefault(out, 10);
  {
    // settle 0: every change applies on the Refresh that sees it, so a stale
    // snapshot applied last would land the route on the vanished device.
    DeviceRouter router(&fake, clock, 0);
    Expect(router.Route(out) == 10, "concurrent: starts on the default");
    fake.SetDefault(out, 20);  // marks stale; the slow refresher will snapshot {10,20} default 20
    std::thread slow([&] {
      g_slow_thread = true;
      router.Route(out);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));  // the slow refresher holds its snapshot now
    fake.Unplug(out, 20);                                         // the DAC vanishes
    fake.SetDefault(out, 10);
    std::thread fresh([&] { router.Route(out); });
    slow.join();
    fresh.join();
    Expect(router.Route(out) == 10, "concurrent: two refreshers straddling an unplug leave the route on the surviving device");
    Expect(router.ShouldReopen(out, 20, nullptr) && router.Route(out) != 20, "concurrent: a stream still on the vanished device is told to move");
  }
  return failures;
}

int Router() {
  const Direction out = Direction::kOutput, in = Direction::kInput;
  uint64_t now = 1000;
  auto clock = [&] { return now; };
  FakeBackend fake;
  fake.Plug(out, 10, "Built-in Speakers");
  fake.Plug(out, 20, "USB DAC");
  fake.Plug(in, 11, "Built-in Mic");
  fake.SetDefault(out, 10);
  fake.SetDefault(in, 11);
  {
    DeviceRouter router(&fake, clock, 100);
    Expect(fake.has_callback(), "router: registers the backend's change callback");

    // 1) Enumeration and the default flag.
    auto outs = router.Devices(out);
    Expect(outs.size() == 2 && outs[0].id == 10 && outs[0].is_default && outs[1].id == 20 && !outs[1].is_default,
           "enumerate: two outputs sorted by id, only the default flagged");
    Expect(router.Devices(in).size() == 1 && router.Devices(in)[0].direction == in, "enumerate: inputs are their own list");

    // 2) First resolution: the default, counted once.
    Expect(router.Route(out) == 10, "route: starts on the system default");
    const uint64_t g0 = router.RouteGeneration(out);
    Expect(g0 == 1, "route: the first resolution is generation 1");
    Expect(router.RouteGeneration(out) == g0, "route: generation is stable while nothing changes");
    uint64_t target = 0;
    Expect(!router.ShouldReopen(out, 10, &target) && target == 10, "reopen: a stream on the route stays");

    // 3) Polling is cheap: no backend walk while nothing changed.
    const int q = fake.queries;
    for (int i = 0; i < 100; i++) router.Route(out);
    Expect(fake.queries == q, "poll: 100 Route() calls with no change made no backend query");

    // 4) Default change settles before it applies.
    fake.SetDefault(out, 20);
    Expect(router.Route(out) == 10, "default change: not applied before the settle time");
    now += 50;
    Expect(router.Route(out) == 10 && router.RouteGeneration(out) == g0, "default change: still waiting at 50 ms");
    now += 60;
    Expect(router.Route(out) == 20 && router.RouteGeneration(out) == g0 + 1, "default change: applied after 100 ms, one generation");
    Expect(router.ShouldReopen(out, 10, &target) && target == 20, "reopen: a stream on the old device is told to move");

    // 5) A flap that returns inside the settle time never applies.
    fake.SetDefault(out, 10);
    now += 30;
    Expect(router.Route(out) == 20, "flap: new default waits");
    fake.SetDefault(out, 20);
    now += 200;
    Expect(router.Route(out) == 20 && router.RouteGeneration(out) == g0 + 1, "flap: back to the old default inside the settle time = no change");

    // 6) Two changes in a row: one reopen, to the last.
    fake.Plug(out, 30, "Headphones");
    fake.SetDefault(out, 30);
    now += 40;
    router.Route(out);
    fake.SetDefault(out, 10);
    now += 90;
    Expect(router.Route(out) == 20, "double change: the candidate restarted, not yet applied");
    now += 110;
    Expect(router.Route(out) == 10 && router.RouteGeneration(out) == g0 + 2, "double change: applied once, to the last default");

    // 7) An unplugged current device applies at once (the stream on it is dead).
    fake.SetDefault(out, 20);
    router.Route(out);
    now += 200;
    Expect(router.Route(out) == 20, "unplug setup: on the USB DAC");
    const uint64_t g = router.RouteGeneration(out);
    fake.Unplug(out, 20);
    fake.SetDefault(out, 10);
    Expect(router.Route(out) == 10 && router.RouteGeneration(out) == g + 1, "unplug: the route moved at once, no settle wait");
    fake.Plug(out, 20, "USB DAC");

    // 8) Explicit selection.
    Expect(!router.Select(out, 99) && router.Selected(out) == 0, "select: an absent device is refused, selection unchanged");
    Expect(router.Select(out, 30), "select: a present device is accepted");
    Expect(router.Route(out) == 10, "select: the settle time starts when the engine first sees the change");
    now += 150;
    Expect(router.Route(out) == 30, "select: the route follows the selection after the settle time");
    fake.SetDefault(out, 20);
    now += 500;
    Expect(router.Route(out) == 30, "select: a default change does not move a selected route");
    // The selected device goes away: fall back to the default at once, keep the selection.
    const uint64_t gs = router.RouteGeneration(out);
    fake.Unplug(out, 30);
    Expect(router.Route(out) == 20 && router.RouteGeneration(out) == gs + 1, "select: unplugged selection falls back to the default");
    Expect(router.Selected(out) == 30, "select: the selection is remembered");
    fake.Plug(out, 30, "Headphones");
    router.Route(out);
    now += 150;
    Expect(router.Route(out) == 30, "select: the selected device returns, the route returns to it");
    Expect(router.Select(out, 0), "select: 0 follows the default again");
    router.Route(out);
    now += 150;
    Expect(router.Route(out) == 20, "select: following the default after Select(0)");

    // 9) Directions are independent.
    Expect(router.Route(in) == 11, "directions: input route is its own");
    const uint64_t gi = router.RouteGeneration(in);
    fake.SetDefault(out, 10);
    now += 500;
    router.Route(out);
    Expect(router.RouteGeneration(in) == gi && router.Route(in) == 11, "directions: an output change leaves the input generation alone");

    // 10) No devices at all: 0, and a device appearing is applied at once.
    fake.Unplug(in, 11);
    fake.SetDefault(in, 0);
    Expect(router.Route(in) == 0, "none: no input device routes to 0");
    fake.Plug(in, 12, "USB Mic");
    fake.SetDefault(in, 12);
    Expect(router.Route(in) == 12, "none: a device appearing is applied at once (nothing to wait for)");

    // 11) A default the list does not show is not routed to; malformed entries are dropped.
    fake.SetDefault(in, 77);
    now += 500;
    Expect(router.Route(in) == 12, "ghost default: an unlisted default id does not become the route");
    fake.Plug(in, 0, "bad zero id");
    fake.Plug(in, 12, "duplicate id");
    Expect(router.Devices(in).size() == 1, "malformed: id 0 and duplicate ids are dropped from the list");
  }
  Expect(!fake.has_callback(), "router: the destructor unregisters the callback");
  return failures;
}

int SharedGains() {
  Expect(GetMasterVolume() >= 0.0f && GetMasterVolume() <= 1.0f, "state: opened, master volume within [0, 1]");
  SetMasterVolume(1.0f);
  SetMasterMute(false);
  SetCaptureVolume(1.0f);
  SetCaptureMute(false);
  Expect(OutputGain() == 1.0f && CaptureGain() == 1.0f, "state: both directions start at unity");
  const uint32_t g0 = Generation();
  SetCaptureVolume(0.25f);
  Expect(CaptureGain() == 0.25f && GetCaptureVolume() == 0.25f, "state: capture volume applies");
  Expect(Generation() != g0, "state: a capture change bumps the shared generation");
  Expect(OutputGain() == 1.0f, "state: capture volume does not touch output");
  SetCaptureMute(true);
  Expect(CaptureGain() == 0.0f && GetCaptureMute() && GetCaptureVolume() == 0.25f, "state: microphone mute silences and keeps the volume");
  SetCaptureMute(false);
  Expect(CaptureGain() == 0.25f, "state: unmute restores the volume");
  SetCaptureVolume(7.0f);
  Expect(CaptureGain() == 1.0f, "state: capture volume clamps high");
  SetCaptureVolume(-1.0f);
  Expect(CaptureGain() == 0.0f, "state: capture volume clamps low");
  SetCaptureVolume(NAN);
  Expect(CaptureGain() == 0.0f, "state: NaN capture volume is silence, not a poisoned sample");
  SetCaptureVolume(1.0f);
  SetMasterVolume(NAN);
  Expect(OutputGain() == 0.0f && GetMasterVolume() == 0.0f, "state: NaN master volume is silence, not a poisoned sample");
  SetMasterVolume(1.0f);
  Expect(OutputGain() == 1.0f, "state: master volume recovers after a NaN");
  SetMasterVolume(0.5f);
  SetMasterMute(true);
  Expect(OutputGain() == 0.0f && GetMasterVolume() == 0.5f, "state: master mute silences output and keeps the volume");
  SetMasterMute(false);
  Expect(OutputGain() == 0.5f && CaptureGain() == 1.0f, "state: output gain follows master; capture independent");
  SetMasterVolume(1.0f);
  // Session level feeds lround: NaN is silence, +inf clamps to full scale, -inf to zero.
  InitStreamVolume(3, 0, 15);
  SetStreamGainFromSession(3, NAN, false);
  Expect(GetStreamVolume(3) == 0, "state: NaN session level is silence (index 0), not lround UB");
  SetStreamGainFromSession(3, INFINITY, false);
  Expect(GetStreamVolume(3) == GetStreamMaxVolume(3), "state: +inf session level clamps to full scale");
  SetStreamGainFromSession(3, -INFINITY, false);
  Expect(GetStreamVolume(3) == 0, "state: -inf session level clamps to silence");
  SetStreamGainFromSession(3, 0.5f, false);
  Expect(GetStreamVolume(3) > 0 && GetStreamVolume(3) < GetStreamMaxVolume(3), "state: a mid session level lands mid-range");
  SetStreamGainFromSession(3, 1.0f, false);
  return failures;
}

#ifdef __APPLE__
int Hardware() {
  std::string error;
  auto backend = OpenCoreAudioDevices(&error);
  Expect(backend != nullptr, "hardware: CoreAudio device backend opens" + (backend ? std::string() : " (" + error + ")"));
  if (backend == nullptr) return failures;
  DeviceRouter router(backend.get(), [] {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count());
  });
  for (Direction dir : {Direction::kOutput, Direction::kInput}) {
    const char* label = dir == Direction::kOutput ? "output" : "input";
    auto devices = router.Devices(dir);
    printf("info  %s devices: %zu\n", label, devices.size());
    int defaults = 0;
    bool channels_ok = true;
    for (const DeviceInfo& d : devices) {
      printf("info    id %llu \"%s\" type 0x%x %u Hz %u ch%s\n", static_cast<unsigned long long>(d.id), d.name.c_str(),
             static_cast<unsigned>(d.android_type), d.sample_rate, d.channels, d.is_default ? " (default)" : "");
      defaults += d.is_default ? 1 : 0;
      channels_ok = channels_ok && d.channels > 0 && d.id != 0;
    }
    Expect(channels_ok, std::string("hardware: every ") + label + " device has an id and channels");
    Expect(defaults <= 1, std::string("hardware: at most one default ") + label);
    const uint64_t route = router.Route(dir);
    Expect(devices.empty() ? route == 0 : route != 0, std::string("hardware: ") + label + " route is a device iff any exists");
    bool listed = route == 0;
    for (const DeviceInfo& d : devices) listed = listed || d.id == route;
    Expect(listed, std::string("hardware: ") + label + " route is in the list");
  }
  return failures;
}
#endif

#ifndef __APPLE__
// The host's capture source: a constant 0.5 signal at 48 kHz mono, paced by the clock.
class DcSource : public CaptureSource {
 public:
  uint32_t rate() const override { return 48000; }
  uint32_t channels() const override { return 1; }
  std::string Describe() const override { return "host DC source"; }
  std::string DeviceName() const override { return "host DC"; }
  bool Start() override {
    last_ = std::chrono::steady_clock::now();
    return true;
  }
  void Stop() override {}
  bool Pull(std::vector<float>* out) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last_).count();
    last_ = now;
    out->insert(out->end(), static_cast<size_t>(seconds * 48000), 0.5f);
    return true;
  }

 private:
  std::chrono::steady_clock::time_point last_;
};
#endif

#ifndef __APPLE__
}  // namespace
namespace gesher::media {
std::unique_ptr<CaptureSource> OpenWasapiCapture(bool, std::string*) { return std::make_unique<DcSource>(); }
bool HasWasapiCaptureEndpoint(std::string* name) {
  if (name != nullptr) *name = "host DC";
  return true;
}
void CaptureComInit() {}
}  // namespace gesher::media
namespace {

// Peak |sample| over the next `ms` of a recording at the current shared gains.
float Peak(CaptureStream* stream, int ms) {
  const size_t want = static_cast<size_t>(24000 * ms / 1000);
  std::vector<int16_t> pcm(want);
  size_t have = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (have < want && std::chrono::steady_clock::now() < deadline) {
    const ssize_t n = stream->Read(reinterpret_cast<uint8_t*>(pcm.data()) + have * 2, (want - have) * 2, true);
    if (n <= 0) break;
    have += static_cast<size_t>(n) / 2;
  }
  // Skip the first quarter: samples captured before the gain changed may still be queued.
  float peak = 0;
  for (size_t i = have / 4; i < have; i++) peak = std::max(peak, std::fabs(pcm[i] / 32768.0f));
  return peak;
}

int Capture() {
  SetCaptureVolume(1.0f);
  SetCaptureMute(false);
  CaptureParams params;
  params.sample_rate = 24000;
  params.channels = 1;
  params.format = PcmFormat::kS16;
  params.name = "audio_routing_test";
  std::string error;
  std::shared_ptr<CaptureStream> stream = OpenCapture(params, &error);
  Expect(stream != nullptr, "capture: stream opens" + (stream ? std::string() : " (" + error + ")"));
  if (stream == nullptr) return failures;
  Expect(stream->Start() == kOk, "capture: Start");
  const float full = Peak(stream.get(), 400);
  Expect(std::fabs(full - 0.5f) < 0.01f, "capture: unity gain passes the 0.5 signal (peak " + std::to_string(full) + ")");
  SetCaptureVolume(0.5f);
  Peak(stream.get(), 200);  // drain what was captured before the change
  const float half = Peak(stream.get(), 400);
  Expect(std::fabs(half - 0.25f) < 0.01f, "capture: gain 0.5 halves it (peak " + std::to_string(half) + ")");
  SetCaptureMute(true);
  Peak(stream.get(), 200);
  const float muted = Peak(stream.get(), 400);
  Expect(muted == 0.0f, "capture: microphone mute gives exact silence (peak " + std::to_string(muted) + ")");
  SetCaptureMute(false);
  Peak(stream.get(), 200);
  const float back = Peak(stream.get(), 400);
  Expect(std::fabs(back - 0.25f) < 0.01f, "capture: unmute restores the 0.5 gain (peak " + std::to_string(back) + ")");
  SetCaptureVolume(1.0f);
  stream->Stop();
  stream->Release();
  return failures;
}
#endif

}  // namespace

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "all";
  int rc = 0;
  if (strcmp(mode, "router") == 0) {
    rc = Router();
    RouterConcurrent();
    rc = failures;
  } else if (strcmp(mode, "state") == 0) {
    rc = SharedGains();
#ifndef __APPLE__
  } else if (strcmp(mode, "capture") == 0) {
    rc = Capture();
#endif
#ifdef __APPLE__
  } else if (strcmp(mode, "hardware") == 0) {
    rc = Hardware();
#endif
  } else if (strcmp(mode, "all") == 0) {
    Router();
    RouterConcurrent();
    SharedGains();
#ifndef __APPLE__
    Capture();
#endif
    rc = failures;
  } else {
    fprintf(stderr, "usage: audio_routing_test [router|state|capture|hardware|all]\n");
    return 2;
  }
  printf("audio_routing_test %s: %s\n", mode, rc == 0 ? "all passed" : "failed");
  return rc == 0 ? 0 : 1;
}
