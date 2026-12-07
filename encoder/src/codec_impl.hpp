// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: run-time codec libraries and the per-codec encoder factories.
#pragma once
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "bam/encoder/audio_encoder.hpp"
#include "stream_decoder.hpp"

namespace bam::encoder::detail {

struct LameApi;  // codec_lame.cpp
struct FdkApi;   // codec_fdk.cpp

// Full paths in `dirs` only; never the bare names (no system search path, spec §5.3).
std::vector<std::string> library_candidates(const std::vector<std::string>& dirs,
                                            const std::vector<std::string>& names);

// nullptr when the library or one of its functions is missing.
std::shared_ptr<const LameApi> load_lame(const std::vector<std::string>& dirs);
std::shared_ptr<const FdkApi> load_fdk(const std::vector<std::string>& dirs);

// The libraries the encoders use (loaded once, see codecs.cpp); nullptr when missing.
std::shared_ptr<const LameApi> cached_lame();
std::shared_ptr<const FdkApi> cached_fdk();

// The path each library was loaded from.
const std::string& library_path(const LameApi& api);
const std::string& library_path(const FdkApi& api);

std::unique_ptr<AudioEncoder> make_lame_encoder(std::shared_ptr<const LameApi> api);
std::unique_ptr<AudioEncoder> make_fdk_encoder(Codec codec, std::shared_ptr<const FdkApi> api);
std::unique_ptr<AudioEncoder> make_flac_encoder();

// Stream decoders (Icecast input). The decoder functions of the libraries are optional: nullptr
// + a Polish *error when this library does not export them.
std::unique_ptr<StreamDecoder> make_lame_decoder(std::shared_ptr<const LameApi> api, std::string* error);
std::unique_ptr<StreamDecoder> make_fdk_decoder(std::shared_ptr<const FdkApi> api, std::string* error);
std::unique_ptr<StreamDecoder> make_ogg_flac_decoder(std::string* error);

// MPEG audio Layer III frame header at p (avail bytes): the frame length in bytes, 0 when p does
// not start a valid one (needs avail >= 4).
size_t mp3_frame_length(const uint8_t* p, size_t avail);

// A decoder gives up (feed() fails) after this many input bytes without a single decoded frame.
inline constexpr size_t kDecoderJunkLimit = 512 * 1024;

// One feed() appends at most this many stereo frames to `out` (a few bytes of hostile input can
// decode to megabytes: a FLAC constant frame, an empty ADTS frame); the rest stays queued.
inline constexpr size_t kMaxFeedFrames = 65536;
// A decoder holds at most this many undecoded input bytes; beyond it feed() fails.
inline constexpr size_t kMaxQueuedInput = 1024 * 1024;

// Caps the output of one feed(). A frame that decoded past the cap is cut: its tail waits in
// `spill_` and leads the output of the next feed(). Use: begin(), decode while !full(), end().
class FeedLimiter {
 public:
  void begin(std::vector<float>& out) {
    start_ = out.size();
    out.insert(out.end(), spill_.begin(), spill_.end());
    spill_.clear();
  }
  bool full(const std::vector<float>& out) const { return out.size() - start_ >= kMaxFeedFrames * 2; }
  bool produced(const std::vector<float>& out) const { return out.size() != start_; }
  void end(std::vector<float>& out) {
    const size_t cap = start_ + kMaxFeedFrames * 2;
    if (out.size() <= cap) return;
    spill_.assign(out.begin() + std::ptrdiff_t(cap), out.end());
    out.resize(cap);
  }
  bool has_spill() const { return !spill_.empty(); }

 private:
  size_t start_ = 0;
  std::vector<float> spill_;
};

// Test seams: the libraries as loaded, but without their decoder functions.
std::shared_ptr<const LameApi> load_lame_without_decoder(const std::vector<std::string>& dirs);
std::shared_ptr<const FdkApi> load_fdk_without_decoder(const std::vector<std::string>& dirs);

// open(): the settings must be for this encoder's codec and pass validate_encoder_settings().
bool check_open_settings(Codec encoder_codec, const EncoderSettings& s, std::string* error);

// Display name for messages: "MP3", "AAC-LC", "HE-AAC", "HE-AACv2", "FLAC".
const char* codec_label(Codec);

// float (full scale ±1.0) -> 16-bit PCM, rounded, saturating at the limits (no wrap-around).
inline int32_t float_to_pcm16(float x) {
  const float v = x * 32768.0f;
  if (v != v) return 0;  // NaN
  if (v >= 32767.0f) return 32767;
  if (v <= -32768.0f) return -32768;
  return static_cast<int32_t>(std::lrint(v));
}

}  // namespace bam::encoder::detail
