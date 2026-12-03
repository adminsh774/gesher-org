// Gesher media: the CoreAudio input source (capture.h CaptureSource), audio
// slice 3: what A2's output sink (sink_coreaudio.cc) is for playback.
//
// One AUHAL unit (kAudioUnitSubType_HALOutput) with input enabled on bus 1 and
// output disabled on bus 0, on the default input device, float32 interleaved at
// the device's nominal rate: the same API family and the same format as the
// output side, so the A2 deprecation check covers it (none of AudioComponent*,
// kAudioOutputUnitProperty_EnableIO / SetInputCallback / CurrentDevice,
// AudioUnitRender is deprecated; the CI build is -Wall -Werror, so a deprecated
// declaration fails it). The raw AudioDeviceCreateIOProcID path stays the
// documented fallback and is not needed.
//
// Exactly one resampling stage, as on output: rate() is the device's rate and
// the unit's client format is that rate, so CoreAudio does not resample;
// CaptureStream::Push converts to each recorder's rate/channels/format.
//
// The device's real-time input callback calls AudioUnitRender into a
// preallocated buffer and writes it into an InputRing (capture_ring.h) without
// locking or allocating; the capture engine's thread drains it with Pull().
// A full ring drops the newest block and counts an overrun (counters()), the
// output sink's discipline mirrored. A block that cannot be rendered is
// answered with silence of its length and counted (render_errors) so the
// stream position stays honest.
//
// Not here (later slices): following the default input device, per-app
// microphone permission prompts (macOS asks on first Start; until granted AUHAL
// delivers silence or AudioOutputUnitStart fails and the error says so),
// buffer tuning beyond the default, loopback.

#include "platform.h"

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "capture.h"
#include "capture_ring.h"
#include "devices.h"
#include "log.h"

namespace gesher::media {

void CaptureComInit() {}

namespace {

#if defined(MAC_OS_VERSION_12_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_12_0
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMain;
#else
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMaster;
#endif

constexpr AudioUnitElement kInputBus = 1;
constexpr AudioUnitElement kOutputBus = 0;
constexpr uint32_t kMaxChannels = 2;
constexpr size_t kRingFrames = 32768;  // power of two; ~680 ms at 48 kHz
constexpr UInt32 kMaxSliceFrames = 4096;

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
    return "Gesher audio input";
  }
  char buf[256] = {0};
  const bool ok = CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
  CFRelease(name);
  return ok && buf[0] != 0 ? std::string(buf) : std::string("Gesher audio input");
}

// The input device to open: the router's route (the selected input, else the
// default), or kAudioObjectUnknown. An open source stays on its device: device
// loss is a terminal error (capture.h), a route change applies to the next open.
AudioObjectID DefaultInput() {
  if (DeviceRouter* router = SystemDeviceRouter()) {
    return static_cast<AudioObjectID>(router->Route(Direction::kInput));
  }
  AudioObjectID device = kAudioObjectUnknown;
  if (!GetProperty(kAudioObjectSystemObject, Address(kAudioHardwarePropertyDefaultInputDevice), &device)) {
    return kAudioObjectUnknown;
  }
  return device;
}

// Input channels of a device (0 when it has no input stream).
uint32_t InputChannelsOf(AudioObjectID device) {
  AudioObjectPropertyAddress address = Address(kAudioDevicePropertyStreamConfiguration, kAudioObjectPropertyScopeInput);
  UInt32 size = 0;
  if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr || size < sizeof(AudioBufferList)) {
    return 0;
  }
  std::vector<uint8_t> raw(size);
  auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
  if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) return 0;
  uint32_t channels = 0;
  for (UInt32 i = 0; i < list->mNumberBuffers; i++) channels += list->mBuffers[i].mNumberChannels;
  return channels;
}

class CoreAudioCapture : public CaptureSource {
 public:
  CoreAudioCapture() = default;

  ~CoreAudioCapture() override {
    if (listening_) {
      const AudioObjectPropertyAddress alive = Address(kAudioDevicePropertyDeviceIsAlive);
      AudioObjectRemovePropertyListener(device_, &alive, &CoreAudioCapture::AliveChanged, this);
    }
    if (unit_ != nullptr) {
      if (started_) AudioOutputUnitStop(unit_);  // returns once no callback is running
      if (initialized_) AudioUnitUninitialize(unit_);
      AudioComponentInstanceDispose(unit_);
    }
    if (sem_ != nullptr) dispatch_release(sem_);
    if (ring_ != nullptr && (ring_->overruns() != 0 || render_errors_.load() != 0)) {
      MEDIA_LOGW("audio input closed: %llu overruns (%llu frames dropped), %llu render errors",
                 static_cast<unsigned long long>(ring_->overruns()),
                 static_cast<unsigned long long>(ring_->overrun_frames()),
                 static_cast<unsigned long long>(render_errors_.load()));
    }
    if (holds_slot_) live_.store(false);
  }

