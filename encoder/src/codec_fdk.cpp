// SPDX-License-Identifier: GPL-3.0-or-later
// Additional permission under GNU GPL version 3 section 7 for combining with the Fraunhofer FDK AAC
// Codec Library: see LICENSING.md ("Dodatkowe uprawnienie dla FDK AAC").
// AAC-LC / HE-AAC / HE-AACv2 through fdk-aac, loaded at run time (spec §5.3): CBR, ADTS,
// afterburner on, 16-bit PCM input converted from float with saturation.
#include <aacdecoder_lib.h>
#include <aacenc_lib.h>

#include <algorithm>

#include "bam/platform/dynlib.hpp"
#include "codec_impl.hpp"

namespace bam::encoder::detail {

struct FdkApi {
  platform::DynamicLibrary lib;
  decltype(&::aacEncOpen) open = nullptr;
  decltype(&::aacEncClose) close = nullptr;
  decltype(&::aacEncEncode) encode = nullptr;
  decltype(&::aacEncInfo) info = nullptr;
  decltype(&::aacEncoder_SetParam) set_param = nullptr;
  decltype(&::aacEncoder_GetParam) get_param = nullptr;
  // Decoder: optional; a library without it still encodes. dec_set_param is only a refinement.
  decltype(&::aacDecoder_Open) dec_open = nullptr;
  decltype(&::aacDecoder_Fill) dec_fill = nullptr;
  decltype(&::aacDecoder_DecodeFrame) dec_decode = nullptr;
  decltype(&::aacDecoder_GetStreamInfo) dec_info = nullptr;
  decltype(&::aacDecoder_Close) dec_close = nullptr;
  decltype(&::aacDecoder_SetParam) dec_set_param = nullptr;
  bool has_decoder() const { return dec_open && dec_fill && dec_decode && dec_info && dec_close; }
};

namespace {

template <typename Fn>
bool resolve(const platform::DynamicLibrary& lib, const char* name, Fn& fn) {
  fn = reinterpret_cast<Fn>(lib.symbol(name));
  return fn != nullptr;
}

std::string hex(unsigned v) {
  static const char* digits = "0123456789abcdef";
  std::string s;
  do {
    s.insert(s.begin(), digits[v & 0xF]);
    v >>= 4;
  } while (v);
  return "0x" + s;
}

class FdkEncoder final : public AudioEncoder {
 public:
  FdkEncoder(Codec codec, std::shared_ptr<const FdkApi> api) : codec_(codec), api_(std::move(api)) {}
  ~FdkEncoder() override { close(); }

  bool open(const EncoderSettings& s, std::string* error) override {
    close();
    clear_failed();
    if (!check_open_settings(codec_, s, error)) return false;
    const std::string label = codec_label(codec_);
    HANDLE_AACENCODER h = nullptr;
    if (api_->open(&h, 0, UINT(s.channels)) != AACENC_OK || !h) {
      if (error) *error = "nie udało się utworzyć kodera " + label + " (fdk-aac)";
      return false;
    }
    const UINT aot = codec_ == Codec::AacLc ? AOT_AAC_LC : codec_ == Codec::HeAac ? AOT_SBR : AOT_PS;
    const struct {
      AACENC_PARAM param;
      UINT value;
    } params[] = {
        {AACENC_AOT, aot},
        {AACENC_SAMPLERATE, s.sample_rate},
        {AACENC_CHANNELMODE, MODE_2},
        {AACENC_CHANNELORDER, 1},  // WAV order: L, R
        {AACENC_BITRATEMODE, 0},   // CBR
        {AACENC_BITRATE, s.bitrate_kbps * 1000},
        {AACENC_TRANSMUX, TT_MP4_ADTS},
        {AACENC_AFTERBURNER, 1},
    };
    for (const auto& p : params) {
      const AACENC_ERROR e = api_->set_param(h, p.param, p.value);
      if (e != AACENC_OK) {
        api_->close(&h);
        if (error) *error = "fdk-aac odrzucił ustawienia " + label + " (parametr " + hex(unsigned(p.param)) +
                            ", kod " + hex(unsigned(e)) + ")";
        return false;
      }
    }
    // a call without buffers applies the parameters
    const AACENC_ERROR e = api_->encode(h, nullptr, nullptr, nullptr, nullptr);
    AACENC_InfoStruct info{};
    if (e != AACENC_OK || api_->info(h, &info) != AACENC_OK) {
      api_->close(&h);
      if (error) *error = "fdk-aac odrzucił ustawienia " + label + " (kod " + hex(unsigned(e)) + ")";
      return false;
    }
    // fdk-aac lowers a bitrate it cannot reach instead of failing; the stream must carry the
    // configured one (validate_encoder_settings already keeps to what fdk-aac reaches)
    const UINT bitrate = api_->get_param(h, AACENC_BITRATE);
    if (bitrate != s.bitrate_kbps * 1000) {
      api_->close(&h);
      if (error)
        *error = "fdk-aac nie obsługuje bitrate " + std::to_string(s.bitrate_kbps) + " kb/s dla " + label + " przy " +
                 std::to_string(s.sample_rate) + " Hz (proponuje " + std::to_string(bitrate / 1000) + " kb/s)";
      return false;
    }
    h_ = h;
    channels_ = s.channels;
    out_buf_.resize(std::max<size_t>(info.maxOutBufBytes, 8192));
    pcm_.clear();
    return true;
  }

