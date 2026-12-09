// SPDX-License-Identifier: GPL-3.0-or-later
// MP3 through LAME, loaded at run time (LGPL, spec §5.3): CBR, quality 2, joint stereo.
#include <lame.h>

#include <algorithm>
#include <cstdarg>
#include <cstring>

#include "bam/platform/dynlib.hpp"
#include "codec_impl.hpp"

namespace bam::encoder::detail {

struct LameApi {
  platform::DynamicLibrary lib;
  decltype(&::lame_init) init = nullptr;
  decltype(&::lame_close) close = nullptr;
  decltype(&::lame_set_errorf) set_errorf = nullptr;
  decltype(&::lame_set_debugf) set_debugf = nullptr;
  decltype(&::lame_set_msgf) set_msgf = nullptr;
  decltype(&::lame_set_in_samplerate) set_in_samplerate = nullptr;
  decltype(&::lame_set_out_samplerate) set_out_samplerate = nullptr;
  decltype(&::lame_set_num_channels) set_num_channels = nullptr;
  decltype(&::lame_set_mode) set_mode = nullptr;
  decltype(&::lame_set_VBR) set_vbr = nullptr;
  decltype(&::lame_set_brate) set_brate = nullptr;
  decltype(&::lame_set_quality) set_quality = nullptr;
  decltype(&::lame_set_bWriteVbrTag) set_write_vbr_tag = nullptr;
  decltype(&::lame_init_params) init_params = nullptr;
  decltype(&::lame_encode_buffer_interleaved_ieee_float) encode_interleaved = nullptr;
  decltype(&::lame_encode_flush) flush = nullptr;
  // Decoder (hip, LAME's mpglib): optional; a library without it still encodes.
  decltype(&::hip_decode_init) hip_init = nullptr;
  decltype(&::hip_decode1_headers) hip_decode = nullptr;
  decltype(&::hip_decode_exit) hip_exit = nullptr;
  decltype(&::hip_set_errorf) hip_set_errorf = nullptr;  // optional: silences mpglib's messages
  decltype(&::hip_set_debugf) hip_set_debugf = nullptr;
  decltype(&::hip_set_msgf) hip_set_msgf = nullptr;
  bool has_decoder() const { return hip_init && hip_decode && hip_exit; }
};

namespace {

template <typename Fn>
bool resolve(const platform::DynamicLibrary& lib, const char* name, Fn& fn) {
  fn = reinterpret_cast<Fn>(lib.symbol(name));
  return fn != nullptr;
}

void quiet(const char*, va_list) {}

constexpr size_t kChunkFrames = 1152 * 4;

class LameEncoder final : public AudioEncoder {
 public:
  explicit LameEncoder(std::shared_ptr<const LameApi> api) : api_(std::move(api)) {}
  ~LameEncoder() override { close(); }

  bool open(const EncoderSettings& s, std::string* error) override {
    close();
    clear_failed();
    if (!check_open_settings(Codec::Mp3, s, error)) return false;
    lame_t gf = api_->init();
    if (!gf) {
      if (error) *error = "nie udało się utworzyć kodera MP3 (LAME)";
      return false;
    }
    api_->set_errorf(gf, quiet);
    api_->set_debugf(gf, quiet);
    api_->set_msgf(gf, quiet);
    api_->set_in_samplerate(gf, int(s.sample_rate));
    api_->set_out_samplerate(gf, int(s.sample_rate));  // never resample inside LAME
    api_->set_num_channels(gf, s.channels);
    api_->set_mode(gf, JOINT_STEREO);
    api_->set_vbr(gf, vbr_off);
    api_->set_brate(gf, int(s.bitrate_kbps));
    api_->set_quality(gf, 2);
    api_->set_write_vbr_tag(gf, 0);  // a stream has no place for the Xing/Info frame
    const int rc = api_->init_params(gf);
    if (rc < 0) {
      api_->close(gf);
      if (error) *error = "LAME odrzucił ustawienia MP3 (kod " + std::to_string(rc) + ")";
      return false;
    }
    gf_ = gf;
    return true;
  }

  void encode(const float* pcm, size_t frames, std::vector<uint8_t>& out) override {
    if (!gf_) return;
    while (frames > 0) {
      const size_t n = std::min(frames, kChunkFrames);
      // saturate like the 16-bit codecs: LAME would otherwise encode the overshoot
      clipped_.resize(n * 2);
      for (size_t i = 0; i < clipped_.size(); ++i)
        clipped_[i] = pcm[i] != pcm[i] ? 0.0f : std::clamp(pcm[i], -1.0f, 1.0f);  // NaN -> silence
      mp3_.resize(n * 5 / 4 + 7200);  // worst case from lame.h
      const int got = take_injected_failure()
                          ? -1
                          : api_->encode_interleaved(gf_, clipped_.data(), int(n), mp3_.data(), int(mp3_.size()));
      if (got < 0) return fail_encode(got);
      out.insert(out.end(), mp3_.begin(), mp3_.begin() + got);
      pcm += n * 2;
      frames -= n;
    }
  }

