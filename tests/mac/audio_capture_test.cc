// Darwin audio input (compat/media/audio), audio slice 3. Platform-free where it can
// be, so the Linux host proves the ring and the capture engine's stream path with no
// audio hardware; the CoreAudio parts run only on macOS.
//
//   audio_capture_test ring         InputRing: a producer thread (standing in for the
//                                   device's real-time callback) writes a 440 Hz float
//                                   tone in 256-frame blocks while a consumer drains it:
//                                   every sample arrives, in order, bit-exact, with zero
//                                   overruns; then forced overrun and underrun are counted
//                                   exactly and the oldest frames are the ones kept
//   audio_capture_test stream       loopback-style: a source fed by that producer goes
//                                   through the real CaptureEngine and CaptureStream
//                                   (OpenCapture, Start, blocking Read) at a different rate
//                                   and format (24 kHz mono S16 from a 48 kHz stereo float
//                                   source): the recorded tone is 440 Hz at the right level
//                                   and length, with no overruns. On macOS the source is the
//                                   real CoreAudio one when the runner has an input device,
//                                   else the check is skipped with the reason (a pass)
//   audio_capture_test device       macOS: OpenCoreAudioCapture. With a device: 1 s captured,
//                                   frame count within 50%..150% of the rate, counters
//                                   reported; without one: the error names why (a pass; the
//                                   line printed says which happened). Never fails on a
//                                   missing device or a denied microphone permission
//   audio_capture_test hardware [s] TEST-MAC ONLY (not run by CI): captures s seconds
//                                   (default 10) from the default input; passes with real
//                                   frames at the device rate, zero overruns, zero render
//                                   errors, and a signal that is not all zeros
//
// Exit 0 when every check passed. Built by macos-probe.yml directly (macOS):
//   clang++ -std=gnu++20 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio
<<<<<<< HEAD
//     tests/mac/audio_capture_test.cc compat/media/audio/{capture,capture_coreaudio,engine,sink_file,sink_coreaudio,shared_state}.cc
=======
//     tests/mac/audio_capture_test.cc compat/media/audio/{capture,capture_coreaudio,engine,sink_file,sink_coreaudio,shared_state,devices,devices_coreaudio}.cc
>>>>>>> d4dfd4ccb (Audio slice 4: device enumeration and routing (DeviceRouter, CoreAudio backend), default/selected device following for output, shared input gain and microphone mute)
//     -framework AudioToolbox -framework CoreAudio -framework CoreFoundation -o audio_capture_test
// and on the Linux host with the host stubs (capture_coreaudio.cc is not built there):
//   c++ -std=gnu++20 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio -pthread
//     tests/mac/audio_capture_test.cc compat/media/audio/capture.cc compat/media/audio/engine.cc
//     compat/media/audio/sink_file.cc compat/media/audio/shared_state.cc -o audio_capture_test

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "capture.h"
#include "capture_ring.h"

using namespace gesher::media;

namespace {

int failures = 0;

void Expect(bool ok, const std::string& what) {
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) failures++;
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

constexpr double kToneHz = 440.0;
constexpr uint32_t kRate = 48000;
constexpr size_t kBlock = 256;  // the callback's block

// The tone sample at frame n (both channels), float.
float ToneAt(uint64_t n) { return static_cast<float>(0.5 * std::sin(2 * M_PI * kToneHz * static_cast<double>(n) / kRate)); }

// A producer thread that plays the device's callback: `blocks` blocks of kBlock stereo
// frames of the tone, one per block period (real time when paced).
class Producer {
 public:
  Producer(InputRing* ring, uint64_t blocks, bool paced) : ring_(ring), blocks_(blocks), paced_(paced) {}
  void Start() { thread_ = std::thread([this] { Run(); }); }
  void Stop() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
  }
  ~Producer() { Stop(); }
  bool finished() const { return finished_.load(); }
  std::atomic<uint64_t> signals{0};

 private:
  void Run() {
    std::vector<float> block(kBlock * ring_->channels());
    auto next = std::chrono::steady_clock::now();
    for (uint64_t b = 0; b < blocks_ && !stop_.load(); b++) {
      for (size_t i = 0; i < kBlock; i++) {
        const float v = ToneAt(b * kBlock + i);
        for (uint32_t c = 0; c < ring_->channels(); c++) block[i * ring_->channels() + c] = v;
      }
      ring_->Write(block.data(), kBlock);
      signals.fetch_add(1);
      if (paced_) {
        next += std::chrono::microseconds(static_cast<int64_t>(1e6 * kBlock / kRate));
        std::this_thread::sleep_until(next);
      }
    }
    finished_.store(true);
  }
  InputRing* ring_;
  uint64_t blocks_;
  bool paced_;
  std::atomic<bool> stop_{false}, finished_{false};
  std::thread thread_;
};

