// Gesher media: the CoreAudio output sink (sink.h), audio slice 2.
//
// One AUHAL output unit (kAudioUnitSubType_HALOutput) per process, on the
// default output device, float32, the device's nominal rate, 256 frames per
// device callback to start. AUHAL is not deprecated in the macOS SDK: the
// AudioComponent API and kAudioUnitSubType_HALOutput are current, and the one
// renamed constant (kAudioObjectPropertyElementMaster -> ...Main, macOS 12) is
// chosen by SDK below. The CI build is -Wall -Werror, so a deprecated
// declaration in this file fails it (-Wdeprecated-declarations). The raw
// AudioDeviceCreateIOProcID path stays the documented fallback.
//
// Exactly one resampling stage: the sink's rate() is the device's nominal rate
// and the unit's client format is that same rate, so the Engine resamples the
// tracks to it (engine.cc) and CoreAudio does not resample again.
//
// The Engine thread mixes (Mixer::MixGroup takes locks); the device's real-time
// callback must not. So Tick() keeps a lock-free single-producer/single-consumer
// ring full to a target, and the callback only copies out of it. A callback that
// finds the ring short plays silence for the missing frames and counts an
// underrun (underrun_count()).
//
// Following the route (default device or the selected one) is slice 4:
// Sink::RouteChanged asks the DeviceRouter (devices.h). Not here (later slices): buffer tuning,
// per-group volumes (the stream gains are applied in software, as the capture
// sink does), capture. AAudio's exclusive mode is shared on macOS: there is no
// exclusive path.

#include "platform.h"

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "devices.h"
#include "engine.h"
#include "log.h"
#include "shared_state.h"
#include "sink.h"

namespace gesher::media {
namespace {

#if defined(MAC_OS_VERSION_12_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_12_0
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMain;
#else
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMaster;
#endif

constexpr uint32_t kChannels = 2;
constexpr uint32_t kCallbackFrames = 256;       // the device's IO buffer, to start
constexpr uint32_t kRingFrames = 16384;         // power of two
constexpr uint32_t kTargetFrames = 2048;        // what the engine keeps queued (~43 ms at 48 kHz)
constexpr uint32_t kMixChunkFrames = 512;

// Android's AUDIO_DEVICE_OUT_* for AudioDeviceInfo.
constexpr int kOutSpeaker = 0x2;
constexpr int kOutWiredHeadphone = 0x8;
constexpr int kOutBluetoothA2dp = 0x80;
constexpr int kOutAuxDigital = 0x400;  // HDMI, DisplayPort
constexpr int kOutUsbDevice = 0x4000;
// kIOAudioOutputPortSubTypeHeadphones, 'hdpn': the built-in output's headphone jack.
constexpr uint32_t kHeadphonesSource = (uint32_t{'h'} << 24) | (uint32_t{'d'} << 16) | (uint32_t{'p'} << 8) | uint32_t{'n'};

std::string Status(OSStatus s) {
  char buf[48];
  const uint32_t u = static_cast<uint32_t>(s);
  const char c[4] = {static_cast<char>(u >> 24), static_cast<char>(u >> 16), static_cast<char>(u >> 8),
                     static_cast<char>(u)};
  if (isprint(c[0]) && isprint(c[1]) && isprint(c[2]) && isprint(c[3])) {
    snprintf(buf, sizeof(buf), "OSStatus %d '%c%c%c%c'", static_cast<int>(s), c[0], c[1], c[2], c[3]);
  } else {
    snprintf(buf, sizeof(buf), "OSStatus %d", static_cast<int>(s));
  }
  return buf;
}

AudioObjectPropertyAddress Address(AudioObjectPropertySelector selector,
                                   AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return AudioObjectPropertyAddress{selector, scope, kElementMain};
}

template <typename T>
bool GetProperty(AudioObjectID object, AudioObjectPropertyAddress address, T* out) {
  UInt32 size = sizeof(T);
  return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, out) == noErr && size == sizeof(T);
}

std::string DeviceNameOf(AudioObjectID device) {
  CFStringRef name = nullptr;
  if (!GetProperty(device, Address(kAudioObjectPropertyName), &name) || name == nullptr) {
    return "Gesher audio output";
  }
  char buf[256] = {0};
  const bool ok = CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
  CFRelease(name);
  return ok && buf[0] != 0 ? std::string(buf) : std::string("Gesher audio output");
}

int AndroidTypeOf(AudioObjectID device) {
  UInt32 transport = 0;
  if (!GetProperty(device, Address(kAudioDevicePropertyTransportType), &transport)) return kOutSpeaker;
  switch (transport) {
    case kAudioDeviceTransportTypeBluetooth:
    case kAudioDeviceTransportTypeBluetoothLE:
      return kOutBluetoothA2dp;
    case kAudioDeviceTransportTypeUSB:
      return kOutUsbDevice;
    case kAudioDeviceTransportTypeHDMI:
    case kAudioDeviceTransportTypeDisplayPort:
      return kOutAuxDigital;
    case kAudioDeviceTransportTypeBuiltIn: {
      UInt32 source = 0;
      if (GetProperty(device, Address(kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeOutput), &source) &&
          source == kHeadphonesSource) {
        return kOutWiredHeadphone;
      }
      return kOutSpeaker;
    }
    default:
      return kOutSpeaker;
  }
}

class CoreAudioSink : public Sink {
 public:
  CoreAudioSink() : ring_(static_cast<size_t>(kRingFrames) * kChannels, 0.0f) {}

