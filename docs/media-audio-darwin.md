# Darwin audio: the CoreAudio sink (slice 2) and the test-Mac runbook

Slice 1 (PR #47) put the Engine on Darwin behind the `Sink` seam with the Null
and WAV-capture sinks. Slice 2 adds the sink behind the seam for real sound.
The Engine, the track mixing and the resampler are unchanged.

## What the sink is (`compat/media/audio/sink_coreaudio.cc`)

- One AUHAL output unit (`kAudioUnitSubType_HALOutput`) per process, on the
  default output device, float32 stereo, at the device's nominal sample rate.
- Exactly one resampling stage: `Sink::rate()` is the device's nominal rate, so
  the Engine resamples tracks to it, and the unit's client format is that same
  rate, so CoreAudio does not resample again.
- The device's IO buffer is requested at 256 frames (clamped to the device's
  range; the achieved size is in the output line). The buffer size is a device
  property: other clients of the device see it.
- The Engine thread mixes into a lock-free ring (16384 frames, kept filled to
  2048 frames, about 43 ms at 48 kHz); the device callback only copies out of
  it. A callback that finds the ring short plays silence for the missing frames
  and counts one underrun (`Sink::underrun_count()`, logged by the Engine as
  `audio output: N underruns so far`, and at close). Before the first mix
  nothing is counted.
- AUHAL is not deprecated in the SDK (AudioComponent + `HALOutput` are current;
  `kAudioObjectPropertyElementMain` is used where the SDK has it, `...Master`
  otherwise). CI builds the file with `-Wall -Wextra -Werror`, so a deprecated
  declaration fails the build. If AUHAL is ever deprecated, the documented
  fallback is the raw `AudioDeviceCreateIOProcID` path behind the same ring.
- AAudio exclusive mode maps to shared on macOS; there is no exclusive path and
  none is claimed.
- Selected only when a real device exists: `Engine::OpenSink` tries it after the
  capture and `GESHER_AUDIO=null` overrides; when it fails (no default output
  device, no usable rate, AUHAL refuses the format) the Null sink is used with
  the reason, logged as a warning, and retried every 5 seconds. A device that
  goes away (`kAudioDevicePropertyDeviceIsAlive`) makes `Tick` return false and
  the Engine opens another sink.
- Stream group volumes are applied in software (as the capture sink does); the
  per-group sessions, device following, buffer tuning and capture are later
  slices.

## Shared state across processes

`shared_state.cc` on Darwin is now a POSIX shared memory object named from
`ANDROID_DATA`: `/gesher-<hash>-audio` (`<hash>` is the Java `hashCode` of the
lower-cased `ANDROID_DATA`, as the Windows mapping name; 20 characters, under
macOS's 31). The first process creates it (O_EXCL), sizes it and initializes it;
the others wait for its size and magic. The spin lock holds its owner's pid, so a
lock left by a process that died inside it is taken over once the owner is gone.
macOS removes a shm object only at `shm_unlink` or reboot, so volumes persist
until reboot. If the object cannot be made the state is process-local and a
warning says so. Proof: `audio_tone_test shared` (CI) writes volumes in one
process and reads them in a child, and back.

## CI proof (hosted runners have no audio devices)

`macos-probe.yml`, "Build and run audio tone test": builds the Engine, both
file sinks, the CoreAudio sink and the shared state with the three frameworks,
then runs `capture` (the slice-1 tone proof through the WAV path), `null`,
`device` (CoreAudio if the runner has a device, else the Null sink with a
reason; the `DEVICE:` line says which) and `shared`. This is a compile and
selection proof; it is not a claim that sound was heard.

## Test-Mac runbook: the hardware acceptance (not CI)

Needs a Mac with a working default output device (speakers or headphones), built
from this branch.

1. Build: `clang++ -std=gnu++17 -Wall -Wextra -Werror -DGESHER_MEDIA_STANDALONE -Icompat/media/audio tests/mac/audio_tone_test.cc compat/media/audio/engine.cc compat/media/audio/sink_file.cc compat/media/audio/sink_coreaudio.cc compat/media/audio/shared_state.cc compat/media/audio/devices.cc compat/media/audio/devices_coreaudio.cc -framework AudioToolbox -framework CoreAudio -framework CoreFoundation -o audio_tone_test`
2. Quiet the machine (no other heavy work), set the output volume to a
   comfortable level, run `./audio_tone_test hardware 60 2>&1 | tee audio-hw.log`.
3. Pass criteria, all of them:
   - the output line starts `CoreAudio (AUHAL) on <device>:` and names the
     device's rate and `256-frame callbacks` (if the device's range forces
     another size, record it);
   - a steady 440 Hz tone is audible for the full 60 seconds, no clicks or gaps;
   - `audio-hw.log` contains no `underruns so far` line (the Engine logs one
     whenever the count rises) and no `audio output closed: N underruns` line;
   - the process exits 0 (`audio_tone_test hardware: all passed`).
