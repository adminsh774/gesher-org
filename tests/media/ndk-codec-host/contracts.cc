// Complete production codec/NDK units with declared metadata, codec, window,
// clock and guest-entry boundaries. This is not Windows/media validation.
#include <gesher/bionic_shim.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <variant>

#include "compat/media/codec/callback_queue.h"
#include "compat/media/codec/codec_engine.h"
#include "compat/media/ndk/media_codec_abi.h"
#include "compat/media/surface/queue_surface.h"

using namespace std::chrono_literals;
using namespace gesher::media;
namespace abi = gesher::media::codec_abi;
std::atomic<int> checks{0}, failures{0}, formats{0}, tls_entries{0};
thread_local bool entered_guest = false;
void Check(bool ok, const char* why) {
  ++checks;
  if (!ok) {
    ++failures;
    std::fprintf(stderr, "FAIL NDK codec host: %s\n", why);
  }
}
struct Signal {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  void Set() {
    std::lock_guard lock(mu);
    done = true;
    cv.notify_all();
  }
  void Wait() {
    std::unique_lock lock(mu);
    if (!cv.wait_for(lock, 5s, [&] { return done; })) {
      std::fprintf(stderr, "FAIL NDK codec host: timed out\n");
      std::_Exit(2);
    }
  }
};

using Value =
    std::variant<int32_t, int64_t, float, std::string, std::vector<uint8_t>>;
struct AMediaFormat {
  std::map<std::string, Value> data;
};
AMediaFormat* AMediaFormat_new() {
  ++formats;
  return new AMediaFormat;
}
media_status_t AMediaFormat_delete(AMediaFormat* f) {
  if (f) {
    --formats;
    delete f;
  }
  return AMEDIA_OK;
}
media_status_t AMediaFormat_copy(AMediaFormat* to, AMediaFormat* from) {
  if (!to || !from) return AMEDIA_ERROR_INVALID_PARAMETER;
  to->data = from->data;
  return AMEDIA_OK;
}
void AMediaFormat_setString(AMediaFormat* f, const char* k, const char* v) {
  f->data[k] = std::string(v);
}
void AMediaFormat_setInt32(AMediaFormat* f, const char* k, int32_t v) {
  f->data[k] = v;
}
void AMediaFormat_setInt64(AMediaFormat* f, const char* k, int64_t v) {
  f->data[k] = v;
}
void AMediaFormat_setBuffer(AMediaFormat* f, const char* k, const void* v,
                            size_t n) {
  const auto* p = static_cast<const uint8_t*>(v);
  f->data[k] = std::vector<uint8_t>(p, p + n);
}
// NdkMediaCodec returns an owned, empty format when none is available.
bool OwnedEmpty(AMediaFormat* f) {
  const bool empty = f != nullptr && f->data.empty();
  AMediaFormat_delete(f);
  return empty;
}
template <class T>
bool GetValue(AMediaFormat* f, const char* key, T* out) {
  if (!f) return false;
  auto found = f->data.find(key);
  if (found == f->data.end()) return false;
  if (auto* v = std::get_if<T>(&found->second)) {
    *out = *v;
    return true;
  }
  return false;
}
namespace gesher::media {
Format::Format() : f_(AMediaFormat_new()) {}
Format::~Format() { AMediaFormat_delete(f_); }
Format& Format::operator=(Format&& f) noexcept {
  if (this != &f) {
    AMediaFormat_delete(f_);
    f_ = std::exchange(f.f_, nullptr);
  }
  return *this;
}
bool Format::GetInt32(const char* k, int32_t* out) const {
  return GetValue(f_, k, out);
}
bool Format::GetInt64(const char* k, int64_t* out) const {
  return GetValue(f_, k, out);
}
bool Format::GetFloat(const char* k, float* out) const {
  return GetValue(f_, k, out);
}
bool Format::GetString(const char* k, std::string* out) const {
  return GetValue(f_, k, out);
}
bool Format::GetBuffer(const char* k, std::vector<uint8_t>* out) const {
  return GetValue(f_, k, out);
}
std::string Format::Mime() const {
  std::string result;
  GetString("mime", &result);
  return result;
}
std::string Format::ToString() const { return Mime(); }
std::atomic<uint32_t> decoded_channels{2};
struct RawDecoder final : AudioDecoder {
  PcmInfo info() const override {
    return {48000, decoded_channels, PcmFormat::kS16};
  }
  bool Decode(const Sample& s, std::vector<uint8_t>* out) override {
    *out = s.data;
    return true;
  }
};
std::unique_ptr<AudioDecoder> AudioDecoder::Create(const Format&,
                                                   std::string*) {
  return std::make_unique<RawDecoder>();
}
bool AudioDecoder::Supports(const std::string& mime) {
  return mime == "audio/raw";
}
const std::vector<VideoCodecInfo>& VideoDecoder::Available() {
  static std::vector<VideoCodecInfo> v{
      {"video/avc", "fixture", false, 4096, 4096}};
  return v;
}
// Off by default; the callback-serialization contract decodes one fixture
// frame per access unit so rendered frames reach the native callback.
std::atomic<bool> video_decode_fixture{false};
struct FixtureVideoDecoder final : VideoDecoder {
  std::string Name() const override { return "fixture"; }
  bool Decode(const Sample& in, std::vector<VideoFrame>* out) override {
    if (in.data.empty()) return true;
    VideoFrame frame;
    frame.Allocate(16, 8);
    frame.time_us = in.time_us;
    out->push_back(std::move(frame));
    return true;
  }
  void Flush() override {}
  void Drain(std::vector<VideoFrame>*) override {}
};
std::unique_ptr<VideoDecoder> VideoDecoder::Create(const Format&,
                                                   std::string*) {
  if (video_decode_fixture) return std::make_unique<FixtureVideoDecoder>();
  return nullptr;
}
const std::vector<EncoderInfo>& AvailableEncoders() {
  static std::vector<EncoderInfo> v{{"video/avc", "fixture", true}};
  return v;
}
std::atomic<int> encoded_frames{0};
struct TestEncoder final : VideoEncoder {
  std::string Name() const override { return "fixture"; }
  bool SetBitrate(int) override { return true; }
  bool Encode(const VideoFrame&, bool, std::vector<EncodedPacket>*) override {
    ++encoded_frames;
    return true;
  }
  bool Drain(std::vector<EncodedPacket>*) override { return true; }
};
std::unique_ptr<VideoEncoder> VideoEncoder::Create(const std::string&,
                                                   const VideoEncoderParams&,
                                                   std::string*) {
  return std::make_unique<TestEncoder>();
}
std::unique_ptr<AudioEncoder> AudioEncoder::Create(const std::string&,
                                                   const AudioEncoderParams&,
                                                   std::string*) {
  return nullptr;
}
void VideoFrame::Allocate(int w, int h) {
  width = w;
  height = h;
  stride_y = w;
  stride_uv = (w + 1) / 2;
  crop_right = w - 1;
  crop_bottom = h - 1;
  data.resize(static_cast<size_t>(w) * h +
              2 * static_cast<size_t>(stride_uv) * ((h + 1) / 2));
}
void RgbaToI420(const uint32_t*, int, int, VideoFrame*) {}
void Nv12ToI420(const uint8_t*, int, int, VideoFrame*) {}
// Match video_decoder.h exactly, so a mismatched engine overload fails to link.
int RenderFrame(ANativeWindow*, const VideoFrame&, std::optional<int64_t>, int) { return 0; }
}  // namespace gesher::media
extern "C" void ANativeWindow_acquire(ANativeWindow* w) {
  w->incStrong(nullptr);
}
extern "C" void ANativeWindow_release(ANativeWindow* w) {
  w->decStrong(nullptr);
}

