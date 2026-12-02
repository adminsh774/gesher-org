// Darwin audio slice 1 (compat/media/audio): the Null and WAV-capture sinks, and the
// Engine's tone through them, with no audio hardware.
//
//   audio_tone_test capture [dir]   GESHER_AUDIO_CAPTURE=dir: a 1 s 440 Hz stereo 16-bit
//                                   44.1 kHz tone through the Engine into the capture
//                                   sink; the WAV is checked for its format, duration and
//                                   FFT peak (the Windows tone test's assertions)
//   audio_tone_test null            no capture, no device: the Engine opens the Null
//                                   sink with a reason ("CoreAudio sink not yet
//                                   implemented"); the tone plays to its end by the clock
//                                   and the output says what it is
//
// Exit 0 when every check passed. Built by macos-probe.yml directly:
//   clang++ -std=gnu++17 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio \
//     tests/mac/audio_tone_test.cc compat/media/audio/{engine,sink_file,shared_state}.cc -o audio_tone_test

#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "engine.h"
#include "sink.h"

using namespace gesher::media;

namespace {

int failures = 0;

void Expect(bool ok, const std::string& what) {
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) failures++;
}

void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

constexpr uint32_t kToneRate = 44100;  // not the sink's 48000: the Engine resamples
constexpr double kToneHz = 440.0;
constexpr double kToneSeconds = 1.0;
constexpr double kAmplitude = 0.5;

std::vector<int16_t> Tone() {
  size_t frames = static_cast<size_t>(kToneSeconds * kToneRate);
  std::vector<int16_t> pcm(frames * 2);
  for (size_t i = 0; i < frames; i++) {
    double v = kAmplitude * std::sin(2 * M_PI * kToneHz * static_cast<double>(i) / kToneRate);
    int16_t s = static_cast<int16_t>(std::lround(32767 * v));
    pcm[i * 2] = pcm[i * 2 + 1] = s;
  }
  return pcm;
}

// Plays the tone through the Engine; returns the wall time the play took in ms and the
// track's final position.
bool PlayTone(int64_t* ms, uint32_t* position) {
  std::vector<int16_t> pcm = Tone();
  size_t frames = pcm.size() / 2;
  TrackParams p;
  p.sample_rate = kToneRate;
  p.channels = 2;
  p.format = PcmFormat::kS16;
  p.capacity_frames = kToneRate / 10;  // 100 ms streaming buffer
  p.name = "audio_tone_test";
  std::string error;
  auto t = CreateTrack(p, &error);
  if (t == nullptr) {
    Expect(false, "CreateTrack: " + error);
    return false;
  }
  auto start = std::chrono::steady_clock::now();
  t->Start();
  ssize_t n = t->Write(pcm.data(), pcm.size() * sizeof(int16_t), true);
  Expect(n == static_cast<ssize_t>(pcm.size() * sizeof(int16_t)), "blocking write took the whole tone");
  t->Stop();
  for (int i = 0; i < 400 && !t->stopped(); i++) SleepMs(10);
  *ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  *position = t->Position();
  Expect(t->stopped(), "the track drained and stopped");
  t->Release();
  SleepMs(200);  // the capture sink writes whole periods; let the last one land
  (void)frames;
  return true;
}

// --- WAV check -----------------------------------------------------------------------

struct Wav {
  uint16_t channels = 0, bits = 0;
  uint32_t rate = 0;
  std::vector<int16_t> left;
};

bool ReadWav(const std::string& path, Wav* w) {
  FILE* f = fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  std::vector<uint8_t> file;
  uint8_t buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) file.insert(file.end(), buf, buf + n);
  fclose(f);
  if (file.size() < 44 || memcmp(file.data(), "RIFF", 4) != 0 || memcmp(file.data() + 8, "WAVE", 4) != 0) return false;
  size_t data_off = 0, data_len = 0;
  for (size_t off = 12; off + 8 <= file.size();) {
    uint32_t len;
    memcpy(&len, file.data() + off + 4, 4);
    if (memcmp(file.data() + off, "fmt ", 4) == 0) {
      memcpy(&w->channels, file.data() + off + 10, 2);
      memcpy(&w->rate, file.data() + off + 12, 4);
      memcpy(&w->bits, file.data() + off + 22, 2);
    } else if (memcmp(file.data() + off, "data", 4) == 0) {
      data_off = off + 8;
      data_len = std::min<size_t>(len, file.size() - data_off);
      break;
    }
    off += 8 + len + (len & 1);
  }
  if (w->channels == 0 || w->bits != 16) return false;
  size_t frames = data_len / (2 * w->channels);
  w->left.resize(frames);
  for (size_t i = 0; i < frames; i++) memcpy(&w->left[i], file.data() + data_off + i * 2 * w->channels, 2);
  return true;
}