  void flush(std::vector<uint8_t>& out) override {
    if (!gf_) return;
    mp3_.resize(7200);
    const int got = take_injected_failure() ? -1 : api_->flush(gf_, mp3_.data(), int(mp3_.size()));
    if (got < 0) return fail_encode(got);
    out.insert(out.end(), mp3_.begin(), mp3_.begin() + got);
    close();
  }

  const char* content_type() const override { return codec_content_type(Codec::Mp3); }

 private:
  void fail_encode(int code) {
    close();
    set_failed("błąd kodowania MP3 (LAME, kod " + std::to_string(code) + ")");
  }

  void close() {
    if (gf_) api_->close(gf_);
    gf_ = nullptr;
  }

  std::shared_ptr<const LameApi> api_;
  lame_t gf_ = nullptr;
  std::vector<float> clipped_;
  std::vector<unsigned char> mp3_;
};

// MP3 decoding with hip_decode1_headers. This class finds the frames itself (a header counts when
// the next frame starts with a header too), so mpglib only ever sees whole valid frames and
// junk or a damaged stretch costs nothing but the frames it covers. Mono output is in the left
// buffer only.
class LameDecoder final : public StreamDecoder {
 public:
  explicit LameDecoder(std::shared_ptr<const LameApi> api) : api_(std::move(api)) {}
  ~LameDecoder() override {
    if (hip_) api_->hip_exit(hip_);
  }

  bool open(std::string* error) {
    if (!create()) {
      if (error) *error = "nie udało się utworzyć dekodera MP3 (LAME)";
      return false;
    }
    return true;
  }

  bool feed(std::span<const uint8_t> bytes, std::vector<float>& out, std::string* error) override {
    if (!failed_.empty()) return fail(error);
    limiter_.begin(out);
    const bool ok = feed_limited(bytes, out);
    limiter_.end(out);
    return ok ? true : fail(error);
  }

  bool pending() const override { return failed_.empty() && (more_ || limiter_.has_spill()); }

  DecodedInfo info() const override { return info_; }

 private:
  bool fail(std::string* error) {
    if (error) *error = failed_;
    buffer_.clear();
    more_ = false;
    return false;
  }

  bool feed_limited(std::span<const uint8_t> bytes, std::vector<float>& out) {
    if (buffer_.size() + bytes.size() > kMaxQueuedInput) {
      failed_ = "bufor wejściowy dekodera MP3 jest przepełniony";
      return false;
    }
    buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
    size_t pos = 0;
    more_ = false;
    while (pos + 4 <= buffer_.size()) {
      if (limiter_.full(out)) {
        more_ = true;
        break;
      }
      const uint8_t* p = buffer_.data() + pos;
      const size_t avail = buffer_.size() - pos;
      if (avail < 10 && std::memcmp(p, "ID3", std::min<size_t>(avail, 3)) == 0) break;  // a tag header, wait
      if (const size_t tag = id3_length(p, avail)) {
        if (tag > avail) break;  // wait for the rest of the tag
        pos += tag;
        continue;
      }
      const size_t len = detail::mp3_frame_length(p, avail);
      if (len == 0) {
        ++pos;
        continue;
      }
      if (pos + len + 4 > buffer_.size()) break;  // the frame and the start of the next one are not here yet
      if (detail::mp3_frame_length(p + len, avail - len) == 0) {
        ++pos;  // not a real frame
        continue;
      }
      decode_frame(p, len, out);
      pos += len;
    }
    buffer_.erase(buffer_.begin(), buffer_.begin() + std::ptrdiff_t(pos));
    since_output_ = limiter_.produced(out) ? 0 : since_output_ + bytes.size();
    if (since_output_ > kDecoderJunkLimit && failed_.empty()) failed_ = "w strumieniu MP3 nie ma rozpoznawalnych ramek";
    return failed_.empty();
  }

  bool create() {
    if (hip_) api_->hip_exit(hip_);
    hip_ = api_->hip_init();
    if (!hip_) return false;
    if (api_->hip_set_errorf) api_->hip_set_errorf(hip_, quiet);
    if (api_->hip_set_debugf) api_->hip_set_debugf(hip_, quiet);
    if (api_->hip_set_msgf) api_->hip_set_msgf(hip_, quiet);
    return true;
  }

  // Length of an ID3v2 tag at p (header, data and footer), 0 when p does not start one.
  static size_t id3_length(const uint8_t* p, size_t avail) {
    if (avail < 10 || std::memcmp(p, "ID3", 3) != 0 || p[3] == 0xFF || p[4] == 0xFF) return 0;
    if ((p[6] | p[7] | p[8] | p[9]) & 0x80) return 0;
    const size_t size = size_t(p[6]) << 21 | size_t(p[7]) << 14 | size_t(p[8]) << 7 | size_t(p[9]);
    return size > (1u << 20) ? 0 : 10 + size + ((p[5] & 0x10) ? 10 : 0);
  }