namespace gesher::bionic {
std::map<std::string, void*>& Symbols() {
  static std::map<std::string, void*> symbols;
  return symbols;
}
void AddBionicSymbol(const char* name, void* address) {
  Symbols()[name] = address;
}
void* LookupBionicSymbol(const char* name) { return Symbols().at(name); }
void EnterLoadedCode() {
  entered_guest = true;
  ++tls_entries;
}
}  // namespace gesher::bionic
// Host callbacks only: no translated ARM64 guest code exists in this process.
namespace gesher::arm64 {
bool IsGuestCode(const void*) { return false; }
void* HostEntry(const void*) { return nullptr; }
}  // namespace gesher::arm64
template <class R, class... Args>
R Invoke(const char* name, Args... args) {
  using Fn = R(GESHER_CODEC_GUEST_ABI*)(Args...);
  return reinterpret_cast<Fn>(gesher::bionic::LookupBionicSymbol(name))(
      args...);
}

AMediaCodec* RawCodec() {
  auto* c = Invoke<AMediaCodec*>("AMediaCodec_createDecoderByType",
                                 static_cast<const char*>("audio/raw"));
  Check(c != nullptr, "real NDK adapter creates advertised decoder");
  Format f;
  AMediaFormat_setString(f.get(), "mime", "audio/raw");
  AMediaFormat_setInt32(f.get(), "max-input-size", 64);
  Check(Invoke<media_status_t>("AMediaCodec_configure", c,
                               static_cast<const AMediaFormat*>(f.get()),
                               static_cast<ANativeWindow*>(nullptr),
                               static_cast<AMediaCrypto*>(nullptr),
                               uint32_t{0}) == AMEDIA_OK,
        "raw format configured through exported ABI");
  return c;
}
void Send(AMediaCodec* c, size_t index) {
  size_t size = 0;
  auto* data = Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c, index, &size);
  Check(data != nullptr && size == 64, "callback owns real engine input");
  if (!data || size < 4) return;
  std::memcpy(data, "abcd", 4);
  Check(Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c, index,
                               int64_t{0}, size_t{4}, uint64_t{1234},
                               uint32_t{4}) == AMEDIA_OK,
        "callback queues payload and EOS");
}