  void encode(const float* pcm, size_t frames, std::vector<uint8_t>& out) override {
    if (!h_) return;
    const size_t n = frames * size_t(channels_);
    pcm_.reserve(pcm_.size() + n);
    for (size_t i = 0; i < n; ++i) pcm_.push_back(INT_PCM(float_to_pcm16(pcm[i])));
    run(false, out);
  }

  void flush(std::vector<uint8_t>& out) override {
    if (!h_) return;
    run(true, out);
    close();
  }

  const char* content_type() const override { return codec_content_type(codec_); }

 private:
  // Feeds the pending PCM; fdk-aac takes what fits in its frame buffer and returns at most one
  // access unit per call. With `eof` the encoder is drained until it reports the end.
  void run(bool eof, std::vector<uint8_t>& out) {
    size_t offset = 0;
    int idle_drain_calls = 0;  // eof: calls that returned nothing (the drain must end)
    for (;;) {
      const size_t remaining = pcm_.size() - offset;
      if (!eof && remaining == 0) break;
      void* in_ptr = pcm_.data() + offset;
      INT in_id = IN_AUDIO_DATA, in_size = INT(remaining * sizeof(INT_PCM)), in_el = INT(sizeof(INT_PCM));
      void* out_ptr = out_buf_.data();
      INT out_id = OUT_BITSTREAM_DATA, out_size = INT(out_buf_.size()), out_el = 1;
      AACENC_BufDesc in_desc{1, &in_ptr, &in_id, &in_size, &in_el};
      AACENC_BufDesc out_desc{1, &out_ptr, &out_id, &out_size, &out_el};
      AACENC_InArgs in_args{eof ? -1 : INT(remaining), 0};
      AACENC_OutArgs out_args{};
      const AACENC_ERROR e = take_injected_failure() ? AACENC_ENCODE_ERROR
                                                     : api_->encode(h_, &in_desc, &out_desc, &in_args, &out_args);
      if (eof && e == AACENC_ENCODE_EOF) break;  // drained
      if (e != AACENC_OK) return fail_encode("kod " + hex(unsigned(e)));
      offset += size_t(out_args.numInSamples);
      if (out_args.numOutBytes > 0) out.insert(out.end(), out_buf_.begin(), out_buf_.begin() + out_args.numOutBytes);
      if (!eof && out_args.numInSamples == 0 && out_args.numOutBytes == 0)
        return fail_encode("koder nie przyjmuje danych");  // would otherwise buffer without bound
      // fdk-aac ends a drain with AACENC_ENCODE_EOF after a few frames of delay; a library that
      // kept answering "OK, nothing" would loop here for ever
      if (eof && out_args.numOutBytes == 0 && ++idle_drain_calls > 64) break;
    }
    pcm_.erase(pcm_.begin(), pcm_.begin() + std::ptrdiff_t(offset));
  }

  // Drops the buffered PCM and the encoder; failed() until the next open().
  void fail_encode(const std::string& detail) {
    close();
    set_failed("błąd kodowania " + std::string(codec_label(codec_)) + " (fdk-aac, " + detail + ")");
  }

  size_t buffered_bytes() const override { return pcm_.size() * sizeof(INT_PCM); }

  void close() {
    if (h_) api_->close(&h_);
    h_ = nullptr;
    pcm_.clear();
  }

