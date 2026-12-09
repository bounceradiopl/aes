// SPDX-License-Identifier: GPL-3.0-or-later
// Format detection and the decoder factory for the Icecast input (spec §5); the FLAC-in-Ogg
// decoder (libFLAC + libogg, linked in). The MP3 and AAC decoders live with their libraries
// (codec_lame.cpp, codec_fdk.cpp).
//
// FLAC in Ogg: the Ogg layer is read here with libogg (page by page, so a stream that arrives in
// pieces never makes libFLAC wait for bytes that are not there), and every Ogg packet is handed
// to libFLAC's native decoder: the first packet holds the mapping header, "fLaC" and STREAMINFO
// (https://xiph.org/flac/ogg_mapping.html), the later ones are metadata blocks and then one FLAC
// frame each. A new Ogg logical stream (BOS page, e.g. after the source reconnected) restarts the
// decoder.
#include "stream_decoder.hpp"

#include <FLAC/stream_decoder.h>
#include <ogg/ogg.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "codec_impl.hpp"

namespace bam::encoder {

namespace detail {
// MPEG audio Layer III header at p: frame length in bytes, 0 when it is not one.
size_t mp3_frame_length(const uint8_t* p, size_t avail) {
  static const uint32_t kBitratesV1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
  static const uint32_t kBitratesV2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
  static const uint32_t kRates[3] = {44100, 48000, 32000};
  if (avail < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return 0;
  const int version = (p[1] >> 3) & 3;  // 3 = MPEG-1, 2 = MPEG-2, 0 = MPEG-2.5
  const int layer = (p[1] >> 1) & 3;    // 1 = Layer III
  const int br = p[2] >> 4, sr = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
  if (version == 1 || layer != 1 || br == 0 || br == 15 || sr == 3) return 0;
  const bool v1 = version == 3;
  const uint32_t rate = kRates[sr] / (v1 ? 1u : version == 2 ? 2u : 4u);
  const uint32_t kbps = v1 ? kBitratesV1[br] : kBitratesV2[br];
  return (v1 ? 144000u : 72000u) * kbps / rate + size_t(pad);
}

}  // namespace detail

namespace {

using detail::mp3_frame_length;


std::string normalized_type(std::string_view ct) {
  const size_t semi = ct.find(';');
  if (semi != std::string_view::npos) ct = ct.substr(0, semi);
  while (!ct.empty() && (ct.front() == ' ' || ct.front() == '\t')) ct.remove_prefix(1);
  while (!ct.empty() && (ct.back() == ' ' || ct.back() == '\t')) ct.remove_suffix(1);
  std::string s(ct);
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// ADTS header at p (sync 0xFFF, layer 0): frame length in bytes, 0 when it is not one.
size_t adts_frame_length(const uint8_t* p, size_t avail) {
  if (avail < 7 || p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return 0;
  if (((p[2] >> 2) & 0xF) > 12) return 0;  // sampling frequency index
  const size_t len = size_t(p[3] & 3) << 11 | size_t(p[4]) << 3 | size_t(p[5] >> 5);
  return len >= 7 ? len : 0;
}

// The first frame header in `data` (an unconfirmed one only at offset 0): a header whose frame
// is followed by another header of the same kind, when that fits in `data`.
StreamFormat find_frames(std::span<const uint8_t> data) {
  const size_t scan = std::min<size_t>(data.size(), 4096);
  for (size_t i = 0; i < scan; ++i) {
    const uint8_t* p = data.data() + i;
    const size_t avail = data.size() - i;
    if (const size_t len = mp3_frame_length(p, avail)) {
      if (len + 4 <= avail ? mp3_frame_length(p + len, avail - len) != 0 : i == 0) return StreamFormat::Mp3;
    } else if (const size_t alen = adts_frame_length(p, avail)) {
      if (alen + 7 <= avail ? adts_frame_length(p + alen, avail - alen) != 0 : i == 0) return StreamFormat::AacAdts;
    }
  }
  return StreamFormat::Unknown;
}

bool is_ogg_type(const std::string& t) {
  return t == "application/ogg" || t == "audio/ogg" || t == "audio/x-ogg" || t == "application/x-ogg";
}

}  // namespace

StreamFormat detect_stream_format(std::string_view content_type, std::span<const uint8_t> head) {
  const std::string type = normalized_type(content_type);
  const bool mp3_type = type == "audio/mpeg" || type == "audio/mp3" || type == "audio/x-mpeg";
  const bool aac_type = type == "audio/aac" || type == "audio/aacp" || type == "audio/x-aac";

  // Ogg: the first packet of the first page names the codec
  if (head.size() >= 4 && std::memcmp(head.data(), "OggS", 4) == 0) {
    if (head.size() < 27) return StreamFormat::Unknown;
    const size_t packet = 27 + size_t(head[26]);
    if (head.size() < packet + 5) return StreamFormat::Unknown;
    return std::memcmp(head.data() + packet, "\x7F" "FLAC", 5) == 0 ? StreamFormat::OggFlac : StreamFormat::OggOther;
  }

  // an ID3v2 tag in front of the first frame
  size_t start = 0;
  if (head.size() >= 10 && std::memcmp(head.data(), "ID3", 3) == 0) {
    const size_t tag = 10 + (size_t(head[6] & 0x7F) << 21 | size_t(head[7] & 0x7F) << 14 | size_t(head[8] & 0x7F) << 7 |
                             size_t(head[9] & 0x7F)) +
                       ((head[5] & 0x10) ? 10 : 0);
    if (tag >= head.size()) {  // the tag is longer than what we have: only the header can tell
      if (mp3_type) return StreamFormat::Mp3;
      if (aac_type) return StreamFormat::AacAdts;
      return type.empty() ? StreamFormat::Mp3 : StreamFormat::Unknown;
    }
    start = tag;
  }
  const StreamFormat frames = find_frames(head.subspan(start));
  if (frames != StreamFormat::Unknown) return frames;

  if (mp3_type) return StreamFormat::Mp3;
  if (aac_type) return StreamFormat::AacAdts;
  if (is_ogg_type(type)) return StreamFormat::Unknown;  // Ogg: needs the first bytes
  return StreamFormat::Unknown;
}

std::string stream_format_name(StreamFormat f) {
  switch (f) {
    case StreamFormat::Mp3: return "MP3";
    case StreamFormat::AacAdts: return "AAC";
    case StreamFormat::OggFlac: return "FLAC";
    case StreamFormat::OggOther: return "Ogg (nieobsługiwany kodek)";
    case StreamFormat::Unknown: break;
  }
  return "nieznany format";
}

namespace detail {

namespace {

constexpr size_t kMappingHeader = 9;  // 0x7F "FLAC" major minor header-packets(2 bytes): then "fLaC"

class OggFlacDecoder final : public StreamDecoder {
 public:
  OggFlacDecoder() { ogg_sync_init(&sync_); }
  ~OggFlacDecoder() override {
    destroy_flac();
    drop_stream();
    ogg_sync_clear(&sync_);
  }

  bool feed(std::span<const uint8_t> bytes, std::vector<float>& out, std::string* error) override {
    if (!failed_.empty()) return fail(error);
    limiter_.begin(out);
    out_ = &out;
    const bool ok = feed_limited(bytes, out);
    limiter_.end(out);
    return ok ? true : fail(error);
  }

  bool pending() const override { return failed_.empty() && (more_ || limiter_.has_spill()); }

  DecodedInfo info() const override { return info_; }

 private:
  bool fail(std::string* error) {
    if (error) *error = failed_;
    more_ = false;
    return false;
  }

  // Decodes packets (those still queued in libogg first, then new pages) until the queues are
  // empty or the cap is reached.
  bool feed_limited(std::span<const uint8_t> bytes, std::vector<float>& out) {
    const size_t queued = size_t(sync_.fill - sync_.returned);
    if (queued + bytes.size() > kMaxQueuedInput) {
      failed_ = "bufor wejściowy dekodera FLAC jest przepełniony";
      return false;
    }
    if (!bytes.empty()) {
      char* buf = ogg_sync_buffer(&sync_, long(bytes.size()));
      if (!buf) {
        failed_ = "brak pamięci na dekodowanie strumienia FLAC";
        return false;
      }
      std::memcpy(buf, bytes.data(), bytes.size());
      ogg_sync_wrote(&sync_, long(bytes.size()));
    }
    more_ = false;
    for (;;) {
      if (limiter_.full(out)) {
        more_ = true;
        break;
      }
      if (have_stream_) {
        ogg_packet packet;
        const int r = ogg_stream_packetout(&os_, &packet);
        if (r != 0) {  // r < 0: a gap, the packet before it is lost, the next ones are fine
          if (r > 0) handle_packet(packet);
          if (!failed_.empty()) return false;
          continue;
        }
      }
      ogg_page page;
      const int r = ogg_sync_pageout(&sync_, &page);
      if (r == 0) break;
      if (r > 0) handle_page(page);  // r < 0: bytes were skipped to find the next page
      if (!failed_.empty()) return false;
    }
    since_output_ = limiter_.produced(out) ? 0 : since_output_ + bytes.size();
    if (since_output_ > kDecoderJunkLimit) {
      failed_ = "w strumieniu Ogg nie ma rozpoznawalnych ramek FLAC";
      return false;
    }
    return true;
  }

  // ---- Ogg layer ----

  void drop_stream() {
    if (have_stream_) ogg_stream_clear(&os_);
    have_stream_ = false;
  }

  void handle_page(ogg_page& page) {
    const int serial = ogg_page_serialno(&page);
    if (ogg_page_bos(&page)) {  // a new logical stream
      drop_stream();
      if (ogg_stream_init(&os_, serial) != 0) {
        failed_ = "nie udało się utworzyć strumienia Ogg";
        return;
      }
      have_stream_ = true;
      serial_ = serial;
      first_packet_ = true;
      destroy_flac();
    } else if (!have_stream_ || serial != serial_) {
      return;  // a page of a stream we are not following
    }
    ogg_stream_pagein(&os_, &page);  // its packets are taken by feed_limited()
  }

  void handle_packet(const ogg_packet& packet) {
    const uint8_t* d = packet.packet;
    const size_t n = size_t(packet.bytes);
    if (first_packet_) {
      first_packet_ = false;
      if (n < kMappingHeader + 4 + 4 + 34 || std::memcmp(d, "\x7F" "FLAC", 5) != 0 || d[5] != 1 ||
          std::memcmp(d + kMappingHeader, "fLaC", 4) != 0) {
        failed_ = "strumień Ogg nie zawiera FLAC";
        return;
      }
      header_.assign(d + kMappingHeader, d + n);  // "fLaC" + STREAMINFO
      if (!create_flac() || !run_native(header_.data(), header_.size()) || info_.sample_rate == 0) {
        if (failed_.empty()) failed_ = "nieprawidłowy nagłówek FLAC w strumieniu Ogg";
      }
      return;
    }
    if (!flac_) return;  // the stream header was lost
    audio_bytes_ += n;
    run_native(d, n);
  }

  // ---- libFLAC (native frames) ----

  bool create_flac() {
    destroy_flac();
    flac_ = FLAC__stream_decoder_new();
    if (!flac_) {
      failed_ = "nie udało się utworzyć dekodera FLAC";
      return false;
    }
    if (FLAC__stream_decoder_init_stream(flac_, &read_cb, nullptr, nullptr, nullptr, nullptr, &write_cb, &meta_cb,
                                         &error_cb, this) != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
      destroy_flac();
      failed_ = "nie udało się uruchomić dekodera FLAC";
      return false;
    }
    return true;
  }

  void destroy_flac() {
    if (!flac_) return;
    FLAC__stream_decoder_finish(flac_);
    FLAC__stream_decoder_delete(flac_);
    flac_ = nullptr;
  }

  // One Ogg packet = one libFLAC step (a metadata block or a frame). When libFLAC wants more bytes
  // than the packet holds, the packet is damaged: the decoder is rebuilt, the stream goes on.
  bool run_native(const uint8_t* data, size_t n) {
    queue_ = data;
    queue_size_ = n;
    const bool ok = FLAC__stream_decoder_process_single(flac_);
    queue_ = nullptr;
    queue_size_ = 0;
    switch (FLAC__stream_decoder_get_state(flac_)) {
      case FLAC__STREAM_DECODER_END_OF_STREAM:
      case FLAC__STREAM_DECODER_OGG_ERROR:
      case FLAC__STREAM_DECODER_SEEK_ERROR:
      case FLAC__STREAM_DECODER_ABORTED:
      case FLAC__STREAM_DECODER_MEMORY_ALLOCATION_ERROR:
      case FLAC__STREAM_DECODER_UNINITIALIZED: return rebuild_flac();
      default: break;
    }
    return ok;
  }

  bool rebuild_flac() {
    if (!create_flac()) return false;
    queue_ = header_.data();
    queue_size_ = header_.size();
    FLAC__stream_decoder_process_single(flac_);  // "fLaC" + STREAMINFO again
    queue_ = nullptr;
    queue_size_ = 0;
    return FLAC__stream_decoder_get_state(flac_) != FLAC__STREAM_DECODER_ABORTED;
  }

  static FLAC__StreamDecoderReadStatus read_cb(const FLAC__StreamDecoder*, FLAC__byte buffer[], size_t* bytes,
                                               void* client) {
    auto* self = static_cast<OggFlacDecoder*>(client);
    const size_t n = std::min(*bytes, self->queue_size_);
    if (n == 0) return FLAC__STREAM_DECODER_READ_STATUS_ABORT;  // never wait: the packet is all there is
    std::memcpy(buffer, self->queue_, n);
    self->queue_ += n;
    self->queue_size_ -= n;
    *bytes = n;
    return FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
  }

  static FLAC__StreamDecoderWriteStatus write_cb(const FLAC__StreamDecoder*, const FLAC__Frame* frame,
                                                 const FLAC__int32* const buffer[], void* client) {
    auto* self = static_cast<OggFlacDecoder*>(client);
    const unsigned channels = frame->header.channels, bps = frame->header.bits_per_sample;
    // a frame that does not match STREAMINFO is damaged or hostile: skipped
    const unsigned max_block = self->max_blocksize_ ? self->max_blocksize_ : 65535;
    if (channels < 1 || bps < 4 || bps > 32 || frame->header.blocksize > max_block ||
        frame->header.sample_rate != self->info_.sample_rate || int(channels) != self->info_.channels)
      return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    const float scale = 1.0f / float(uint64_t(1) << (bps - 1));
    std::vector<float>& out = *self->out_;
    for (unsigned i = 0; i < frame->header.blocksize; ++i) {
      const float l = float(buffer[0][i]) * scale;
      out.push_back(l);
      out.push_back(channels > 1 ? float(buffer[1][i]) * scale : l);
    }
    self->decoded_samples_ += frame->header.blocksize;
    self->info_.bitrate_kbps =
        int(double(self->audio_bytes_) * 8.0 * double(frame->header.sample_rate) / double(self->decoded_samples_) / 1000.0);
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
  }

  static void meta_cb(const FLAC__StreamDecoder*, const FLAC__StreamMetadata* m, void* client) {
    auto* self = static_cast<OggFlacDecoder*>(client);
    if (m->type != FLAC__METADATA_TYPE_STREAMINFO) return;
    self->info_.sample_rate = m->data.stream_info.sample_rate;
    self->info_.channels = int(m->data.stream_info.channels);
    self->info_.codec = "FLAC";
    self->max_blocksize_ = m->data.stream_info.max_blocksize;
  }

  static void error_cb(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {}

  ogg_sync_state sync_{};
  ogg_stream_state os_{};
  bool have_stream_ = false;
  int serial_ = 0;
  bool first_packet_ = true;
  FLAC__StreamDecoder* flac_ = nullptr;
  std::vector<uint8_t> header_;  // "fLaC" + STREAMINFO of the current logical stream
  const uint8_t* queue_ = nullptr;
  size_t queue_size_ = 0;
  std::vector<float>* out_ = nullptr;
  DecodedInfo info_;
  FeedLimiter limiter_;
  bool more_ = false;
  unsigned max_blocksize_ = 0;  // from STREAMINFO
  uint64_t audio_bytes_ = 0, decoded_samples_ = 0;
  size_t since_output_ = 0;
  std::string failed_;
};

}  // namespace

std::unique_ptr<StreamDecoder> make_ogg_flac_decoder(std::string*) { return std::make_unique<OggFlacDecoder>(); }

}  // namespace detail

std::unique_ptr<StreamDecoder> make_stream_decoder(StreamFormat format, std::string* error) {
  auto set = [&](const char* message) {
    if (error) *error = message;
  };
  switch (format) {
    case StreamFormat::Mp3: {
      auto api = detail::cached_lame();
      if (!api) {
        set("brak biblioteki MP3 (libmp3lame): nie można odtworzyć strumienia MP3");
        return nullptr;
      }
      return detail::make_lame_decoder(std::move(api), error);
    }
    case StreamFormat::AacAdts: {
      auto api = detail::cached_fdk();
      if (!api) {
        set("brak biblioteki AAC (libfdk-aac): nie można odtworzyć strumienia AAC");
        return nullptr;
      }
      return detail::make_fdk_decoder(std::move(api), error);
    }
    case StreamFormat::OggFlac: return detail::make_ogg_flac_decoder(error);
    case StreamFormat::OggOther: set("nieobsługiwany format: Ogg z kodekiem innym niż FLAC"); return nullptr;
    case StreamFormat::Unknown: break;
  }
  set("nierozpoznany format strumienia");
  return nullptr;
}

}  // namespace bam::encoder