void Synchronous() {
  const int before = formats;
  auto* c = RawCodec();
  Check(Invoke<media_status_t>("AMediaCodec_start", c) == AMEDIA_OK,
        "sync start");
  size_t cap = 99;
  Check(Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c, size_t{0}, &cap) ==
                nullptr &&
            cap == 99,
        "undequeued input is not owned by the caller and keeps the caller's size");
  const int64_t index =
      Invoke<int64_t>("AMediaCodec_dequeueInputBuffer", c, int64_t{1000000});
  Check(index >= 0, "sync input dequeue");
  const size_t huge = (size_t{1} << 32) + static_cast<size_t>(index);
  Check(
      Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c, huge, &cap) == nullptr,
      "LP64 input index cannot alias a 32-bit slot");
  Check(Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c, huge,
                               int64_t{0}, size_t{4}, uint64_t{0},
                               uint32_t{0}) == AMEDIA_ERROR_INVALID_PARAMETER,
        "large queue index is rejected");
  Check(Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c,
                               static_cast<size_t>(index), int64_t{-1},
                               size_t{4}, uint64_t{0},
                               uint32_t{0}) == AMEDIA_ERROR_INVALID_PARAMETER,
        "negative 64-bit offset remains negative across NDK ABI");
  for (uint32_t flag : {uint32_t{8}, uint32_t{32}}) {
    Check(Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c,
                                 static_cast<size_t>(index), int64_t{0},
                                 size_t{4}, uint64_t{0}, flag) == AMEDIA_ERROR_UNSUPPORTED,
          "unsupported input operation reports unsupported");
    Check(Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c,
                           static_cast<size_t>(index), &cap) != nullptr && cap == 64,
          "rejected operation preserves the client's input buffer for retry");
  }
  Send(c, static_cast<size_t>(index));
  Check(Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c,
                         static_cast<size_t>(index), &cap) == nullptr,
        "queued input is no longer owned by client");
  bool eos = false, data = false;
  for (int tries = 0; tries < 10 && !eos; ++tries) {
    abi::BufferInfo info{};
    const int64_t slot = Invoke<int64_t>("AMediaCodec_dequeueOutputBuffer", c,
                                         &info, int64_t{1000000});
    if (slot == -2) continue;
    Check(slot >= 0, "sync output dequeue");
    if (slot < 0) break;
    auto* snapshot = Invoke<AMediaFormat*>("AMediaCodec_getBufferFormat", c,
                                           static_cast<size_t>(slot));
    int32_t rate = 0;
    Check(snapshot && GetValue(snapshot, "sample-rate", &rate) && rate == 48000,
          "buffer format reflects the published output");
    AMediaFormat_delete(snapshot);
    Check(OwnedEmpty(Invoke<AMediaFormat*>("AMediaCodec_getBufferFormat", c, huge)),
          "invalid buffer format index has no format");
    auto* bytes = Invoke<uint8_t*>("AMediaCodec_getOutputBuffer", c,
                                   static_cast<size_t>(slot), &cap);
    Check(cap == static_cast<size_t>(info.size), "output range excludes unused backing storage");
    if (info.size == 4) {
      Check(bytes && std::memcmp(bytes, "abcd", 4) == 0 &&
                info.presentationTimeUs == 1234,
            "output preserves actual PCM bytes and presentation time");
      data = true;
    }
    eos = (info.flags & 4) != 0;
    Check(Invoke<media_status_t>("AMediaCodec_releaseOutputBuffer", c,
                                 static_cast<size_t>(slot), false) == 0,
          "owned output releases");
    Check(OwnedEmpty(Invoke<AMediaFormat*>("AMediaCodec_getBufferFormat", c,
                                           static_cast<size_t>(slot))),
          "released output no longer exposes a format");
  }
  Check(eos && data, "sync decode emits payload and EOS");
  Invoke<media_status_t>("AMediaCodec_delete", c);
  Check(formats == before, "sync decoder releases every format snapshot");
}

// Hold the first exact-production Start notification before it returns to
// Start's loop. Another caller flushes and starts a new epoch, then releases
// the old suffix. No sleeps or scheduler probability establish this ordering.
void DelayedStartEpoch() {
  auto engine = std::make_shared<CodecEngine>(
      *CodecEngine::FindByType("audio/raw", false));
  Format f;
  AMediaFormat_setString(f.get(), "mime", "audio/raw");
  AMediaFormat_setInt32(f.get(), "max-input-size", 64);
  std::string error;
  Check(engine->Configure(std::move(f), nullptr, {}, &error),
        "epoch decoder configure");
  Signal first, resume;
  std::mutex seen_mu;
  std::vector<std::pair<uint64_t, int>> seen;
  std::atomic<bool> hold{true};
  CodecCallbacks callbacks;
  callbacks.on_input_available = [&](uint64_t generation, int index) {
    if (index == 0 && hold.exchange(false)) {
      first.Set();
      resume.Wait();
    }
    std::lock_guard lock(seen_mu);
    seen.emplace_back(generation, index);
  };
  Check(engine->SetAsync(true, std::move(callbacks)),
        "epoch callback registration");
  std::thread original(
      [&] { Check(engine->Start(&error), "epoch original Start returns"); });
  first.Wait();
  int status = 0;
  engine->Flush(&status);
  Check(status == 0,
        "flush completes while original Start notification is delayed");
  Check(engine->Start(&error), "new epoch starts before old batch finishes");
  resume.Set();
  original.join();
  Check(seen.size() == 2 * kCodecSlots,
        "both exact-production batches reached dispatch boundary");
  std::vector<bool> live(kCodecSlots, false);
  int accepted = 0, stale = 0;
  for (auto [generation, index] : seen) {
    if (!engine->IsCallbackCurrent(generation)) {
      ++stale;
      continue;
    }
    Check(!live[index], "no stale duplicate input is accepted after restart");
    live[index] = true;
    ++accepted;
  }
  Check(accepted == kCodecSlots && stale == kCodecSlots,
        "delayed original suffix retains its obsolete epoch across resume");
  const auto active = seen.front().first;
  engine->Stop();
  Check(!engine->IsCallbackCurrent(active),
        "stop invalidates already-dispatched buffer events");
}