int Ring() {
  // 1) Concurrent, ring (1<<13 frames) far smaller than the stream (1 s): wraps many times.
  {
    InputRing ring(2, 1 << 13);
    const uint64_t blocks = kRate / kBlock;  // 187 blocks = 47872 frames
    Producer producer(&ring, blocks, /*paced=*/true);
    std::vector<float> got;
    producer.Start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((!producer.finished() || ring.Available() != 0) && std::chrono::steady_clock::now() < deadline) {
      ring.Pull(&got);
      SleepMs(2);
    }
    ring.Pull(&got);
    producer.Stop();
    const uint64_t frames = got.size() / 2;
    Expect(frames == blocks * kBlock, "ring: every frame arrived (" + std::to_string(frames) + " of " +
                                          std::to_string(blocks * kBlock) + ")");
    bool exact = true;
    for (uint64_t n = 0; n < frames && exact; n++) exact = got[n * 2] == ToneAt(n) && got[n * 2 + 1] == ToneAt(n);
    Expect(exact, "ring: samples in order and bit-exact across wraps");
    Expect(ring.overruns() == 0 && ring.overrun_frames() == 0, "ring: no overruns with a draining consumer");
    Expect(ring.underruns() == 0, "ring: Pull never counts an underrun");
    Expect(ring.frames_written() == ring.frames_read(), "ring: frames written == frames read");
  }
  // 2) Overrun: no consumer. 8192-frame ring, 10 blocks of 1000 frames: blocks 0..7 fit
  // (8000), block 8 keeps 192 and drops 808, block 9 is dropped whole: 2 overruns,
  // 1808 frames dropped, and what is kept is the OLDEST 8192 frames, intact.
  {
    InputRing ring(1, 8192);
    std::vector<float> block(1000);
    uint64_t n = 0;
    for (int b = 0; b < 10; b++) {
      for (float& v : block) v = static_cast<float>(n++);
      ring.Write(block.data(), block.size());
    }
    Expect(ring.overruns() == 2, "overrun: one counted per dropping Write (got " + std::to_string(ring.overruns()) + ")");
    Expect(ring.overrun_frames() == 1808, "overrun: dropped frames counted (got " + std::to_string(ring.overrun_frames()) + ")");
    std::vector<float> got;
    ring.Pull(&got);
    bool oldest = got.size() == 8192;
    for (size_t i = 0; i < got.size() && oldest; i++) oldest = got[i] == static_cast<float>(i);
    Expect(oldest, "overrun: the kept frames are the oldest 8192, contiguous");
    // The ring is empty and usable again.
    block.assign(100, 7.0f);
    ring.Write(block.data(), 100);
    Expect(ring.Available() == 100 && ring.overruns() == 2, "overrun: the ring accepts frames again after a drain");
  }
  // 3) Underrun: Read asks for more than there is.
  {
    InputRing ring(1, 1024);
    std::vector<float> src(300, 1.0f), dst(500, -1.0f);
    ring.Write(src.data(), src.size());
    const size_t n = ring.Read(dst.data(), 500);
    Expect(n == 300, "underrun: Read returns what there is");
    Expect(ring.underruns() == 1 && ring.underrun_frames() == 200, "underrun: counted exactly (1 underrun, 200 frames)");
    ring.Read(dst.data(), 0);
    Expect(ring.underruns() == 1, "underrun: a Read of nothing is not one");
    ring.WriteSilence(10);
    std::vector<float> got;
    ring.Pull(&got);
    bool zeros = got.size() == 10;
    for (float v : got) zeros = zeros && v == 0.0f;
    Expect(zeros, "silence block: WriteSilence keeps the position and writes zeros");
  }
  return failures == 0 ? 0 : 1;
}

#ifndef __APPLE__
// Host stand-in for the platform source, used by the stream test: capture.cc's
// OpenSource asks for the WASAPI one; here it is a 48 kHz stereo float source fed by a
// Producer through an InputRing, with the CaptureSource contract (Start/Stop/Pull/
// WaitForData/Interrupt) the CoreAudio source implements.
class HostSource : public CaptureSource {
 public:
  HostSource() : ring_(2, 1 << 15), producer_(&ring_, 1000000, true) {}
  ~HostSource() override { producer_.Stop(); }
  uint32_t rate() const override { return kRate; }
  uint32_t channels() const override { return 2; }
  std::string Describe() const override { return "host loopback test source"; }
  std::string DeviceName() const override { return "host loopback"; }
  SourceCounters counters() const override {
    SourceCounters c;
    c.frames = ring_.frames_written();
    c.overruns = ring_.overruns();
    c.overrun_frames = ring_.overrun_frames();
    return c;
  }
  bool Start() override {
    if (!running_) producer_.Start();
    running_ = true;
    return true;
  }
  void Stop() override {}  // the producer keeps the position honest; the engine just stops pulling
  bool Pull(std::vector<float>* out) override {
    ring_.Pull(out);
    return true;
  }