4. Repeat on the built-in speakers and on one other device (Bluetooth or USB)
   if available, with the Mac's rate set to something other than 48 kHz (Audio
   MIDI Setup) once: the log's rate must be the device's, not 48000.
5. Record the result (device, rate, buffer frames, underruns) in the PR.

## Input (audio slice 3)

`capture_coreaudio.cc` is the Darwin `CaptureSource` the capture engine (`capture.cc`) opens: one AUHAL unit
(`kAudioUnitSubType_HALOutput`) with input enabled on bus 1 and output disabled on bus 0, on the default input
device, float32 interleaved at the device's nominal rate (1 or 2 channels). Same API family and same format as the
A2 output sink, so the A2 deprecation check covers it (the CI build is `-Wall -Werror`); the IOProc path stays the
documented fallback and is not needed. One resampling stage: `CaptureStream::Push` converts to each recorder's
rate, channels and format.

- Ring: `capture_ring.h` (`InputRing`), the output sink's discipline mirrored. The device's real-time callback
  renders into a preallocated buffer and writes the ring without locking or allocating; the capture thread drains
  it with `Pull()`. Counters only grow (uint64 frame counters, power-of-two ring).
- Overrun: a full ring keeps the oldest frames and drops the rest of the block; one overrun counted per dropping
  write, dropped frames counted separately (`CaptureSource::counters()`, `CaptureStream::stats()`).
- Underrun: an input ring is polled, so an empty `Pull()` is not a fault. `InputRing::Read()` (the consumer that asks
  for a fixed count) counts one underrun and the missing frames when short. A block the device could not render is
  answered with silence of its length (`render_errors`) so positions stay honest.
- Shared state: the input path adds no shared-memory state and does not open its own object. The A2 object
  (`/gesher-<hash>-audio`, `shared_state.cc`) holds volumes, mutes and session ids, none of which gate capture on
  Android either; the recording grant stays `record_permission.h`. Nothing in `SharedAudioState` changed, so its
  version did not.
- macOS microphone permission: until it is granted, AUHAL fails to start or delivers silence; `Start()` returns
  false and the log says so. The hardware test names that case.
- Device loss: the DeviceIsAlive listener ends `Pull()` (false once drained). Not here: following the default
  input device, loopback.

Tests (`tests/mac/audio_capture_test.cc`): `ring` and `stream` run anywhere (the Linux host builds them with a host
source standing in for CoreAudio and checks the real CaptureEngine/CaptureStream path: a 440 Hz tone, 48 kHz stereo
float in, 24 kHz mono S16 out); `device` runs on macOS (a missing device or permission is reported and passes);
`hardware [s]` is for the test Mac only: real frames at the device rate, zero overruns and render errors, and a
signal that is not all zeros.

## Slice 4: devices, routing, shared gain

`devices.h` / `devices.cc` (portable) and `devices_coreaudio.cc` (Darwin backend) give the engine a view of the
audio devices and one rule for which device a stream belongs on.

- **Backend**: lists devices with channels per direction (id, name, Android `AUDIO_DEVICE_*` type, nominal rate,
  channels) and names the system defaults. Property listeners on the system object (device list, default output,
  default input) only mark the router stale; no CoreAudio call runs in the listener.
- **Router** (`DeviceRouter`): `Route(dir)` is the selected device while it exists, else the default, else 0.
  A changed target applies after it has been stable for 100 ms, so an unplug-plus-default-change or a flap makes one
  reopen at most; a current device that disappears applies at once. A selection is kept when its device is
  unplugged and takes effect again when it returns. `Select(dir, id)` refuses a device that is not present;
  `Select(dir, 0)` follows the default again.
- **Output**: `Sink::RouteChanged()` asks the router each engine period (a cached answer; the backend is asked only
  after a change callback or while a change settles). The CoreAudio sink opens the router's route, and a changed
  route closes it and opens one on the new device like a device that went away (one AUHAL unit per process).
- **Input**: the CoreAudio source opens the router's input route. An open source stays on its device: device loss is
  a terminal error without substituting another input (capture.h), so a route change applies at the next open.
- **Shared gain**: the shared state (version 3) carries `capture_volume` and `capture_mute`
  (`AudioManager.setMicrophoneMute`) beside the master volume and mute. `OutputGain()` is applied by the engine to
  every mix and `CaptureGain()` by the capture engine to every recorder, once per block before the streams convert.
  NaN is silence.

Tests: `tests/mac/audio_routing_test.cc` (`router`, `state`, `capture` host-only, `hardware` Darwin); the CI probe
runs `router`, `state` and `hardware` and reports their exit codes in the summary. Not claimed: hardware hot-plug on a
real Mac (the test-Mac runbook step is to unplug headphones while the tone test plays), default-input following.