void InvalidPcmLayout() {
  for (uint32_t channels :
       {uint32_t{0}, uint32_t{32769}, uint32_t{0x80000000}}) {
    decoded_channels = channels;
    auto* c = RawCodec();
    Check(Invoke<media_status_t>("AMediaCodec_start", c) == 0,
          "invalid PCM start");
    const auto index =
        Invoke<int64_t>("AMediaCodec_dequeueInputBuffer", c, int64_t{1000000});
    Check(index >= 0, "invalid PCM input slot");
    Send(c, static_cast<size_t>(index));
    abi::BufferInfo info{};
    auto status = Invoke<int64_t>("AMediaCodec_dequeueOutputBuffer", c, &info,
                                  int64_t{1000000});
    if (status == -2)
      status = Invoke<int64_t>("AMediaCodec_dequeueOutputBuffer", c, &info,
                               int64_t{1000000});
    Check(status == AMEDIA_ERROR_UNKNOWN,
          "invalid PCM layout reports error without overflow or zero-progress "
          "loop");
    Check(Invoke<int64_t>("AMediaCodec_dequeueInputBuffer", c,
                          int64_t{1000000}) == AMEDIA_ERROR_UNKNOWN,
          "failed decoder cannot return more successful input slots");
    Invoke<media_status_t>("AMediaCodec_delete", c);
  }
  decoded_channels = 2;
}

struct AsyncState {
  Signal completed;
  std::atomic<bool> sent{false}, flushed{false};
  bool flush = false, delete_first = false;
  std::atomic<int> format_calls{0}, output_calls{0};
};
void GESHER_CODEC_GUEST_ABI AsyncInput(AMediaCodec* c, void* opaque,
                                       int32_t index) {
  auto* state = static_cast<AsyncState*>(opaque);
  Check(entered_guest,
        "native callback enters loaded-code TLS before application code");
  if (state->delete_first) {
    Check(Invoke<media_status_t>("AMediaCodec_delete", c) == 0,
          "delete from initial native callback");
    state->completed.Set();
    return;
  }
  if (state->flush && !state->flushed.exchange(true)) {
    Check(Invoke<media_status_t>("AMediaCodec_flush", c) == 0,
          "flush from native callback completes");
    Check(Invoke<media_status_t>("AMediaCodec_start", c) == 0,
          "async restart after callback flush");
    return;
  }
  if (!state->sent.exchange(true)) Send(c, static_cast<size_t>(index));
}
void GESHER_CODEC_GUEST_ABI AsyncFormat(AMediaCodec*, void* opaque,
                                        AMediaFormat* format) {
  auto* state = static_cast<AsyncState*>(opaque);
  ++state->format_calls;
  Check(entered_guest && format != nullptr,
        "format callback owns a live format");
  AMediaFormat_delete(format);
}
void GESHER_CODEC_GUEST_ABI AsyncOutput(AMediaCodec* c, void* opaque,
                                        int32_t index, abi::BufferInfo* info) {
  auto* state = static_cast<AsyncState*>(opaque);
  ++state->output_calls;
  const bool eos = info && (info->flags & 4);
  Check(Invoke<media_status_t>("AMediaCodec_releaseOutputBuffer", c,
                               static_cast<size_t>(index), false) == 0,
        "async callback releases its output");
  if (eos) {
    Check(Invoke<media_status_t>("AMediaCodec_stop", c) == 0,
          "stop from output callback completes");
    Check(Invoke<media_status_t>("AMediaCodec_delete", c) == 0,
          "delete after callback stop completes");
    state->completed.Set();
  }
}
void GESHER_CODEC_GUEST_ABI AsyncError(AMediaCodec* c, void* opaque,
                                       media_status_t, int32_t, const char*) {
  Check(false, "unexpected error callback");
  Invoke<media_status_t>("AMediaCodec_delete", c);
  static_cast<AsyncState*>(opaque)->completed.Set();
}
void Asynchronous(bool flush, bool indirect, bool delete_first) {
  auto* c = RawCodec();
  AsyncState state;
  state.flush = flush;
  state.delete_first = delete_first;
  abi::OnAsyncNotifyCallback cb{AsyncInput, AsyncOutput, AsyncFormat,
                                AsyncError};
  const media_status_t registered =
      indirect ? Invoke<media_status_t>(
                     "__gesher_AMediaCodec_setAsyncNotifyCallback", c,
                     static_cast<const abi::OnAsyncNotifyCallback*>(&cb),
                     static_cast<void*>(&state))
               : Invoke<media_status_t>("AMediaCodec_setAsyncNotifyCallback", c,
                                        cb, static_cast<void*>(&state));
  Check(registered == 0,
        "native callback aggregate preserves callback pointers and userdata");
  Check(Invoke<media_status_t>("AMediaCodec_start", c) == 0,
        "async start survives callback-owned deletion");
  state.completed.Wait();
  if (!delete_first)
    Check(state.format_calls == 1 && state.output_calls == 2,
          "serialized callback format, payload and EOS are delivered once");
}