 private:
  InputRing ring_;
  Producer producer_;
  bool running_ = false;
};
}  // namespace

namespace gesher::media {
std::unique_ptr<CaptureSource> OpenWasapiCapture(bool, std::string*) { return std::make_unique<HostSource>(); }
bool HasWasapiCaptureEndpoint(std::string* name) {
  if (name != nullptr) *name = "host loopback";
  return true;
}
void CaptureComInit() {}
}  // namespace gesher::media

namespace {
#endif  // !__APPLE__

// Records `seconds` of the default source through the capture engine as 24 kHz mono S16.
// Returns the samples; `*opened` false (with `*why`) when the engine has no source.
std::vector<int16_t> Record(double seconds, bool* opened, std::string* why, CaptureStats* stats) {
  CaptureParams params;
  params.sample_rate = 24000;
  params.channels = 1;
  params.format = PcmFormat::kS16;
  params.name = "audio_capture_test";
  std::string error;
  std::shared_ptr<CaptureStream> stream = OpenCapture(params, &error);
  if (stream == nullptr) {
    *opened = false;
    *why = error;
    return {};
  }
  *opened = true;
  Expect(stream->Start() == kOk, "stream: Start");
  const size_t want = static_cast<size_t>(seconds * params.sample_rate);
  std::vector<int16_t> pcm(want);
  size_t have = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(seconds * 1000) + 4000);
  while (have < want && std::chrono::steady_clock::now() < deadline) {
    const ssize_t n = stream->Read(reinterpret_cast<uint8_t*>(pcm.data()) + have * 2, (want - have) * 2, true);
    if (n <= 0) break;
    have += static_cast<size_t>(n) / 2;
  }
  pcm.resize(have);
  *stats = stream->stats();
  stream->Stop();
  stream->Release();
  return pcm;
}

int Stream() {
#ifdef __APPLE__
  std::string name;
  if (!HasCoreAudioCaptureEndpoint(&name)) {
    printf("STREAM: no input device on this machine; stream check skipped (a pass on hosted CI)\n");
    return 0;
  }
  printf("STREAM: input device \"%s\"\n", name.c_str());
  bool opened = false;
  std::string why;
  CaptureStats stats;
  const std::vector<int16_t> pcm = Record(1.0, &opened, &why, &stats);
  if (!opened) {
    // A device exists but opening failed (e.g. microphone permission): report, do not fail.
    printf("STREAM: device present but the engine could not open it: %s (a pass; see the log)\n", why.c_str());
    return 0;
  }
  Expect(pcm.size() >= 20000, "stream: the engine delivered >= 20000 of 24000 frames (got " + std::to_string(pcm.size()) + ")");
  Expect(stats.overruns == 0, "stream: no overruns (got " + std::to_string(stats.overruns) + ")");
  return failures == 0 ? 0 : 1;
#else
  bool opened = false;
  std::string why;
  CaptureStats stats;
  const std::vector<int16_t> pcm = Record(1.0, &opened, &why, &stats);
  Expect(opened, "stream: the engine opened the source (" + why + ")");
  if (!opened) return 1;
  Expect(pcm.size() == 24000, "stream: 1 s at 24 kHz is 24000 frames (got " + std::to_string(pcm.size()) + ")");
  // Frequency by zero crossings, level by RMS, over the middle (skip the first 100 ms).
  size_t crossings = 0, from = 2400, to = pcm.size();
  double sum = 0;
  for (size_t i = from + 1; i < to; i++) {
    if ((pcm[i - 1] < 0) != (pcm[i] < 0)) crossings++;
    sum += static_cast<double>(pcm[i]) * pcm[i];
  }
  const double seconds = static_cast<double>(to - from) / 24000;
  const double hz = static_cast<double>(crossings) / 2 / seconds;
  const double rms = std::sqrt(sum / static_cast<double>(to - from)) / 32767.0;
  printf("      measured %.1f Hz, rms %.4f (expected %.0f Hz, rms %.4f)\n", hz, rms, kToneHz, 0.5 / std::sqrt(2.0));
  Expect(std::fabs(hz - kToneHz) < 4, "stream: the recorded tone is 440 Hz");
  Expect(std::fabs(rms - 0.5 / std::sqrt(2.0)) < 0.05, "stream: the recorded level is right (0.5 peak)");
  Expect(stats.overruns == 0 && stats.lost_frames == 0, "stream: no overruns, no lost frames");
  Expect(stats.captured_frames >= 24000, "stream: captured_frames covers the read (" + std::to_string(stats.captured_frames) + ")");
  const InputInfo info = GetInputInfo();
  Expect(info.device && info.sample_rate == kRate && info.channels == 2, "stream: GetInputInfo describes the source (" + info.description + ")");
  return failures == 0 ? 0 : 1;
#endif
}