  Codec codec_;
  std::shared_ptr<const FdkApi> api_;
  HANDLE_AACENCODER h_ = nullptr;
  int channels_ = 2;
  std::vector<INT_PCM> pcm_;  // converted input not yet taken by the encoder
  std::vector<uint8_t> out_buf_;
};

// ADTS decoding. aacDecoder_Fill takes what fits into the decoder's own buffer, so feed() loops
// Fill / DecodeFrame until all input is taken and the decoder asks for more.
class FdkDecoder final : public StreamDecoder {
 public:
  explicit FdkDecoder(std::shared_ptr<const FdkApi> api) : api_(std::move(api)), pcm_(kMaxFrame * kMaxChannels) {}
  ~FdkDecoder() override { close(); }

  bool open(std::string* error) {
    if (!reopen()) {
      if (error) *error = "nie udało się utworzyć dekodera AAC (fdk-aac)";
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
  static constexpr size_t kMaxFrame = 2048;  // samples per channel (HE-AAC with SBR)
  static constexpr size_t kMaxChannels = 8;

  bool fail(std::string* error) {
    if (error) *error = failed_;
    queue_.clear();
    more_ = false;
    return false;
  }

  // Fill / DecodeFrame until the queue is taken and the decoder wants more, or the cap is reached.
  bool feed_limited(std::span<const uint8_t> bytes, std::vector<float>& out) {
    if (queue_.size() + bytes.size() > kMaxQueuedInput) {
      failed_ = "bufor wejściowy dekodera AAC jest przepełniony";
      return false;
    }
    queue_.insert(queue_.end(), bytes.begin(), bytes.end());
    size_t pos = 0;
    int errors = 0;
    more_ = false;
    for (;;) {
      if (limiter_.full(out)) {
        more_ = true;
        break;
      }
      const size_t before = pos;
      if (pos < queue_.size()) {
        UCHAR* buf = queue_.data() + pos;
        const UINT size = UINT(queue_.size() - pos);
        UINT valid = size;
        if (api_->dec_fill(dec_, &buf, &size, &valid) != AAC_DEC_OK) {
          if (!reopen()) {
            failed_ = "nie udało się odtworzyć dekodera AAC (fdk-aac)";
            return false;
          }
          pos = queue_.size();
          break;
        }
        pos += size - valid;
      }
      const AAC_DECODER_ERROR e = api_->dec_decode(dec_, pcm_.data(), INT(pcm_.size()), 0);
      if (e == AAC_DEC_OK) {
        errors = 0;
        take_frame(out);
      } else if (e == AAC_DEC_NOT_ENOUGH_BITS) {
        if (pos >= queue_.size()) break;
        if (pos == before && ++errors > 8) {  // the decoder takes no more input and wants more
          if (!reopen()) {
            failed_ = "nie udało się odtworzyć dekodera AAC (fdk-aac)";
            return false;
          }
          pos = queue_.size();
          break;
        }
      } else {
        // sync lost, damaged frame or an unsupported one: the decoder skips it by itself
        if (IS_INIT_ERROR(e) && !reopen()) {
          failed_ = "nie udało się odtworzyć dekodera AAC (fdk-aac)";
          return false;
        }
        if (++errors > 10000) {  // never loop for ever on a misbehaving library
          if (!reopen()) {
            failed_ = "nie udało się odtworzyć dekodera AAC (fdk-aac)";
            return false;
          }
          pos = queue_.size();
          break;
        }
      }
    }
    queue_.erase(queue_.begin(), queue_.begin() + std::ptrdiff_t(pos));
    since_output_ = limiter_.produced(out) ? 0 : since_output_ + bytes.size();
    if (since_output_ > kDecoderJunkLimit) {
      failed_ = "w strumieniu AAC nie ma rozpoznawalnych ramek ADTS";
      return false;
    }
    return true;
  }

  void close() {
    if (dec_) api_->dec_close(dec_);
    dec_ = nullptr;
  }

  bool reopen() {
    close();
    dec_ = api_->dec_open(TT_MP4_ADTS, 1);
    if (!dec_) return false;
    if (api_->dec_set_param) api_->dec_set_param(dec_, AAC_PCM_OUTPUT_CHANNEL_MAPPING, 1);  // WAV order: L, R first
    return true;
  }

  // Appends the frame just decoded as stereo; false when it holds nothing usable.
  bool take_frame(std::vector<float>& out) {
    const CStreamInfo* si = api_->dec_info(dec_);
    if (!si || si->numChannels < 1 || si->frameSize < 1 || si->sampleRate < 1) return false;
    const size_t channels = size_t(si->numChannels), frames = size_t(si->frameSize);
    if (channels > kMaxChannels || frames > kMaxFrame) return false;
    for (size_t i = 0; i < frames; ++i) {
      const float l = float(pcm_[i * channels]) / 32768.0f;
      out.push_back(l);
      out.push_back(channels > 1 ? float(pcm_[i * channels + 1]) / 32768.0f : l);
    }
    info_.sample_rate = uint32_t(si->sampleRate);
    info_.channels = si->numChannels;
    info_.bitrate_kbps = si->bitRate > 0 ? (si->bitRate + 500) / 1000 : 0;
    const bool ps = si->extAot == AOT_PS || si->aot == AOT_PS || (si->aacNumChannels == 1 && si->numChannels == 2);
    const bool sbr = si->extAot == AOT_SBR || si->aot == AOT_SBR || si->sampleRate > si->aacSampleRate;
    info_.codec = ps ? "HE-AACv2" : sbr ? "HE-AAC" : "AAC-LC";
    return true;
  }

  std::shared_ptr<const FdkApi> api_;
  HANDLE_AACDECODER dec_ = nullptr;
  std::vector<INT_PCM> pcm_;
  FeedLimiter limiter_;
  bool more_ = false;
  std::vector<uint8_t> queue_;  // input not yet given to the decoder
  DecodedInfo info_;
  size_t since_output_ = 0;
  std::string failed_;
};

}  // namespace

const std::string& library_path(const FdkApi& api) { return api.lib.path(); }

std::shared_ptr<const FdkApi> load_fdk(const std::vector<std::string>& dirs) {
#if defined(_WIN32)
  const std::vector<std::string> names = {"libfdk-aac-2.dll"};
#elif defined(__APPLE__)
  const std::vector<std::string> names = {"libfdk-aac.dylib", "libfdk-aac.2.dylib"};
#else
  const std::vector<std::string> names = {"libfdk-aac.so", "libfdk-aac.so.2"};
#endif
  auto lib = platform::DynamicLibrary::open(library_candidates(dirs, names), nullptr);
  if (!lib) return nullptr;
  auto api = std::make_shared<FdkApi>();
  api->lib = std::move(*lib);
  const auto& l = api->lib;
  const bool ok = resolve(l, "aacEncOpen", api->open) && resolve(l, "aacEncClose", api->close) &&
                  resolve(l, "aacEncEncode", api->encode) && resolve(l, "aacEncInfo", api->info) &&
                  resolve(l, "aacEncoder_SetParam", api->set_param) &&
                  resolve(l, "aacEncoder_GetParam", api->get_param);
  if (!ok) return nullptr;
  // optional: the decoder
  const bool decoder = resolve(l, "aacDecoder_Open", api->dec_open) && resolve(l, "aacDecoder_Fill", api->dec_fill) &&
                       resolve(l, "aacDecoder_DecodeFrame", api->dec_decode) &&
                       resolve(l, "aacDecoder_GetStreamInfo", api->dec_info) &&
                       resolve(l, "aacDecoder_Close", api->dec_close);
  if (!decoder) api->dec_open = nullptr, api->dec_fill = nullptr, api->dec_decode = nullptr, api->dec_info = nullptr, api->dec_close = nullptr;
  resolve(l, "aacDecoder_SetParam", api->dec_set_param);  // a refinement only
  return api;
}

std::unique_ptr<AudioEncoder> make_fdk_encoder(Codec codec, std::shared_ptr<const FdkApi> api) {
  return std::make_unique<FdkEncoder>(codec, std::move(api));
}

std::shared_ptr<const FdkApi> load_fdk_without_decoder(const std::vector<std::string>& dirs) {
  auto api = std::const_pointer_cast<FdkApi>(load_fdk(dirs));
  if (api)
    api->dec_open = nullptr, api->dec_fill = nullptr, api->dec_decode = nullptr, api->dec_info = nullptr,
    api->dec_close = nullptr;
  return api;
}

std::unique_ptr<StreamDecoder> make_fdk_decoder(std::shared_ptr<const FdkApi> api, std::string* error) {
  if (!api || !api->has_decoder()) {
    if (error) *error = "biblioteka AAC (fdk-aac) nie zawiera dekodera: nie można odtworzyć strumienia AAC";
    return nullptr;
  }
  auto dec = std::make_unique<FdkDecoder>(std::move(api));
  if (!dec->open(error)) return nullptr;
  return dec;
}

}  // namespace bam::encoder::detail