AMediaCodec* VideoCodec() {
  auto* c = Invoke<AMediaCodec*>("AMediaCodec_createEncoderByType",
                                 static_cast<const char*>("video/avc"));
  Format f;
  AMediaFormat_setString(f.get(), "mime", "video/avc");
  AMediaFormat_setInt32(f.get(), "width", 16);
  AMediaFormat_setInt32(f.get(), "height", 16);
  Check(Invoke<media_status_t>("AMediaCodec_configure", c,
                               static_cast<const AMediaFormat*>(f.get()),
                               static_cast<ANativeWindow*>(nullptr),
                               static_cast<AMediaCrypto*>(nullptr),
                               uint32_t{1}) == 0,
        "fixture-backed video encoder configured");
  return c;
}
void PersistentSurface() {
  auto* first = VideoCodec();
  auto* second = VideoCodec();
  ANativeWindow* window = nullptr;
  Check(Invoke<media_status_t>("AMediaCodec_createPersistentInputSurface",
                               &window) == 0,
        "persistent producer created");
  Check(
      Invoke<media_status_t>("AMediaCodec_setInputSurface", first, window) == 0,
      "first encoder acquires persistent producer");
  Check(
      Invoke<media_status_t>("AMediaCodec_setInputSurface", first, window) == 0,
      "same encoder reattachment is idempotent");
  Check(Invoke<media_status_t>("AMediaCodec_signalEndOfInputStream", first) ==
            AMEDIA_ERROR_INVALID_OPERATION,
        "configured surface encoder cannot signal successful EOS before start");
  Format parameters;
  AMediaFormat_setInt32(parameters.get(), "request-sync", 0);
  Check(Invoke<media_status_t>(
            "AMediaCodec_setParameters", first,
            static_cast<const AMediaFormat*>(parameters.get())) == AMEDIA_OK,
        "a configured encoder holds live controls until it starts");
  // NdkMediaCodec reports MediaCodec's INVALID_OPERATION state errors as UNKNOWN.
  Check(Invoke<media_status_t>("AMediaCodec_setOutputSurface", first, window) ==
            AMEDIA_ERROR_UNKNOWN,
        "encoder cannot pretend to retarget a decoder output surface");
  Check(Invoke<media_status_t>("AMediaCodec_setOutputSurface", first,
                               static_cast<ANativeWindow*>(nullptr)) ==
            AMEDIA_ERROR_INVALID_PARAMETER,
        "NDK output surface setter rejects null destination");
  Check(Invoke<media_status_t>("AMediaCodec_setInputSurface", second, window) ==
            AMEDIA_ERROR_UNKNOWN,
        "second encoder cannot replace the live consumer");
  auto* queue = QueueSurface::From(window);
  auto stale_listener = queue->SnapshotListener();
  Check(static_cast<bool>(stale_listener), "producer has an actual listener");
  Check(Invoke<media_status_t>("AMediaCodec_stop", first) == 0,
        "stop releases persistent consumer");
  Check(Invoke<media_status_t>("AMediaCodec_setInputSurface", second, window) ==
            0,
        "retired producer can attach to next encoder");
  stale_listener();
  ANativeWindow* ordinary = nullptr;
  auto* third = VideoCodec();
  Check(Invoke<media_status_t>("AMediaCodec_createInputSurface", third,
                               &ordinary) == 0,
        "ordinary encoder surface created");
  Check(Invoke<media_status_t>("AMediaCodec_setInputSurface", first,
                               ordinary) == AMEDIA_ERROR_INVALID_PARAMETER,
        "ordinary QueueSurface cannot masquerade as persistent producer");
  Invoke<media_status_t>("AMediaCodec_delete", first);
  Invoke<media_status_t>("AMediaCodec_delete", second);
  Invoke<media_status_t>("AMediaCodec_delete", third);
  ANativeWindow_release(window);
  ANativeWindow_release(ordinary);
  Check(QueueSurface::live == 0,
        "all native input producers retire without leaks");
}

void CallbackQueue() {
  Signal entered, release, stopped;
  auto queue = CodecCallbackQueue::Create({});
  std::atomic<int> calls{0};
  queue->Post([&] {
    ++calls;
    entered.Set();
    release.Wait();
  });
  entered.Wait();
  for (int i = 0; i < 64; ++i) queue->Post([&] { ++calls; });
  std::thread closing([&] {
    queue->Close();
    stopped.Set();
  });
  queue->Pause();
  release.Set();
  stopped.Wait();
  closing.join();
  Check(calls == 1,
        "close cancels pending callbacks and waits for the active invocation");
  queue->Post([&] { ++calls; });
  Check(calls == 1, "closed queue never admits another callback");
}