  bool decode_frame(const uint8_t* frame, size_t len, std::vector<float>& out) {
    frame_.assign(frame, frame + len);  // hip_decode takes a non-const buffer
    bool any = false;
    size_t n = len;
    for (;;) {
      const int got = api_->hip_decode(hip_, n ? frame_.data() : nullptr, n, left_, right_, &data_);
      n = 0;
      if (got < 0) {  // a frame mpglib cannot use: start its state afresh
        if (!create()) failed_ = "nie udało się odtworzyć dekodera MP3 (LAME)";
        return any;
      }
      if (got == 0) return any;
      any = true;
      remember_format();
      const short* r = data_.stereo == 1 ? left_ : right_;
      for (int i = 0; i < got; ++i) {
        out.push_back(float(left_[i]) / 32768.0f);
        out.push_back(float(r[i]) / 32768.0f);
      }
    }
  }

  void remember_format() {
    if (!data_.header_parsed) return;
    info_.sample_rate = uint32_t(data_.samplerate);
    info_.channels = data_.stereo;
    info_.bitrate_kbps = data_.bitrate;
    info_.codec = "MP3";
  }

  std::shared_ptr<const LameApi> api_;
  hip_t hip_ = nullptr;
  mp3data_struct data_{};
  short left_[2304] = {}, right_[2304] = {};
  FeedLimiter limiter_;
  bool more_ = false;
  std::vector<unsigned char> buffer_;  // input not yet used
  std::vector<unsigned char> frame_;
  DecodedInfo info_;
  size_t since_output_ = 0;
  std::string failed_;
};

}  // namespace

const std::string& library_path(const LameApi& api) { return api.lib.path(); }

std::shared_ptr<const LameApi> load_lame(const std::vector<std::string>& dirs) {
#if defined(_WIN32)
  const std::vector<std::string> names = {"libmp3lame.dll", "libmp3lame-0.dll"};
#elif defined(__APPLE__)
  const std::vector<std::string> names = {"libmp3lame.dylib", "libmp3lame.0.dylib"};
#else
  const std::vector<std::string> names = {"libmp3lame.so", "libmp3lame.so.0"};
#endif
  auto lib = platform::DynamicLibrary::open(library_candidates(dirs, names), nullptr);
  if (!lib) return nullptr;
  auto api = std::make_shared<LameApi>();
  api->lib = std::move(*lib);
  const auto& l = api->lib;
  const bool ok = resolve(l, "lame_init", api->init) && resolve(l, "lame_close", api->close) &&
                  resolve(l, "lame_set_errorf", api->set_errorf) && resolve(l, "lame_set_debugf", api->set_debugf) &&
                  resolve(l, "lame_set_msgf", api->set_msgf) &&
                  resolve(l, "lame_set_in_samplerate", api->set_in_samplerate) &&
                  resolve(l, "lame_set_out_samplerate", api->set_out_samplerate) &&
                  resolve(l, "lame_set_num_channels", api->set_num_channels) &&
                  resolve(l, "lame_set_mode", api->set_mode) && resolve(l, "lame_set_VBR", api->set_vbr) &&
                  resolve(l, "lame_set_brate", api->set_brate) && resolve(l, "lame_set_quality", api->set_quality) &&
                  resolve(l, "lame_set_bWriteVbrTag", api->set_write_vbr_tag) &&
                  resolve(l, "lame_init_params", api->init_params) &&
                  resolve(l, "lame_encode_buffer_interleaved_ieee_float", api->encode_interleaved) &&
                  resolve(l, "lame_encode_flush", api->flush);
  if (!ok) return nullptr;
  // optional: the decoder
  resolve(l, "hip_set_errorf", api->hip_set_errorf);
  resolve(l, "hip_set_debugf", api->hip_set_debugf);
  resolve(l, "hip_set_msgf", api->hip_set_msgf);
  const bool decoder = resolve(l, "hip_decode_init", api->hip_init) &&
                       resolve(l, "hip_decode1_headers", api->hip_decode) && resolve(l, "hip_decode_exit", api->hip_exit);
  if (!decoder) api->hip_init = nullptr, api->hip_decode = nullptr, api->hip_exit = nullptr;
  return api;
}

std::unique_ptr<AudioEncoder> make_lame_encoder(std::shared_ptr<const LameApi> api) {
  return std::make_unique<LameEncoder>(std::move(api));
}

std::shared_ptr<const LameApi> load_lame_without_decoder(const std::vector<std::string>& dirs) {
  auto api = std::const_pointer_cast<LameApi>(load_lame(dirs));
  if (api) api->hip_init = nullptr, api->hip_decode = nullptr, api->hip_exit = nullptr;
  return api;
}

std::unique_ptr<StreamDecoder> make_lame_decoder(std::shared_ptr<const LameApi> api, std::string* error) {
  if (!api || !api->has_decoder()) {
    if (error) *error = "biblioteka MP3 (LAME) nie zawiera dekodera: nie można odtworzyć strumienia MP3";
    return nullptr;
  }
  auto dec = std::make_unique<LameDecoder>(std::move(api));
  if (!dec->open(error)) return nullptr;
  return dec;
}

}  // namespace bam::encoder::detail