  // Opens the unit on the default input device, initialized and not started.
  bool Open(std::string* error) {
    // One AUHAL input unit per process.
    bool expected = false;
    if (!live_.compare_exchange_strong(expected, true)) {
      *error = "an AUHAL input unit is already open in this process";
      return false;
    }
    holds_slot_ = true;
    const AudioObjectID device = DefaultInput();
    if (device == kAudioObjectUnknown) {
      *error = "no default input device";
      return false;
    }
    device_ = device;
    const uint32_t device_channels = InputChannelsOf(device);
    if (device_channels == 0) {
      *error = "the default input device has no input channels";
      return false;
    }
    channels_ = std::min(device_channels, kMaxChannels);
    Float64 nominal = 0;
    if (!GetProperty(device, Address(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeInput), &nominal) ||
        nominal < 8000 || nominal > 384000) {
      *error = "the default input device reports no usable sample rate";
      return false;
    }
    rate_ = static_cast<uint32_t>(std::lround(nominal));
    name_ = DeviceNameOf(device);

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
    // Input on (bus 1), output off (bus 0): both before the device is set.
    UInt32 on = 1, off = 0;
    s = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, kInputBus, &on,
                             sizeof(on));
    if (s != noErr) {
      *error = "AUHAL cannot enable input: " + Status(s);
      return false;
    }
    s = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, kOutputBus, &off,
                             sizeof(off));
    if (s != noErr) {
      *error = "AUHAL cannot disable output: " + Status(s);
      return false;
    }
    AudioObjectID dev = device;
    s = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev,
                             sizeof(dev));
    if (s != noErr) {
      *error = "AUHAL cannot use the input device: " + Status(s);
      return false;
    }
    // The client format, on the output scope of bus 1 (what the unit hands us):
    // float32, interleaved, the device's rate and (up to 2) channels.
    AudioStreamBasicDescription format = {};
    format.mSampleRate = static_cast<Float64>(rate_);
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    format.mChannelsPerFrame = channels_;
    format.mBitsPerChannel = 32;
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = channels_ * sizeof(float);
    format.mBytesPerPacket = format.mBytesPerFrame;
    s = AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, kInputBus, &format,
                             sizeof(format));
    if (s != noErr) {
      *error = "AUHAL refused float32 x" + std::to_string(channels_) + " at " + std::to_string(rate_) +
               " Hz: " + Status(s);
      return false;
    }
    UInt32 slice = kMaxSliceFrames;
    AudioUnitSetProperty(unit_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &slice,
                         sizeof(slice));
    UInt32 size = sizeof(slice);
    if (AudioUnitGetProperty(unit_, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &slice,
                             &size) != noErr || slice == 0) {
      slice = kMaxSliceFrames;
    }
    max_frames_ = slice;
    scratch_.assign(static_cast<size_t>(max_frames_) * channels_, 0.0f);
    ring_ = std::make_unique<InputRing>(channels_, kRingFrames);
    sem_ = dispatch_semaphore_create(0);

    AURenderCallbackStruct callback = {&CoreAudioCapture::InputCallback, this};
    s = AudioUnitSetProperty(unit_, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &callback,
                             sizeof(callback));
    if (s != noErr) {
      *error = "AUHAL input callback: " + Status(s);
      return false;
    }
    s = AudioUnitInitialize(unit_);
    if (s != noErr) {
      *error = "AudioUnitInitialize failed: " + Status(s);
      return false;
    }
    initialized_ = true;
    const AudioObjectPropertyAddress alive = Address(kAudioDevicePropertyDeviceIsAlive);
    listening_ = AudioObjectAddPropertyListener(device, &alive, &CoreAudioCapture::AliveChanged, this) == noErr;
    return true;
  }

  uint32_t rate() const override { return rate_; }
  uint32_t channels() const override { return channels_; }
  std::string DeviceName() const override { return name_; }
  std::string Describe() const override {
    return "CoreAudio (AUHAL) capture on " + name_ + ": " + std::to_string(rate_) + " Hz, " +
           std::to_string(channels_) + " channels, float32";
  }
  SourceCounters counters() const override {
    SourceCounters c;
    c.frames = ring_ != nullptr ? ring_->frames_written() + ring_->overrun_frames() : 0;
    c.overruns = ring_ != nullptr ? ring_->overruns() : 0;
    c.overrun_frames = ring_ != nullptr ? ring_->overrun_frames() : 0;
    c.render_errors = render_errors_.load(std::memory_order_relaxed);
    return c;
  }

  bool Start() override {
    if (gone_.load(std::memory_order_acquire)) return false;
    if (started_) return true;
    const OSStatus s = AudioOutputUnitStart(unit_);
    if (s != noErr) {
      MEDIA_LOGW("audio input: AudioOutputUnitStart failed: %s (microphone permission?)", Status(s).c_str());
      return false;
    }
    started_ = true;
    return true;
  }

  void Stop() override {
    if (!started_) return;
    AudioOutputUnitStop(unit_);  // returns once no callback is running
    started_ = false;
  }

  bool Pull(std::vector<float>* out) override {
    ring_->Pull(out);
    // Frames that arrived before the device went away are delivered first.
    return !gone_.load(std::memory_order_acquire) || ring_->Available() != 0;
  }

  bool WaitForData(int timeout_ms) override {
    if (ring_->Available() != 0) return true;
    dispatch_semaphore_wait(sem_, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeout_ms) * 1000000));
    return true;
  }

  void Interrupt() override {
    if (sem_ != nullptr) dispatch_semaphore_signal(sem_);
  }

 private:
  // The device's real-time thread: render the block, hand it to the ring.
  static OSStatus InputCallback(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* time, UInt32 bus,
                                UInt32 frames, AudioBufferList*) {
    auto* self = static_cast<CoreAudioCapture*>(ref);
    if (frames == 0) return noErr;
    if (frames > self->max_frames_) {
      // Larger than the unit promised: never happens; count it, keep the position.
      self->render_errors_.fetch_add(1, std::memory_order_relaxed);
      self->ring_->WriteSilence(frames);
      self->Signal();
      return noErr;
    }
    AudioBufferList list;
    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = self->channels_;
    list.mBuffers[0].mDataByteSize = frames * self->channels_ * sizeof(float);
    list.mBuffers[0].mData = self->scratch_.data();
    const OSStatus s = AudioUnitRender(self->unit_, flags, time, bus, frames, &list);
    if (s != noErr) {
      self->render_errors_.fetch_add(1, std::memory_order_relaxed);
      self->ring_->WriteSilence(frames);
    } else {
      self->ring_->Write(static_cast<const float*>(list.mBuffers[0].mData), frames);
    }
    self->Signal();
    return noErr;
  }

  void Signal() { dispatch_semaphore_signal(sem_); }

  static OSStatus AliveChanged(AudioObjectID device, UInt32, const AudioObjectPropertyAddress*, void* ref) {
    auto* self = static_cast<CoreAudioCapture*>(ref);
    UInt32 alive = 1;
    if (!GetProperty(device, Address(kAudioDevicePropertyDeviceIsAlive), &alive) || alive == 0) {
      self->gone_.store(true, std::memory_order_release);
      self->Signal();
    }
    return noErr;
  }

  static std::atomic<bool> live_;

  AudioComponentInstance unit_ = nullptr;
  AudioObjectID device_ = kAudioObjectUnknown;
  bool initialized_ = false, listening_ = false, holds_slot_ = false, started_ = false;
  uint32_t rate_ = 48000, channels_ = 1;
  UInt32 max_frames_ = kMaxSliceFrames;
  std::string name_ = "Gesher audio input";
  std::vector<float> scratch_;  // the callback's render target (preallocated)
  std::unique_ptr<InputRing> ring_;
  dispatch_semaphore_t sem_ = nullptr;
  std::atomic<bool> gone_{false};
  std::atomic<uint64_t> render_errors_{0};
};

std::atomic<bool> CoreAudioCapture::live_{false};

}  // namespace

bool HasCoreAudioCaptureEndpoint(std::string* name) {
  const AudioObjectID device = DefaultInput();
  if (device == kAudioObjectUnknown || InputChannelsOf(device) == 0) return false;
  if (name != nullptr) *name = DeviceNameOf(device);
  return true;
}

std::unique_ptr<CaptureSource> OpenCoreAudioCapture(std::string* error) {
  auto source = std::make_unique<CoreAudioCapture>();
  // A failed open releases only a slot it took (the destructor).
  if (!source->Open(error)) return nullptr;
  return source;
}

}  // namespace gesher::media

#endif  // __APPLE__