// NDK-visible results that Android's NdkMediaCodec defines independently of
// the codec backend: key data objects, owned formats, live controls and new
// input producers per request.
void GESHER_CODEC_GUEST_ABI FrameRenderedCallback(AMediaCodec*, void*, int64_t, int64_t) {}
void AdapterContracts() {
  const std::pair<const char*, const char*> keys[] = {
      {"AMEDIACODEC_KEY_HDR10_PLUS_INFO", "hdr10-plus-info"},
      {"AMEDIACODEC_KEY_LOW_LATENCY", "low-latency"},
      {"AMEDIACODEC_KEY_OFFSET_TIME", "time-offset-us"},
      {"AMEDIACODEC_KEY_REQUEST_SYNC_FRAME", "request-sync"},
      {"AMEDIACODEC_KEY_SUSPEND", "drop-input-frames"},
      {"AMEDIACODEC_KEY_SUSPEND_TIME", "drop-start-time-us"},
      {"AMEDIACODEC_KEY_VIDEO_BITRATE", "video-bitrate"},
  };
  for (const auto& [name, value] : keys) {
    const auto* object =
        static_cast<const char* const*>(gesher::bionic::LookupBionicSymbol(name));
    Check(object != nullptr && *object != nullptr && std::strcmp(*object, value) == 0,
          "parameter key is exported as its pointer object");
  }

  auto* idle = Invoke<AMediaCodec*>("AMediaCodec_createEncoderByType",
                                    static_cast<const char*>("video/avc"));
  Check(Invoke<media_status_t>("AMediaCodec_start", idle) == AMEDIA_ERROR_UNKNOWN,
        "start before configure reports the NdkMediaCodec state error");
  Check(Invoke<int64_t>("AMediaCodec_dequeueInputBuffer", idle, int64_t{0}) ==
            AMEDIA_ERROR_UNKNOWN,
        "dequeue before start reports the NdkMediaCodec state error");
  Check(OwnedEmpty(Invoke<AMediaFormat*>("AMediaCodec_getInputFormat", idle)) &&
            OwnedEmpty(Invoke<AMediaFormat*>("AMediaCodec_getOutputFormat", idle)),
        "idle formats are owned and empty");
  ANativeWindow* early = nullptr;
  Check(Invoke<media_status_t>("AMediaCodec_createInputSurface", idle, &early) ==
                AMEDIA_ERROR_UNKNOWN &&
            early == nullptr,
        "input surface before configure reports the state error");
  Format sync;
  AMediaFormat_setInt32(sync.get(), "request-sync", 0);
  const auto* sync_format = static_cast<const AMediaFormat*>(sync.get());
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", idle, sync_format) ==
            AMEDIA_ERROR_UNKNOWN,
        "idle encoder refuses live controls with NdkMediaCodec's state error");
  Format advisory;
  AMediaFormat_setInt32(advisory.get(), "low-latency", 1);
  AMediaFormat_setInt32(advisory.get(), "vendor.gesher.unknown", 7);
  const auto* advisory_format = static_cast<const AMediaFormat*>(advisory.get());
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", idle, advisory_format) == 0,
        "keys a codec cannot apply are ignored, as components do");
  auto* decoder = RawCodec();
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", decoder, sync_format) == 0 &&
            Invoke<media_status_t>("AMediaCodec_setParameters", decoder, advisory_format) == 0,
        "video encoder controls sent to a decoder are ignored");
  Invoke<media_status_t>("AMediaCodec_delete", decoder);
  Check(Invoke<media_status_t>("AMediaCodec_setParameters",
                               static_cast<AMediaCodec*>(nullptr), sync_format) ==
            AMEDIA_ERROR_INVALID_PARAMETER,
        "parameters reject a missing codec");
  Invoke<media_status_t>("AMediaCodec_delete", idle);

  auto* encoder = VideoCodec();
  ANativeWindow* first = nullptr;
  ANativeWindow* second = nullptr;
  Check(Invoke<media_status_t>("AMediaCodec_createInputSurface", encoder, &first) == 0 &&
            Invoke<media_status_t>("AMediaCodec_createInputSurface", encoder, &second) == 0 &&
            first != nullptr && second != nullptr && first != second,
        "each input surface request creates a new producer");
  ANativeWindow_release(first);
  Check(Invoke<media_status_t>("AMediaCodec_start", encoder) == 0, "surface encoder start");
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", encoder, sync_format) == 0,
        "running encoder accepts a sync request");
  Format sync_one;
  AMediaFormat_setInt32(sync_one.get(), "request-sync", 1);
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", encoder,
                               static_cast<const AMediaFormat*>(sync_one.get())) == 0,
        "a sync request with any value is accepted, as ACodec does");
  Format bitrate;
  AMediaFormat_setInt32(bitrate.get(), "video-bitrate", -1);
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", encoder,
                               static_cast<const AMediaFormat*>(bitrate.get())) ==
            AMEDIA_ERROR_INVALID_PARAMETER,
        "invalid bitrate target is rejected");
  Format unknown;
  AMediaFormat_setInt32(unknown.get(), "drop-input-frames", 1);
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", encoder,
                               static_cast<const AMediaFormat*>(unknown.get())) ==
            AMEDIA_ERROR_UNSUPPORTED,
        "suspending encoder input is not reported as applied");
  Check(Invoke<media_status_t>("AMediaCodec_setParameters", encoder, advisory_format) == 0,
        "a running encoder ignores keys it cannot apply");
  Check(Invoke<media_status_t>("AMediaCodec_signalEndOfInputStream", encoder) == 0 &&
            Invoke<media_status_t>("AMediaCodec_signalEndOfInputStream", encoder) ==
                AMEDIA_ERROR_INVALID_OPERATION,
        "a repeated end of stream is rejected");
  Check(Invoke<media_status_t>("AMediaCodec_setOnFrameRenderedCallback", encoder,
                               abi::OnFrameRendered{FrameRenderedCallback},
                               static_cast<void*>(nullptr)) == 0 &&
            Invoke<media_status_t>("AMediaCodec_setOnFrameRenderedCallback", encoder,
                                   abi::OnFrameRendered{nullptr},
                                   static_cast<void*>(nullptr)) == 0,
        "frame-rendered callback registers and unregisters");
  Check(Invoke<media_status_t>("AMediaCodec_stop", encoder) == 0, "surface encoder stop");
  Check(OwnedEmpty(Invoke<AMediaFormat*>("AMediaCodec_getOutputFormat", encoder)),
        "stopped output format is owned and empty");
  Invoke<media_status_t>("AMediaCodec_delete", encoder);
  ANativeWindow_release(second);
  Check(QueueSurface::live == 0, "replaced and retired input producers are released");
}