void Fft(std::vector<std::complex<double>>& a) {
  size_t n = a.size();
  for (size_t i = 1, j = 0; i < n; i++) {
    size_t bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(a[i], a[j]);
  }
  for (size_t len = 2; len <= n; len <<= 1) {
    double ang = -2 * M_PI / static_cast<double>(len);
    std::complex<double> wl(std::cos(ang), std::sin(ang));
    for (size_t i = 0; i < n; i += len) {
      std::complex<double> w(1);
      for (size_t j = 0; j < len / 2; j++) {
        std::complex<double> u = a[i + j], v = a[i + j + len / 2] * w;
        a[i + j] = u + v;
        a[i + j + len / 2] = u - v;
        w *= wl;
      }
    }
  }
}

int Capture(const char* dir) {
  setenv("GESHER_AUDIO_CAPTURE", dir, 1);
  unsetenv("GESHER_AUDIO");
  int64_t ms = 0;
  uint32_t position = 0;
  if (!PlayTone(&ms, &position)) return 1;
  OutputInfo info = GetOutputInfo();
  printf("output: %s\n", info.description.c_str());
  Expect(info.description.rfind("capture to ", 0) == 0, "the Engine's output is the capture sink");
  Expect(info.sample_rate == 48000 && info.channels == 2, "the capture sink is 48000 Hz stereo");
  const size_t frames = static_cast<size_t>(kToneSeconds * kToneRate);
  Expect(position == frames, "track position " + std::to_string(position) + " of " + std::to_string(frames) + " frames");
  Expect(ms >= kToneSeconds * 1000 * 0.9, "the tone took the clock's time: " + std::to_string(ms) + " ms");

  // "capture to <path> (48000 Hz, ..."
  std::string path = info.description.substr(11);
  path = path.substr(0, path.rfind(" ("));
  Wav w;
  if (!ReadWav(path, &w)) {
    Expect(false, "WAV readable at " + path);
    return 1;
  }
  Expect(w.rate == 48000 && w.channels == 2 && w.bits == 16, "WAV is 16-bit stereo 48000 Hz");
  double total = static_cast<double>(w.left.size()) / w.rate;
  // Loud region: from the first to the last sample above 2% of full scale.
  size_t first = w.left.size(), last = 0;
  for (size_t i = 0; i < w.left.size(); i++) {
    if (std::abs(w.left[i]) > 655) {
      if (first == w.left.size()) first = i;
      last = i;
    }
  }
  double loud = first < last ? static_cast<double>(last - first) / w.rate : 0;
  char line[160];
  snprintf(line, sizeof(line), "duration: file %.3f s, tone %.3f s (expected %.1f s +-0.1)", total, loud, kToneSeconds);
  Expect(total >= kToneSeconds && std::fabs(loud - kToneSeconds) <= 0.1, line);

  // FFT peak over 2^15 samples from the middle of the tone.
  const size_t n = 1 << 15;
  double peak_hz = 0, peak_level = 0;
  if (last > first && last - first > n + 4800) {
    size_t start = first + (last - first - n) / 2;
    std::vector<std::complex<double>> a(n);
    int16_t maxv = 0;
    for (size_t i = 0; i < n; i++) {
      double win = 0.5 - 0.5 * std::cos(2 * M_PI * static_cast<double>(i) / (n - 1));  // Hann
      a[i] = w.left[start + i] * win;
      maxv = std::max<int16_t>(maxv, std::abs(w.left[start + i]));
    }
    Fft(a);
    size_t best = 1;
    for (size_t k = 1; k < n / 2; k++) if (std::abs(a[k]) > std::abs(a[best])) best = k;
    peak_hz = static_cast<double>(best) * w.rate / n;
    peak_level = maxv / 32768.0;
  }
  snprintf(line, sizeof(line), "FFT peak %.2f Hz (expected %.0f Hz +-2), sample peak %.3f (expected %.2f +-10%%)",
           peak_hz, kToneHz, peak_level, kAmplitude);
  Expect(std::fabs(peak_hz - kToneHz) <= 2.0 && std::fabs(peak_level - kAmplitude) <= kAmplitude * 0.1, line);
  return failures == 0 ? 0 : 1;
}

int Null() {
  unsetenv("GESHER_AUDIO_CAPTURE");
  unsetenv("GESHER_AUDIO");
  int64_t ms = 0;
  uint32_t position = 0;
  if (!PlayTone(&ms, &position)) return 1;
  OutputInfo info = GetOutputInfo();
  printf("output: %s\n", info.description.c_str());
  Expect(info.description.rfind("none (CoreAudio sink not yet implemented)", 0) == 0,
         "the output is the Null sink and says why");
  const size_t frames = static_cast<size_t>(kToneSeconds * kToneRate);
  Expect(position == frames, "track position " + std::to_string(position) + " of " + std::to_string(frames) + " frames");
  Expect(ms >= kToneSeconds * 1000 * 0.9, "the Null sink is paced by the clock: " + std::to_string(ms) + " ms");
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "capture";
  int rc;
  if (strcmp(mode, "capture") == 0) {
    rc = Capture(argc > 2 ? argv[2] : "audio-capture/");
  } else if (strcmp(mode, "null") == 0) {
    rc = Null();
  } else {
    fprintf(stderr, "usage: audio_tone_test capture [dir] | null\n");
    return 2;
  }
  printf("audio_tone_test %s: %s\n", mode, rc == 0 ? "all passed" : "failed");
  return rc;
}
