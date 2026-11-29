// Gesher media: the encoders' selection and the bitstream helpers they share
// (encoder.h).

#include "encoder.h"

#include <bit>
#include <cstdlib>
#include <cstring>

#include "../audio/log.h"

namespace gesher::media {

namespace {

// libavc's encoder (soft_avc_encoder.cc): H.264 where Media Foundation has none.
constexpr bool kSoftAvcEncoder = true;

bool SoftVideoOnly() {
  const char* v = getenv("GESHER_VIDEO_ENCODERS");
  return v != nullptr && strcmp(v, "soft") == 0;
}

}  // namespace

const std::vector<EncoderInfo>& AvailableEncoders() {
  static const std::vector<EncoderInfo> encoders = [] {
    std::vector<EncoderInfo> all;
    const int mf_profiles = SoftVideoOnly() ? 0 : MfH264EncoderProfiles();
    if (mf_profiles != 0) {
      // Baseline and Constrained Baseline come from the negotiated MFT, or from the built-in
      // libavc fallback that VideoEncoder::Create uses when the MFT rejects them; nothing
      // else is advertised.
      const int baseline_fallback =
          kSoftAvcEncoder ? kAvcProfileBaseline | kAvcProfileConstrainedBaseline : 0;
      all.push_back({"video/avc", "mf", true, mf_profiles | baseline_fallback});
    } else if (kSoftAvcEncoder) {
      all.push_back({"video/avc", "soft", true, kAvcProfileBaseline | kAvcProfileConstrainedBaseline});
    }
    if (MfAacEncoderAvailable()) all.push_back({"audio/mp4a-latm", "mf", false});
    all.push_back({"audio/opus", "soft", false});
    std::string list;
    for (const EncoderInfo& e : all) list += (list.empty() ? "" : ", ") + e.mime + " (" + e.backend + ")";
    MEDIA_LOGI("encoders: %s", list.c_str());
    return all;
  }();
  return encoders;
}

std::unique_ptr<VideoEncoder> VideoEncoder::Create(const std::string& mime, const VideoEncoderParams& p,
                                                   std::string* error) {
  if (mime != "video/avc") {
    *error = "no video encoder for " + mime;
    return nullptr;
  }
  if (p.width <= 0 || p.height <= 0 || (p.width & 1) || (p.height & 1)) {
    *error = "unsupported size " + std::to_string(p.width) + "x" + std::to_string(p.height);
    return nullptr;
  }
  const VideoEncoderParams& params = p;
  for (const EncoderInfo& e : AvailableEncoders()) {
    if (e.mime != mime) continue;
    if (params.profile != 0 && (!std::has_single_bit(static_cast<unsigned>(params.profile)) ||
                                (e.avc_profiles & params.profile) == 0)) {
      *error = "unsupported AVC encoder profile " + std::to_string(p.profile);
      return nullptr;
    }
    if (e.backend == "mf") {
      std::string mf_error;
      auto enc = CreateMfH264Encoder(params, &mf_error);
      if (enc != nullptr) return enc;
      if (params.profile != 0 && params.profile != kAvcProfileBaseline
          && params.profile != kAvcProfileConstrainedBaseline) {
        // The software fallback cannot produce Main or High.
        *error = mf_error;
        return nullptr;
      }
      MEDIA_LOGW("H.264 encoder: Media Foundation's: %s; libavc's instead", mf_error.c_str());
    }
    // libavc's Baseline stream is also Constrained Baseline (see encoder.h).
    VideoEncoderParams soft = params;
    if (soft.profile == kAvcProfileConstrainedBaseline) soft.profile = kAvcProfileBaseline;
    return CreateSoftAvcEncoder(soft, error);
  }
  *error = "no video encoder for " + mime;
  return nullptr;
}

std::unique_ptr<AudioEncoder> AudioEncoder::Create(const std::string& mime, const AudioEncoderParams& p,
                                                   std::string* error) {
  if (p.channels < 1 || p.channels > 2) {
    *error = "unsupported channel count " + std::to_string(p.channels);
    return nullptr;
  }
  if (mime == "audio/opus") return CreateOpusEncoder(p, error);
  if (mime == "audio/mp4a-latm") {
    if (p.aac_profile != 2) {
      *error = "AAC encoder supports LC only; requested profile " + std::to_string(p.aac_profile);
      return nullptr;
    }
    if (!MfAacEncoderAvailable()) {
      *error = "no AAC encoder on this machine (Media Foundation has none)";
      return nullptr;
    }
    return CreateMfAacEncoder(p, error);
  }
  *error = "no audio encoder for " + mime;
  return nullptr;
}

}  // namespace gesher::media