// NdkMediaCodec runs asynchronous and rendered-frame callbacks on one
// CodecHandler looper: they share a thread and never overlap.
struct SerializedState {
  Signal done;
  std::mutex mu;
  std::thread::id thread;
  std::atomic<int> inside{0}, overlaps{0}, other_thread{0}, rendered{0}, outputs{0};
  std::atomic<int> next{0};
  std::atomic<bool> eos{false};
  void Enter() {
    {
      std::lock_guard lock(mu);
      if (thread == std::thread::id()) thread = std::this_thread::get_id();
      if (thread != std::this_thread::get_id()) ++other_thread;
    }
    if (inside.fetch_add(1) != 0) ++overlaps;
    std::this_thread::sleep_for(2ms);  // widen any overlap window
  }
  void Leave() { --inside; }
};
SerializedState* serialized = nullptr;
void GESHER_CODEC_GUEST_ABI SerialInput(AMediaCodec* c, void* opaque, int32_t index) {
  auto* s = static_cast<SerializedState*>(opaque);
  s->Enter();
  size_t size = 0;
  auto* data = Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c, static_cast<size_t>(index), &size);
  const int n = s->next++;
  if (data != nullptr && size >= 4 && n <= 3) {
    std::memcpy(data, "\0\0\0\1", 4);
    Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c, static_cast<size_t>(index),
                           int64_t{0}, n < 3 ? size_t{4} : size_t{0}, uint64_t(1000 * n),
                           n < 3 ? uint32_t{0} : uint32_t{4});
  }
  s->Leave();
}
void GESHER_CODEC_GUEST_ABI SerialOutput(AMediaCodec* c, void* opaque, int32_t index,
                                         abi::BufferInfo* info) {
  auto* s = static_cast<SerializedState*>(opaque);
  s->Enter();
  ++s->outputs;
  const bool eos = info != nullptr && (info->flags & 4) != 0;
  Invoke<media_status_t>("AMediaCodec_releaseOutputBuffer", c, static_cast<size_t>(index),
                         info != nullptr && info->size > 0);
  s->Leave();
  if (eos) {
    s->eos = true;
    s->done.Set();
  }
}
void GESHER_CODEC_GUEST_ABI SerialFormat(AMediaCodec*, void* opaque, AMediaFormat* format) {
  auto* s = static_cast<SerializedState*>(opaque);
  s->Enter();
  AMediaFormat_delete(format);
  s->Leave();
}
void GESHER_CODEC_GUEST_ABI SerialError(AMediaCodec*, void* opaque, media_status_t, int32_t,
                                        const char*) {
  Check(false, "serialized decode reports no error");
  static_cast<SerializedState*>(opaque)->done.Set();
}
void GESHER_CODEC_GUEST_ABI SerialRendered(AMediaCodec*, void* opaque, int64_t, int64_t) {
  auto* s = static_cast<SerializedState*>(opaque);
  s->Enter();
  ++s->rendered;
  s->Leave();
}
void SerializedCallbacks() {
  video_decode_fixture = true;
  SerializedState state;
  serialized = &state;
  auto* c = Invoke<AMediaCodec*>("AMediaCodec_createDecoderByType",
                                 static_cast<const char*>("video/avc"));
  android::sp<QueueSurface> window(new QueueSurface(16, 8));
  Format f;
  AMediaFormat_setString(f.get(), "mime", "video/avc");
  AMediaFormat_setInt32(f.get(), "width", 16);
  AMediaFormat_setInt32(f.get(), "height", 8);
  Check(Invoke<media_status_t>("AMediaCodec_configure", c,
                               static_cast<const AMediaFormat*>(f.get()),
                               static_cast<ANativeWindow*>(window.get()),
                               static_cast<AMediaCrypto*>(nullptr), uint32_t{0}) == 0,
        "surface decoder configured");
  abi::OnAsyncNotifyCallback cb{SerialInput, SerialOutput, SerialFormat, SerialError};
  Check(Invoke<media_status_t>("AMediaCodec_setAsyncNotifyCallback", c, cb,
                               static_cast<void*>(&state)) == 0 &&
            Invoke<media_status_t>("AMediaCodec_setOnFrameRenderedCallback", c,
                                   abi::OnFrameRendered{SerialRendered},
                                   static_cast<void*>(&state)) == 0,
        "async and rendered-frame callbacks registered");
  Check(Invoke<media_status_t>("AMediaCodec_start", c) == 0, "serialized decoder start");
  state.done.Wait();
  // Rendered-frame samples posted before EOS run before the stop drops them.
  for (int i = 0; i < 100 && state.rendered == 0; ++i) std::this_thread::sleep_for(5ms);
  // An asynchronous flush pauses callbacks until start(); then they resume.
  const int before = state.rendered;
  Check(Invoke<media_status_t>("AMediaCodec_flush", c) == 0, "async flush");
  state.next = 0;
  state.eos = false;
  {
    std::lock_guard lock(state.done.mu);
    state.done.done = false;
  }
  Check(Invoke<media_status_t>("AMediaCodec_start", c) == 0, "async restart after flush");
  state.done.Wait();
  for (int i = 0; i < 100 && state.rendered == before; ++i) std::this_thread::sleep_for(5ms);
  Check(state.rendered > before, "rendered-frame callbacks resume after async flush and start");
  Check(Invoke<media_status_t>("AMediaCodec_stop", c) == 0, "serialized decoder stop");
  Invoke<media_status_t>("AMediaCodec_delete", c);
  Check(state.rendered > 0 && state.outputs >= 3, "rendered frames and outputs were delivered");
  Check(state.other_thread == 0, "rendered-frame and async callbacks share one thread");
  Check(state.overlaps == 0, "rendered-frame and async callbacks never run concurrently");
  video_decode_fixture = false;
  serialized = nullptr;
}