  ~CoreAudioSink() override {
    if (listening_) {
      const AudioObjectPropertyAddress alive = Address(kAudioDevicePropertyDeviceIsAlive);
      AudioObjectRemovePropertyListener(device_, &alive, &CoreAudioSink::AliveChanged, this);
    }
    if (unit_ != nullptr) {
      AudioOutputUnitStop(unit_);  // returns once no callback is running
      if (initialized_) AudioUnitUninitialize(unit_);
      AudioComponentInstanceDispose(unit_);
    }
    if (underruns_.load() != 0) {
      MEDIA_LOGW("audio output closed: %llu underruns, %llu frames of silence filled",
                 static_cast<unsigned long long>(underruns_.load()),
                 static_cast<unsigned long long>(underrun_frames_.load()));
    }
    if (holds_slot_) live_.store(false);
  }

  // Opens the unit on the default output device and starts it (silent until
  // the first Tick primes the ring). False, with `error`, when it cannot.
  bool Open(std::string* error) {
    // One AUHAL unit per process.
    bool expected = false;
    if (!live_.compare_exchange_strong(expected, true)) {
      *error = "an AUHAL output unit is already open in this process";
      return false;
    }
    holds_slot_ = true;
    // The router's route: the selected output device, else the system default
    // (slice 4); the default alone when the router cannot be made.
    AudioObjectID device = kAudioObjectUnknown;
    if (DeviceRouter* router = SystemDeviceRouter()) {
      device = static_cast<AudioObjectID>(router->Route(Direction::kOutput));
    } else {
      GetProperty(kAudioObjectSystemObject, Address(kAudioHardwarePropertyDefaultOutputDevice), &device);
    }
    if (device == kAudioObjectUnknown) {
      *error = "no output device";
      return false;
    }
    device_ = device;
    Float64 nominal = 0;
    if (!GetProperty(device, Address(kAudioDevicePropertyNominalSampleRate), &nominal) || nominal < 8000 ||
        nominal > 384000) {
      *error = "the output device reports no usable sample rate";
      return false;
    }
    rate_ = static_cast<uint32_t>(std::lround(nominal));
    name_ = DeviceNameOf(device);
    type_ = AndroidTypeOf(device);

    AudioComponentDescription desc = {};
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_HALOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent component = AudioComponentFindNext(nullptr, &desc);
    if (component == nullptr) {
      *error = "no AUHAL component";
      return false;
    }
    OSStatus s = AudioComponentInstanceNew(component, &unit_);
    if (s != noErr || unit_ == nullptr) {
      unit_ = nullptr;
      *error = "AudioComponentInstanceNew failed: " + Status(s);
      return false;
    }
    s = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &device,
                             sizeof(device));
    if (s != noErr) {
      *error = "AUHAL cannot use the output device: " + Status(s);
      return false;
    }
    // The client format: float32, interleaved, at the device's rate, which is
    // the rate the Engine mixes at: no second resampler.
    AudioStreamBasicDescription format = {};
    format.mSampleRate = static_cast<Float64>(rate_);
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    format.mChannelsPerFrame = kChannels;
    format.mBitsPerChannel = 32;
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = kChannels * sizeof(float);
    format.mBytesPerPacket = format.mBytesPerFrame;
    s = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format,
                             sizeof(format));
    if (s != noErr) {
      *error = "AUHAL refused float32 stereo at " + std::to_string(rate_) + " Hz: " + Status(s);
      return false;
    }
    AURenderCallbackStruct callback = {&CoreAudioSink::Render, this};
    s = AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback,
                             sizeof(callback));
    if (s != noErr) {
      *error = "AUHAL render callback: " + Status(s);
      return false;
    }
    SetBufferFrames(device);
    s = AudioUnitInitialize(unit_);
    if (s != noErr) {
      *error = "AudioUnitInitialize failed: " + Status(s);
      return false;
    }
    initialized_ = true;

    const AudioObjectPropertyAddress alive = Address(kAudioDevicePropertyDeviceIsAlive);
    listening_ =
        AudioObjectAddPropertyListener(device, &alive, &CoreAudioSink::AliveChanged, this) == noErr;
    s = AudioOutputUnitStart(unit_);
    if (s != noErr) {
      *error = "AudioOutputUnitStart failed: " + Status(s);
      return false;
    }
    return true;
  }

  uint32_t rate() const override { return rate_; }
  uint32_t channels() const override { return kChannels; }
  uint32_t latency_frames() const override { return kTargetFrames + buffer_frames_; }
  std::string DeviceName() const override { return name_; }
  int DeviceType() const override { return type_; }
  uint64_t underrun_count() const override { return underruns_.load(std::memory_order_relaxed); }
  std::string Describe() const override {
    return "CoreAudio (AUHAL) on " + name_ + ": " + std::to_string(rate_) + " Hz, 2 channels, float32, " +
           std::to_string(buffer_frames_) + "-frame callbacks";
  }

  bool RouteChanged() override {
    DeviceRouter* router = SystemDeviceRouter();
    uint64_t target = 0;
    return router != nullptr && router->ShouldReopen(Direction::kOutput, device_, &target);
  }

  bool Tick(Mixer* mixer) override {
    if (gone_.load(std::memory_order_acquire)) return false;
    uint64_t write = write_.load(std::memory_order_relaxed);
    const uint64_t read = read_.load(std::memory_order_acquire);
    while (write - read < kTargetFrames) {
      const size_t frames = std::min<size_t>(kMixChunkFrames, static_cast<size_t>(kTargetFrames - (write - read)));
      Mix(mixer, frames);
      for (size_t i = 0; i < frames; i++) {
        float* dst = &ring_[static_cast<size_t>((write + i) & (kRingFrames - 1)) * kChannels];
        dst[0] = sum_[i * kChannels];
        dst[1] = sum_[i * kChannels + 1];
      }
      write += frames;
      write_.store(write, std::memory_order_release);
      primed_.store(true, std::memory_order_release);
      // `read` is as of the loop's start: the callback only advances it, so
      // the ring (larger than the target) is never overfilled.
    }
    return true;
  }

 private:
  // The groups mixed into sum_ (frames x 2), the stream volumes applied in
  // software as the capture sink does, clamped.
  void Mix(Mixer* mixer, size_t frames) {
    sum_.assign(frames * kChannels, 0.0f);
    buf_.resize(frames * kChannels);
    for (int g = 0; g < kNumGroups; g++) {
      if (!mixer->MixGroup(g, buf_.data(), frames)) continue;
      const float gain = StreamGain(StreamOfGroup(g));
      for (size_t i = 0; i < buf_.size(); i++) sum_[i] += buf_[i] * gain;
    }
    for (float& v : sum_) v = std::clamp(v, -1.0f, 1.0f);
  }

  // The device's IO buffer, to kCallbackFrames within the device's range. The
  // property belongs to the device (other clients see it); failures are not
  // fatal, the achieved size is what Describe() reports.
  void SetBufferFrames(AudioObjectID device) {
    UInt32 frames = kCallbackFrames;
    AudioValueRange range = {};
    if (GetProperty(device, Address(kAudioDevicePropertyBufferFrameSizeRange), &range) && range.mMaximum > 0) {
      frames = static_cast<UInt32>(std::clamp<Float64>(frames, range.mMinimum, range.mMaximum));
    }
    AudioObjectPropertyAddress address = Address(kAudioDevicePropertyBufferFrameSize);
    const OSStatus s = AudioObjectSetPropertyData(device, &address, 0, nullptr, sizeof(frames), &frames);
    if (s != noErr) MEDIA_LOGW("audio output: cannot set the %u-frame buffer: %s", frames, Status(s).c_str());
    UInt32 actual = 0;
    buffer_frames_ = GetProperty(device, address, &actual) && actual > 0 ? actual : frames;
  }

  // The device's real-time thread: copy from the ring, silence for the rest.
  static OSStatus Render(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp*, UInt32, UInt32 frames,
                         AudioBufferList* io) {
    auto* self = static_cast<CoreAudioSink*>(ref);
    if (io->mNumberBuffers != 1 || io->mBuffers[0].mData == nullptr ||
        io->mBuffers[0].mDataByteSize < frames * kChannels * sizeof(float)) {
      for (UInt32 b = 0; b < io->mNumberBuffers; b++) {
        if (io->mBuffers[b].mData != nullptr) memset(io->mBuffers[b].mData, 0, io->mBuffers[b].mDataByteSize);
      }
      if (flags != nullptr) *flags |= kAudioUnitRenderAction_OutputIsSilence;
      return noErr;
    }
    float* out = static_cast<float*>(io->mBuffers[0].mData);
    const uint64_t read = self->read_.load(std::memory_order_relaxed);
    const uint64_t write = self->write_.load(std::memory_order_acquire);
    const size_t available = static_cast<size_t>(write - read);
    const size_t n = std::min<size_t>(available, frames);
    for (size_t i = 0; i < n; i++) {
      const float* src = &self->ring_[static_cast<size_t>((read + i) & (kRingFrames - 1)) * kChannels];
      out[i * kChannels] = src[0];
      out[i * kChannels + 1] = src[1];
    }
    if (n < frames) {
      memset(out + n * kChannels, 0, (frames - n) * kChannels * sizeof(float));
      // Before the first mix there is nothing to be late for.
      if (self->primed_.load(std::memory_order_acquire)) {
        self->underruns_.fetch_add(1, std::memory_order_relaxed);
        self->underrun_frames_.fetch_add(frames - n, std::memory_order_relaxed);
      }
      if (n == 0 && flags != nullptr) *flags |= kAudioUnitRenderAction_OutputIsSilence;
    }
    self->read_.store(read + n, std::memory_order_release);
    return noErr;
  }

  static OSStatus AliveChanged(AudioObjectID device, UInt32, const AudioObjectPropertyAddress*, void* ref) {
    auto* self = static_cast<CoreAudioSink*>(ref);
    UInt32 alive = 1;
    if (!GetProperty(device, Address(kAudioDevicePropertyDeviceIsAlive), &alive) || alive == 0) {
      self->gone_.store(true, std::memory_order_release);
    }
    return noErr;
  }

  // One unit per process (the Engine closes a sink before it opens another).
  static std::atomic<bool> live_;

  AudioComponentInstance unit_ = nullptr;
  AudioObjectID device_ = kAudioObjectUnknown;
  bool initialized_ = false;
  bool listening_ = false;
  bool holds_slot_ = false;
  uint32_t rate_ = 48000;
  uint32_t buffer_frames_ = kCallbackFrames;
  std::string name_ = "Gesher audio output";
  int type_ = kOutSpeaker;

  std::vector<float> ring_;
  std::atomic<uint64_t> write_{0};  // frames ever written (the Engine thread)
  std::atomic<uint64_t> read_{0};   // frames ever read (the device's thread)
  std::atomic<bool> primed_{false};
  std::atomic<bool> gone_{false};
  std::atomic<uint64_t> underruns_{0};
  std::atomic<uint64_t> underrun_frames_{0};
  std::vector<float> sum_, buf_;
};

std::atomic<bool> CoreAudioSink::live_{false};

}  // namespace

std::unique_ptr<Sink> OpenCoreAudioSink(std::string* error) {
  auto sink = std::make_unique<CoreAudioSink>();
  // A failed open releases only a slot it took (the destructor).
  if (!sink->Open(error)) return nullptr;
  return sink;
}

}  // namespace gesher::media

#endif  // __APPLE__