#ifdef __APPLE__
int Device() {
  std::string error;
  std::unique_ptr<CaptureSource> source = OpenCoreAudioCapture(&error);
  if (source == nullptr) {
    printf("DEVICE: no CoreAudio input on this machine: %s (a pass on hosted CI)\n", error.c_str());
    Expect(!error.empty(), "device: a failed open says why");
    return failures == 0 ? 0 : 1;
  }
  printf("DEVICE: %s\n", source->Describe().c_str());
  Expect(source->rate() >= 8000 && source->channels() >= 1 && source->channels() <= 2, "device: rate and channels are sane");
  if (!source->Start()) {
    printf("DEVICE: Start failed (microphone permission not granted?); see the log (a pass)\n");
    return failures == 0 ? 0 : 1;
  }
  std::vector<float> got;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (std::chrono::steady_clock::now() < end) {
    source->WaitForData(100);
    source->Pull(&got);
  }
  source->Stop();
  source->Pull(&got);
  const SourceCounters c = source->counters();
  const double frames = static_cast<double>(got.size()) / source->channels();
  printf("DEVICE: %.0f frames in 1 s at %u Hz; overruns %llu, render errors %llu\n", frames, source->rate(),
         static_cast<unsigned long long>(c.overruns), static_cast<unsigned long long>(c.render_errors));
  Expect(frames > 0.5 * source->rate() && frames < 1.5 * source->rate(), "device: about one second of frames arrived");
  Expect(c.overruns == 0, "device: no overruns with a draining consumer");
  return failures == 0 ? 0 : 1;
}

int Hardware(int seconds) {
  std::string error;
  std::unique_ptr<CaptureSource> source = OpenCoreAudioCapture(&error);
  Expect(source != nullptr, "hardware: the default input opened (" + error + ")");
  if (source == nullptr) return 1;
  printf("HARDWARE: %s\n", source->Describe().c_str());
  Expect(source->Start(), "hardware: Start (grant the microphone permission to the terminal if it fails)");
  std::vector<float> got;
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (std::chrono::steady_clock::now() < end) {
    source->WaitForData(100);
    source->Pull(&got);
  }
  source->Stop();
  source->Pull(&got);
  const SourceCounters c = source->counters();
  const double frames = static_cast<double>(got.size()) / source->channels();
  const double expected = static_cast<double>(seconds) * source->rate();
  double peak = 0;
  for (float v : got) peak = std::max(peak, static_cast<double>(std::fabs(v)));
  printf("HARDWARE: %.0f frames (expected ~%.0f); overruns %llu, render errors %llu, peak %.4f\n", frames, expected,
         static_cast<unsigned long long>(c.overruns), static_cast<unsigned long long>(c.render_errors), peak);
  Expect(frames > 0.95 * expected && frames < 1.05 * expected, "hardware: frames within 5% of rate x seconds");
  Expect(c.overruns == 0 && c.render_errors == 0, "hardware: zero overruns, zero render errors");
  Expect(peak > 0.0, "hardware: the signal is not all zeros (silence means the microphone permission is missing)");
  return failures == 0 ? 0 : 1;
}
#endif

}  // namespace

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "ring";
  int rc;
  if (strcmp(mode, "ring") == 0) {
    rc = Ring();
  } else if (strcmp(mode, "stream") == 0) {
    rc = Stream();
#ifdef __APPLE__
  } else if (strcmp(mode, "device") == 0) {
    rc = Device();
  } else if (strcmp(mode, "hardware") == 0) {
    rc = Hardware(argc > 2 ? atoi(argv[2]) : 10);
#endif
  } else {
    fprintf(stderr, "usage: audio_capture_test ring | stream | device | hardware [seconds] (device, hardware: macOS)\n");
    return 2;
  }
  printf("audio_capture_test %s: %s\n", mode, rc == 0 ? "all passed" : "failed");
  return rc;
}