// A synchronous codec keeps running after flush (no start() is needed), so
// its rendered-frame callbacks continue after a seek.
std::atomic<int> sync_rendered{0};
void GESHER_CODEC_GUEST_ABI SyncRendered(AMediaCodec*, void*, int64_t, int64_t) { ++sync_rendered; }
bool RenderOne(AMediaCodec* c, uint64_t time_us) {
  const int64_t in = Invoke<int64_t>("AMediaCodec_dequeueInputBuffer", c, int64_t{1000000});
  if (in < 0) return false;
  size_t size = 0;
  auto* data = Invoke<uint8_t*>("AMediaCodec_getInputBuffer", c, static_cast<size_t>(in), &size);
  if (data == nullptr || size < 4) return false;
  std::memcpy(data, "\0\0\0\1", 4);
  if (Invoke<media_status_t>("AMediaCodec_queueInputBuffer", c, static_cast<size_t>(in),
                             int64_t{0}, size_t{4}, time_us, uint32_t{0}) != 0) return false;
  for (int attempt = 0; attempt < 20; ++attempt) {
    abi::BufferInfo info{};
    const int64_t out =
        Invoke<int64_t>("AMediaCodec_dequeueOutputBuffer", c, &info, int64_t{100000});
    if (out >= 0) {
      return Invoke<media_status_t>("AMediaCodec_releaseOutputBuffer", c,
                                    static_cast<size_t>(out), true) == 0;
    }
  }
  return false;
}
void SyncFlushRendered() {
  video_decode_fixture = true;
  auto* c = Invoke<AMediaCodec*>("AMediaCodec_createDecoderByType",
                                 static_cast<const char*>("video/avc"));
  android::sp<QueueSurface> window(new QueueSurface(16, 8));
  Format f;
  AMediaFormat_setString(f.get(), "mime", "video/avc");
  AMediaFormat_setInt32(f.get(), "width", 16);
  AMediaFormat_setInt32(f.get(), "height", 8);
  Check(Invoke<media_status_t>("AMediaCodec_configure", c,
                               static_cast<const AMediaFormat*>(f.get()),
                               static_cast<ANativeWindow*>(window.get()),
                               static_cast<AMediaCrypto*>(nullptr), uint32_t{0}) == 0 &&
            Invoke<media_status_t>("AMediaCodec_setOnFrameRenderedCallback", c,
                                   abi::OnFrameRendered{SyncRendered},
                                   static_cast<void*>(nullptr)) == 0 &&
            Invoke<media_status_t>("AMediaCodec_start", c) == 0,
        "synchronous surface decoder started");
  auto wait = [](int count) {
    for (int i = 0; i < 200 && sync_rendered < count; ++i) std::this_thread::sleep_for(5ms);
  };
  Check(RenderOne(c, 1000), "synchronous frame rendered");
  wait(1);
  Check(sync_rendered == 1, "rendered-frame callback before flush");
  Check(Invoke<media_status_t>("AMediaCodec_flush", c) == 0, "synchronous flush");
  Check(RenderOne(c, 2000), "synchronous frame rendered after flush without start");
  wait(2);
  Check(sync_rendered == 2, "rendered-frame callbacks continue after a synchronous flush");
  Invoke<media_status_t>("AMediaCodec_stop", c);
  Invoke<media_status_t>("AMediaCodec_delete", c);
  video_decode_fixture = false;
}

#include "jni_codec_callbacks.inc"

int main() {
  jni_callbacks_host::Run();
  CallbackQueue();
  Synchronous();
  DelayedStartEpoch();
  InvalidPcmLayout();
  PersistentSurface();
  Asynchronous(false, false, false);
  Asynchronous(true, false, false);
  Asynchronous(false, true, false);
  for (int i = 0; i < 32; ++i) Asynchronous(false, false, true);
  Check(tls_entries == 35,
        "one loaded-code entry per native notification worker");
  AdapterContracts();
  SerializedCallbacks();
  SyncFlushRendered();
  std::printf("NDK codec host: %d checks, %d failures\n", checks.load(),
              failures.load());
  return failures == 0 ? 0 : 1;
}
