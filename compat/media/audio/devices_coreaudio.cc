// Gesher media: CoreAudio device enumeration (devices.h), audio slice 4.
//
// Lists the devices that have channels in a direction, names the system
// defaults, and tells the router when either changes: property listeners on
// the system object for the device list and the two default devices. The
// listener only sets a flag through the router's callback; no CoreAudio call
// is made from it.

#include "platform.h"

#ifdef __APPLE__

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>

#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "devices.h"
#include "log.h"

namespace gesher::media {
namespace {

#if defined(MAC_OS_VERSION_12_0) && MAC_OS_X_VERSION_MAX_ALLOWED >= MAC_OS_VERSION_12_0
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMain;
#else
constexpr AudioObjectPropertyElement kElementMain = kAudioObjectPropertyElementMaster;
#endif

// Android's AUDIO_DEVICE_OUT_* / AUDIO_DEVICE_IN_* as AudioDeviceInfo shows them.
constexpr int kOutSpeaker = 0x2;
constexpr int kOutWiredHeadphone = 0x8;
constexpr int kOutBluetoothA2dp = 0x80;
constexpr int kOutAuxDigital = 0x400;
constexpr int kOutUsbDevice = 0x4000;
constexpr int kInBuiltinMic = static_cast<int>(0x80000004u);
constexpr int kInWiredHeadset = static_cast<int>(0x80000010u);
constexpr int kInBluetoothSco = static_cast<int>(0x80000020u);
constexpr int kInHdmi = static_cast<int>(0x80000400u);
constexpr int kInUsbDevice = static_cast<int>(0x80000800u);
constexpr uint32_t kHeadphonesSource = (uint32_t{'h'} << 24) | (uint32_t{'d'} << 16) | (uint32_t{'p'} << 8) | uint32_t{'n'};

AudioObjectPropertyAddress Address(AudioObjectPropertySelector selector,
                                   AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
  return AudioObjectPropertyAddress{selector, scope, kElementMain};
}

template <typename T>
bool GetProperty(AudioObjectID object, AudioObjectPropertyAddress address, T* out) {
  UInt32 size = sizeof(T);
  return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, out) == noErr && size == sizeof(T);
}

AudioObjectPropertyScope ScopeOf(Direction dir) {
  return dir == Direction::kOutput ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
}

uint32_t ChannelsOf(AudioObjectID device, Direction dir) {
  AudioObjectPropertyAddress address = Address(kAudioDevicePropertyStreamConfiguration, ScopeOf(dir));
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

std::string NameOf(AudioObjectID device) {
  CFStringRef name = nullptr;
  if (!GetProperty(device, Address(kAudioObjectPropertyName), &name) || name == nullptr) return "Audio device";
  char buf[256] = {0};
  const bool ok = CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
  CFRelease(name);
  return ok && buf[0] != 0 ? std::string(buf) : std::string("Audio device");
}

int AndroidTypeOf(AudioObjectID device, Direction dir) {
  const bool out = dir == Direction::kOutput;
  UInt32 transport = 0;
  if (!GetProperty(device, Address(kAudioDevicePropertyTransportType), &transport)) {
    return out ? kOutSpeaker : kInBuiltinMic;
  }
  switch (transport) {
    case kAudioDeviceTransportTypeBluetooth:
    case kAudioDeviceTransportTypeBluetoothLE:
      return out ? kOutBluetoothA2dp : kInBluetoothSco;
    case kAudioDeviceTransportTypeUSB:
      return out ? kOutUsbDevice : kInUsbDevice;
    case kAudioDeviceTransportTypeHDMI:
    case kAudioDeviceTransportTypeDisplayPort:
      return out ? kOutAuxDigital : kInHdmi;
    case kAudioDeviceTransportTypeBuiltIn: {
      UInt32 source = 0;
      if (GetProperty(device, Address(kAudioDevicePropertyDataSource, ScopeOf(dir)), &source) &&
          source == kHeadphonesSource) {
        return out ? kOutWiredHeadphone : kInWiredHeadset;
      }
      return out ? kOutSpeaker : kInBuiltinMic;
    }
    default:
      return out ? kOutSpeaker : kInBuiltinMic;
  }
}

class CoreAudioDevices : public DeviceBackend {
 public:
  ~CoreAudioDevices() override {
    for (const AudioObjectPropertySelector selector : kSelectors) {
      const AudioObjectPropertyAddress address = Address(selector);
      AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &address, &CoreAudioDevices::Changed, this);
    }
  }

  bool Listen() {
    bool any = false;
    for (const AudioObjectPropertySelector selector : kSelectors) {
      const AudioObjectPropertyAddress address = Address(selector);
      any = AudioObjectAddPropertyListener(kAudioObjectSystemObject, &address, &CoreAudioDevices::Changed, this) ==
                noErr || any;
    }
    return any;
  }

  std::vector<DeviceInfo> List(Direction dir) override {
    std::vector<DeviceInfo> devices;
    AudioObjectPropertyAddress address = Address(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) != noErr || size == 0) {
      return devices;
    }
    std::vector<AudioObjectID> ids(size / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, ids.data()) != noErr) {
      return devices;
    }
    ids.resize(size / sizeof(AudioObjectID));
    for (AudioObjectID id : ids) {
      const uint32_t channels = ChannelsOf(id, dir);
      if (channels == 0) continue;
      DeviceInfo info;
      info.id = id;
      info.direction = dir;
      info.name = NameOf(id);
      info.android_type = AndroidTypeOf(id, dir);
      info.channels = channels;
      Float64 nominal = 0;
      if (GetProperty(id, Address(kAudioDevicePropertyNominalSampleRate, ScopeOf(dir)), &nominal) && nominal >= 8000 &&
          nominal <= 384000) {
        info.sample_rate = static_cast<uint32_t>(std::lround(nominal));
      }
      devices.push_back(std::move(info));
    }
    return devices;
  }

  uint64_t DefaultDevice(Direction dir) override {
    AudioObjectID device = kAudioObjectUnknown;
    const AudioObjectPropertySelector selector = dir == Direction::kOutput
                                                     ? kAudioHardwarePropertyDefaultOutputDevice
                                                     : kAudioHardwarePropertyDefaultInputDevice;
    if (!GetProperty(kAudioObjectSystemObject, Address(selector), &device)) return 0;
    return device == kAudioObjectUnknown ? 0 : device;
  }

  void SetChangeCallback(std::function<void()> changed) override {
    std::lock_guard<std::mutex> lock(mu_);
    changed_ = std::move(changed);
  }

 private:
  static constexpr AudioObjectPropertySelector kSelectors[3] = {
      kAudioHardwarePropertyDevices, kAudioHardwarePropertyDefaultOutputDevice,
      kAudioHardwarePropertyDefaultInputDevice};

  static OSStatus Changed(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* ref) {
    auto* self = static_cast<CoreAudioDevices*>(ref);
    std::function<void()> call;
    {
      std::lock_guard<std::mutex> lock(self->mu_);
      call = self->changed_;
    }
    if (call) call();
    return noErr;
  }

  std::mutex mu_;
  std::function<void()> changed_;
};

}  // namespace

std::unique_ptr<DeviceBackend> OpenCoreAudioDevices(std::string* error) {
  auto backend = std::make_unique<CoreAudioDevices>();
  if (!backend->Listen()) {
    *error = "CoreAudio refused the device property listeners";
    return nullptr;
  }
  return backend;
}

DeviceRouter* SystemDeviceRouter() {
  struct System {
    std::unique_ptr<DeviceBackend> backend;
    std::unique_ptr<DeviceRouter> router;
  };
  static System* system = [] {
    auto* s = new System();  // never destroyed: sinks poll it until exit
    std::string error;
    s->backend = OpenCoreAudioDevices(&error);
    if (s->backend == nullptr) {
      MEDIA_LOGW("audio devices: %s; the default devices are used unrouted", error.c_str());
      return s;
    }
    s->router = std::make_unique<DeviceRouter>(s->backend.get(), [] { return TickMs(); }, 100);
    return s;
  }();
  return system->router.get();
}

}  // namespace gesher::media

#endif  // __APPLE__
