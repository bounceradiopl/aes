// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder 1.4, Icecast input (spec §5): format detection and the stream decoders (MP3,
// AAC / HE-AAC / HE-AACv2 in ADTS, FLAC in Ogg), fed with streams made by the project's own
// encoders in odd-sized pieces.
#include <doctest/doctest.h>

#ifdef BAM_WITH_CODECS

#include <lame.h>
#include <ogg/ogg.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bam/encoder/audio_encoder.hpp"
#include "bam/encoder/icecast.hpp"
#include "bam/encoder/version.hpp"
#include "bam/log.hpp"
#include "bam/platform/dynlib.hpp"
#include "bam/platform/tcp.hpp"
#include "../encoder/src/codec_impl.hpp"
#include "../encoder/src/icecast_input.hpp"
#include "../encoder/src/icecast_input_buffer.hpp"
#include "../encoder/src/stream_decoder.hpp"

namespace be = bam::encoder;
namespace bp = bam::platform;

namespace {

constexpr double kPi = 3.14159265358979323846;

#define SKIP_UNLESS_AVAILABLE(codec)                                                              \
  if (!be::codec_available(codec)) {                                                              \
    MESSAGE("codec library for " << std::string(be::codec_name(codec)) << " missing, skipped");   \
    return;                                                                                       \
  }

// Both channels carry the same sine (1 kHz, -6 dBFS peak by default).
std::vector<float> sine_stereo(uint32_t rate, double seconds, double freq = 1000.0, double amplitude = 0.5) {
  const size_t frames = size_t(double(rate) * seconds);
  std::vector<float> f(frames * 2);
  for (size_t i = 0; i < frames; ++i) {
    const float v = float(amplitude * std::sin(2 * kPi * freq * double(i) / double(rate)));
    f[2 * i] = f[2 * i + 1] = v;
  }
  return f;
}

std::vector<uint8_t> encode_stream(be::Codec codec, uint32_t kbps, uint32_t rate, double seconds, double amplitude = 0.5) {
  auto enc = be::make_encoder(codec);
  REQUIRE(enc);
  std::string err;
  REQUIRE_MESSAGE(enc->open({codec, kbps, rate, 2}, &err), err);
  const std::vector<float> pcm = sine_stereo(rate, seconds, 1000.0, amplitude);
  std::vector<uint8_t> out;
  const size_t frames = pcm.size() / 2;
  size_t pos = 0;
  while (pos < frames) {
    const size_t n = std::min<size_t>(1000, frames - pos);
    enc->encode(pcm.data() + pos * 2, n, out);
    pos += n;
  }
  enc->flush(out);
  return out;
}

// A mono 44.1 kHz 64 kb/s MP3 straight from LAME (the project's encoder is stereo only).
std::vector<uint8_t> encode_mono_mp3(double seconds) {
  std::string err;
  auto lib = bp::DynamicLibrary::open({BAM_MP3LAME_PATH}, &err);
  REQUIRE_MESSAGE(lib, err);
  auto init = reinterpret_cast<decltype(&lame_init)>(lib->symbol("lame_init"));
  auto close = reinterpret_cast<decltype(&lame_close)>(lib->symbol("lame_close"));
  auto set_rate = reinterpret_cast<decltype(&lame_set_in_samplerate)>(lib->symbol("lame_set_in_samplerate"));
  auto set_out = reinterpret_cast<decltype(&lame_set_out_samplerate)>(lib->symbol("lame_set_out_samplerate"));
  auto set_ch = reinterpret_cast<decltype(&lame_set_num_channels)>(lib->symbol("lame_set_num_channels"));
  auto set_mode = reinterpret_cast<decltype(&lame_set_mode)>(lib->symbol("lame_set_mode"));
  auto set_vbr = reinterpret_cast<decltype(&lame_set_VBR)>(lib->symbol("lame_set_VBR"));
  auto set_br = reinterpret_cast<decltype(&lame_set_brate)>(lib->symbol("lame_set_brate"));
  auto set_tag = reinterpret_cast<decltype(&lame_set_bWriteVbrTag)>(lib->symbol("lame_set_bWriteVbrTag"));
  auto params = reinterpret_cast<decltype(&lame_init_params)>(lib->symbol("lame_init_params"));
  auto encode = reinterpret_cast<decltype(&lame_encode_buffer_ieee_float)>(lib->symbol("lame_encode_buffer_ieee_float"));
  auto flush = reinterpret_cast<decltype(&lame_encode_flush)>(lib->symbol("lame_encode_flush"));
  REQUIRE((init && close && set_rate && set_out && set_ch && set_mode && set_vbr && set_br && set_tag && params &&
           encode && flush));
  lame_t gf = init();
  REQUIRE(gf);
  set_rate(gf, 44100);
  set_out(gf, 44100);
  set_ch(gf, 1);
  set_mode(gf, MONO);
  set_vbr(gf, vbr_off);
  set_br(gf, 64);
  set_tag(gf, 0);
  REQUIRE(params(gf) >= 0);
  const std::vector<float> st = sine_stereo(44100, seconds);
  std::vector<float> mono(st.size() / 2);
  for (size_t i = 0; i < mono.size(); ++i) mono[i] = st[2 * i];
  std::vector<uint8_t> out;
  std::vector<unsigned char> buf(mono.size() * 5 / 4 + 7200);
  const int got = encode(gf, mono.data(), nullptr, int(mono.size()), buf.data(), int(buf.size()));
  REQUIRE(got >= 0);
  out.insert(out.end(), buf.begin(), buf.begin() + got);
  const int tail = flush(gf, buf.data(), int(buf.size()));
  REQUIRE(tail >= 0);
  out.insert(out.end(), buf.begin(), buf.begin() + tail);
  close(gf);
  return out;
}

struct Decoded {
  std::vector<float> pcm;  // interleaved stereo
  be::DecodedInfo info;
  bool ok = true;
  std::string error;
};

Decoded decode_in_pieces(be::StreamFormat fmt, const std::vector<uint8_t>& bytes, size_t piece,
                         const std::vector<uint8_t>* prefix = nullptr) {
  Decoded d;
  auto dec = be::make_stream_decoder(fmt, &d.error);
  REQUIRE_MESSAGE(dec, d.error);
  auto feed_all = [&](const std::vector<uint8_t>& data) {
    for (size_t pos = 0; pos < data.size() && d.ok; pos += piece) {
      const size_t n = std::min(piece, data.size() - pos);
      d.ok = dec->feed(std::span<const uint8_t>(data.data() + pos, n), d.pcm, &d.error);
      while (d.ok && dec->pending()) d.ok = dec->feed({}, d.pcm, &d.error);  // the cap per call
    }
  };
  if (prefix) feed_all(*prefix);
  feed_all(bytes);
  d.info = dec->info();
  return d;
}

// Level (dB, RMS of the left channel) and frequency (Hz, rising zero crossings) of `frames`
// frames from `from`; also checks left == right when `identical` is set.
struct Measure {
  double rms_db = 0, hz = 0;
  bool channels_identical = true;
};
Measure measure(const std::vector<float>& stereo, uint32_t rate, size_t from, size_t frames) {
  REQUIRE(stereo.size() / 2 >= from + frames);
  Measure m;
  double acc = 0;
  int crossings = 0;
  for (size_t i = from; i < from + frames; ++i) {
    const double l = stereo[2 * i], r = stereo[2 * i + 1];
    acc += l * l;
    if (std::fabs(l - r) > 1e-6) m.channels_identical = false;
    if (i > from && stereo[2 * (i - 1)] < 0 && stereo[2 * i] >= 0) ++crossings;
  }
  m.rms_db = 10 * std::log10(acc / double(frames));
  m.hz = double(crossings) * double(rate) / double(frames);
  return m;
}

const double kSourceRmsDb = 20 * std::log10(0.5 / std::sqrt(2.0));  // -9.03 dB

struct Case {
  const char* name;
  be::Codec codec;
  be::StreamFormat fmt;
  uint32_t kbps, rate;
  uint32_t out_rate;
  int channels;
  const char* label;
};

void check_decoding(const Case& c, const std::vector<uint8_t>& bytes, size_t piece,
                    const std::vector<uint8_t>* prefix = nullptr) {
  CAPTURE(c.name);
  CAPTURE(piece);
  const Decoded d = decode_in_pieces(c.fmt, bytes, piece, prefix);
  REQUIRE_MESSAGE(d.ok, d.error);
  CHECK(d.info.sample_rate == c.out_rate);
  CHECK(d.info.channels == c.channels);
  CHECK(d.info.codec == c.label);
  // the decoder delay is at most a few thousand frames; measure 1 s from 0.5 s
  const size_t from = c.out_rate / 2;
  REQUIRE(d.pcm.size() / 2 >= from + c.out_rate);
  const Measure m = measure(d.pcm, c.out_rate, from, c.out_rate);
  CHECK(std::fabs(m.rms_db - kSourceRmsDb) <= 1.0);
  CHECK(std::fabs(m.hz - 1000.0) <= 15.0);
  if (c.channels == 1) CHECK(m.channels_identical);
  // nothing lost but the codec delay: 3 s were encoded
  CHECK(d.pcm.size() / 2 >= size_t(double(c.out_rate) * 2.7));
}

constexpr double kSeconds = 3.0;

}  // namespace

TEST_CASE("encoder input: MP3 stream decodes (128 kb/s, 44.1 kHz) in odd-sized pieces") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto bytes = encode_stream(be::Codec::Mp3, 128, 44100, kSeconds);
  const Case c{"mp3", be::Codec::Mp3, be::StreamFormat::Mp3, 128, 44100, 44100, 2, "MP3"};
  for (size_t piece : {size_t(1), size_t(7), size_t(333), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: mono MP3 decodes to both channels") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto bytes = encode_mono_mp3(kSeconds);
  const Case c{"mono mp3", be::Codec::Mp3, be::StreamFormat::Mp3, 64, 44100, 44100, 1, "MP3"};
  for (size_t piece : {size_t(7), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: AAC-LC stream decodes (128 kb/s, 48 kHz)") {
  SKIP_UNLESS_AVAILABLE(be::Codec::AacLc);
  const auto bytes = encode_stream(be::Codec::AacLc, 128, 48000, kSeconds);
  const Case c{"aac-lc", be::Codec::AacLc, be::StreamFormat::AacAdts, 128, 48000, 48000, 2, "AAC-LC"};
  for (size_t piece : {size_t(1), size_t(7), size_t(333), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: HE-AAC stream decodes (64 kb/s, 44.1 kHz)") {
  SKIP_UNLESS_AVAILABLE(be::Codec::HeAac);
  const auto bytes = encode_stream(be::Codec::HeAac, 64, 44100, kSeconds);
  const Case c{"he-aac", be::Codec::HeAac, be::StreamFormat::AacAdts, 64, 44100, 44100, 2, "HE-AAC"};
  for (size_t piece : {size_t(7), size_t(333), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: HE-AACv2 stream decodes (32 kb/s, 44.1 kHz)") {
  SKIP_UNLESS_AVAILABLE(be::Codec::HeAacV2);
  const auto bytes = encode_stream(be::Codec::HeAacV2, 32, 44100, kSeconds);
  const Case c{"he-aac v2", be::Codec::HeAacV2, be::StreamFormat::AacAdts, 32, 44100, 44100, 2, "HE-AACv2"};
  for (size_t piece : {size_t(7), size_t(333), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: FLAC in Ogg decodes (48 kHz)") {
  const auto bytes = encode_stream(be::Codec::Flac, 0, 48000, kSeconds);
  const Case c{"flac", be::Codec::Flac, be::StreamFormat::OggFlac, 0, 48000, 48000, 2, "FLAC"};
  for (size_t piece : {size_t(1), size_t(7), size_t(333), size_t(4096)}) check_decoding(c, bytes, piece);
}

TEST_CASE("encoder input: info() is final from the first decoded frame on") {
  struct Item {
    be::Codec codec;
    uint32_t kbps, rate;
    be::StreamFormat fmt;
    const char* label;
  };
  const Item items[] = {{be::Codec::Mp3, 128, 44100, be::StreamFormat::Mp3, "MP3"},
                        {be::Codec::AacLc, 128, 48000, be::StreamFormat::AacAdts, "AAC-LC"},
                        {be::Codec::HeAac, 64, 44100, be::StreamFormat::AacAdts, "HE-AAC"},
                        {be::Codec::HeAacV2, 32, 44100, be::StreamFormat::AacAdts, "HE-AACv2"},
                        {be::Codec::Flac, 0, 48000, be::StreamFormat::OggFlac, "FLAC"}};
  for (const auto& it : items) {
    CAPTURE(it.label);
    if (!be::codec_available(it.codec)) continue;
    const auto bytes = encode_stream(it.codec, it.kbps, it.rate, 1.0);
    std::string err;
    auto dec = be::make_stream_decoder(it.fmt, &err);
    REQUIRE_MESSAGE(dec, err);
    std::vector<float> out;
    for (size_t pos = 0; pos < bytes.size() && out.empty(); pos += 100) {
      REQUIRE(dec->feed(std::span<const uint8_t>(bytes.data() + pos, std::min<size_t>(100, bytes.size() - pos)), out, &err));
      while (dec->pending()) REQUIRE(dec->feed({}, out, &err));
    }
    REQUIRE_FALSE(out.empty());
    const be::DecodedInfo first = dec->info();
    CHECK(first.sample_rate == it.rate);
    CHECK(first.channels == 2);
    CHECK(first.codec == it.label);
  }
}

TEST_CASE("encoder input: FLAC is lossless through the decoder") {
  auto enc = be::make_encoder(be::Codec::Flac);
  REQUIRE(enc);
  std::string err;
  REQUIRE_MESSAGE(enc->open({be::Codec::Flac, 0, 44100, 2}, &err), err);
  std::vector<float> pcm(44100 * 2);
  uint32_t x = 7;
  for (auto& v : pcm) {
    x = x * 1664525u + 1013904223u;
    v = float(int16_t(x >> 16)) / 32768.0f;
  }
  std::vector<uint8_t> bytes;
  enc->encode(pcm.data(), pcm.size() / 2, bytes);
  enc->flush(bytes);
  const Decoded d = decode_in_pieces(be::StreamFormat::OggFlac, bytes, 333);
  REQUIRE_MESSAGE(d.ok, d.error);
  REQUIRE(d.pcm.size() == pcm.size());
  CHECK(std::memcmp(d.pcm.data(), pcm.data(), pcm.size() * sizeof(float)) == 0);
}

TEST_CASE("encoder input: FLAC chained streams (new serial after a reconnect) keep decoding") {
  const auto a = encode_stream(be::Codec::Flac, 0, 48000, 1.0);
  const auto b = encode_stream(be::Codec::Flac, 0, 48000, 1.0);
  std::vector<uint8_t> chain = a;
  chain.insert(chain.end(), b.begin(), b.end());
  const Decoded d = decode_in_pieces(be::StreamFormat::OggFlac, chain, 4096);
  REQUIRE_MESSAGE(d.ok, d.error);
  CHECK(d.pcm.size() / 2 >= size_t(48000 * 1.8));
  CHECK(d.info.codec == "FLAC");
}

TEST_CASE("encoder input: a decoder recovers from garbage before and inside a stream") {
  std::vector<uint8_t> garbage(5000);
  uint32_t x = 12345;
  for (auto& b : garbage) {
    x = x * 1664525u + 1013904223u;
    b = uint8_t(x >> 24);
  }
  struct Item {
    be::Codec codec;
    uint32_t kbps, rate;
    be::StreamFormat fmt;
    const char* label;
  };
  const Item items[] = {{be::Codec::Mp3, 128, 44100, be::StreamFormat::Mp3, "MP3"},
                        {be::Codec::AacLc, 128, 48000, be::StreamFormat::AacAdts, "AAC-LC"},
                        {be::Codec::Flac, 0, 48000, be::StreamFormat::OggFlac, "FLAC"}};
  for (const auto& it : items) {
    CAPTURE(it.label);
    if (!be::codec_available(it.codec)) continue;
    const auto bytes = encode_stream(it.codec, it.kbps, it.rate, kSeconds);
    const Case c{it.label, it.codec, it.fmt, it.kbps, it.rate, it.rate, 2, it.label};
    check_decoding(c, bytes, 333, &garbage);
  }
}

TEST_CASE("encoder input: random noise and damaged streams never crash a decoder") {
  struct Item {
    be::Codec codec;
    uint32_t kbps, rate;
    be::StreamFormat fmt;
  };
  const Item items[] = {{be::Codec::Mp3, 128, 44100, be::StreamFormat::Mp3},
                        {be::Codec::AacLc, 128, 48000, be::StreamFormat::AacAdts},
                        {be::Codec::HeAacV2, 32, 44100, be::StreamFormat::AacAdts},
                        {be::Codec::Flac, 0, 48000, be::StreamFormat::OggFlac}};
  uint32_t x = 99;
  auto next = [&] {
    x = x * 1664525u + 1013904223u;
    return x >> 8;
  };
  for (const auto& it : items) {
    if (!be::codec_available(it.codec)) continue;
    CAPTURE(be::stream_format_name(it.fmt));
    std::string err;
    {  // pure noise
      auto dec = be::make_stream_decoder(it.fmt, &err);
      REQUIRE(dec);
      std::vector<float> out;
      std::vector<uint8_t> noise(1000);
      for (int i = 0; i < 200; ++i) {
        for (auto& b : noise) b = uint8_t(next());
        bool ok = dec->feed(noise, out, &err);
        while (ok && dec->pending()) ok = dec->feed({}, out, &err);
        if (!ok) break;
      }
    }
    {  // a good stream with a byte flipped at 30, 50 and 70 % (an Ogg page with a bad checksum is
       // dropped, so the headers stay whole): the decoder stays usable and decodes the rest
      auto bytes = encode_stream(it.codec, it.kbps, it.rate, kSeconds);
      for (size_t tenths : {size_t(3), size_t(5), size_t(7)}) bytes[bytes.size() * tenths / 10] ^= uint8_t(1 + next() % 255);
      const Decoded d = decode_in_pieces(it.fmt, bytes, 1000);
      CHECK_MESSAGE(d.ok, d.error);
      CHECK(d.pcm.size() / 2 >= size_t(double(it.rate) * 1.5));
    }
  }
}

TEST_CASE("encoder input: a stream of nothing but junk ends with an error, not a hang") {
  const be::StreamFormat formats[] = {be::StreamFormat::Mp3, be::StreamFormat::AacAdts, be::StreamFormat::OggFlac};
  for (auto fmt : formats) {
    CAPTURE(be::stream_format_name(fmt));
    std::string err;
    auto dec = be::make_stream_decoder(fmt, &err);
    if (!dec) continue;  // codec library missing
    const std::vector<uint8_t> junk(4096, 0x55);
    std::vector<float> out;
    bool failed = false;
    for (int i = 0; i < 1024 && !failed; ++i) {
      failed = !dec->feed(junk, out, &err);  // up to 4 MiB
      while (!failed && dec->pending()) failed = !dec->feed({}, out, &err);
    }
    CHECK(failed);
    CHECK_FALSE(err.empty());
    CHECK(out.empty());
  }
}

namespace {

std::vector<uint8_t> mp3_frame_head(size_t pad_to = 0) {
  // MPEG-1 Layer III, 128 kb/s, 44.1 kHz, no padding: 417 bytes
  std::vector<uint8_t> f(pad_to ? pad_to : 417, 0);
  f[0] = 0xFF, f[1] = 0xFB, f[2] = 0x90, f[3] = 0x00;
  return f;
}

std::vector<uint8_t> adts_frame_head(size_t length = 200) {
  // MPEG-4 AAC-LC, 44.1 kHz, stereo, no CRC
  std::vector<uint8_t> f(length, 0);
  f[0] = 0xFF, f[1] = 0xF1, f[2] = 0x50, f[3] = uint8_t(0x80 | (length >> 11));
  f[4] = uint8_t((length >> 3) & 0xFF);
  f[5] = uint8_t(((length & 7) << 5) | 0x1F);
  f[6] = 0xFC;
  return f;
}

std::vector<uint8_t> ogg_page_with(const std::string& first_packet) {
  std::vector<uint8_t> p = {'O', 'g', 'g', 'S', 0, 0x02};
  p.insert(p.end(), 8, 0);   // granule position
  p.insert(p.end(), {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});  // serial, sequence, crc
  p.push_back(1);            // one segment
  p.push_back(uint8_t(first_packet.size()));
  p.insert(p.end(), first_packet.begin(), first_packet.end());
  return p;
}

std::vector<uint8_t> concat(std::initializer_list<std::vector<uint8_t>> parts) {
  std::vector<uint8_t> r;
  for (const auto& p : parts) r.insert(r.end(), p.begin(), p.end());
  return r;
}

using SF = be::StreamFormat;

}  // namespace

TEST_CASE("encoder input: format detection from the Content-Type header alone") {
  CHECK(be::detect_stream_format("audio/mpeg", {}) == SF::Mp3);
  CHECK(be::detect_stream_format("Audio/MPEG; charset=utf-8", {}) == SF::Mp3);
  CHECK(be::detect_stream_format("  audio/mp3 ", {}) == SF::Mp3);
  CHECK(be::detect_stream_format("audio/aac", {}) == SF::AacAdts);
  CHECK(be::detect_stream_format("audio/aacp", {}) == SF::AacAdts);
  CHECK(be::detect_stream_format("audio/x-aac", {}) == SF::AacAdts);
  // Ogg needs the first bytes to tell FLAC from the rest
  CHECK(be::detect_stream_format("audio/ogg", {}) == SF::Unknown);
  CHECK(be::detect_stream_format("application/ogg", {}) == SF::Unknown);
  CHECK(be::detect_stream_format("text/html", {}) == SF::Unknown);
  CHECK(be::detect_stream_format("", {}) == SF::Unknown);
}

TEST_CASE("encoder input: format detection from the first bytes") {
  const auto mp3 = concat({mp3_frame_head(), mp3_frame_head()});
  const auto adts = concat({adts_frame_head(), adts_frame_head()});
  // the bytes win over a wrong or missing Content-Type
  CHECK(be::detect_stream_format("", mp3) == SF::Mp3);
  CHECK(be::detect_stream_format("application/octet-stream", mp3) == SF::Mp3);
  CHECK(be::detect_stream_format("audio/aacp", mp3) == SF::Mp3);
  CHECK(be::detect_stream_format("", adts) == SF::AacAdts);
  CHECK(be::detect_stream_format("audio/mpeg", adts) == SF::AacAdts);
  // a stream that starts inside a frame: the next header is found
  std::vector<uint8_t> offset(100, 0x12);
  offset.insert(offset.end(), mp3.begin(), mp3.end());
  CHECK(be::detect_stream_format("audio/mpeg", offset) == SF::Mp3);
  // an ID3v2 tag in front of the first frame (10 bytes + 20 of tag data)
  std::vector<uint8_t> id3 = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
  id3.insert(id3.end(), 20, 0);
  CHECK(be::detect_stream_format("audio/mpeg", concat({id3, mp3})) == SF::Mp3);
  CHECK(be::detect_stream_format("audio/aac", concat({id3, adts})) == SF::AacAdts);
  // an ID3 tag longer than the head: the Content-Type decides
  std::vector<uint8_t> big_id3 = {'I', 'D', '3', 4, 0, 0, 0, 0x7F, 0x7F, 0x7F};
  big_id3.insert(big_id3.end(), 100, 0);
  CHECK(be::detect_stream_format("audio/aacp", big_id3) == SF::AacAdts);
  // junk
  CHECK(be::detect_stream_format("audio/mpeg", std::vector<uint8_t>(512, 0x55)) == SF::Mp3);  // type only
  CHECK(be::detect_stream_format("", std::vector<uint8_t>(512, 0x55)) == SF::Unknown);
}

TEST_CASE("encoder input: format detection of Ogg streams") {
  const std::string flac_packet = std::string("\x7F") + "FLAC" + std::string("\x01\x00\x00\x02", 4) + "fLaC" +
                                  std::string(38, '\0');
  const auto flac = ogg_page_with(flac_packet);
  const auto vorbis = ogg_page_with(std::string("\x01") + "vorbis" + std::string(23, '\0'));
  const auto opus = ogg_page_with("OpusHead" + std::string(11, '\0'));
  CHECK(be::detect_stream_format("audio/ogg", flac) == SF::OggFlac);
  CHECK(be::detect_stream_format("application/ogg", flac) == SF::OggFlac);
  CHECK(be::detect_stream_format("", flac) == SF::OggFlac);
  CHECK(be::detect_stream_format("audio/ogg", vorbis) == SF::OggOther);
  CHECK(be::detect_stream_format("application/ogg", opus) == SF::OggOther);
  CHECK(be::detect_stream_format("audio/mpeg", vorbis) == SF::OggOther);
  // a real stream from the project's FLAC encoder
  const auto bytes = encode_stream(be::Codec::Flac, 0, 48000, 0.5);
  CHECK(be::detect_stream_format("audio/ogg", std::span<const uint8_t>(bytes.data(), 4096)) == SF::OggFlac);
}

TEST_CASE("encoder input: format detection on real encoder output") {
  struct Item {
    be::Codec codec;
    uint32_t kbps, rate;
    SF fmt;
  };
  const Item items[] = {{be::Codec::Mp3, 128, 44100, SF::Mp3},
                        {be::Codec::AacLc, 128, 48000, SF::AacAdts},
                        {be::Codec::HeAac, 64, 44100, SF::AacAdts},
                        {be::Codec::HeAacV2, 32, 44100, SF::AacAdts}};
  for (const auto& it : items) {
    if (!be::codec_available(it.codec)) continue;
    const auto bytes = encode_stream(it.codec, it.kbps, it.rate, 2.0);
    REQUIRE(bytes.size() > 4096);
    const std::span<const uint8_t> head(bytes.data(), 4096);
    CHECK(be::detect_stream_format("", head) == it.fmt);
    CHECK(be::detect_stream_format(be::codec_content_type(it.codec), head) == it.fmt);
  }
}

TEST_CASE("encoder input: format names and unsupported decoders") {
  CHECK(be::stream_format_name(SF::Mp3) == "MP3");
  CHECK(be::stream_format_name(SF::AacAdts) == "AAC");
  CHECK(be::stream_format_name(SF::OggFlac) == "FLAC");
  CHECK(be::stream_format_name(SF::OggOther) == "Ogg (nieobsługiwany kodek)");
  std::string err;
  CHECK_FALSE(be::make_stream_decoder(SF::OggOther, &err));
  CHECK_FALSE(err.empty());
  err.clear();
  CHECK_FALSE(be::make_stream_decoder(SF::Unknown, &err));
  CHECK_FALSE(err.empty());
}

namespace {

uint8_t crc8(const std::vector<uint8_t>& d) {
  uint8_t c = 0;
  for (uint8_t b : d) {
    c ^= b;
    for (int i = 0; i < 8; ++i) c = uint8_t((c & 0x80) ? (c << 1) ^ 0x07 : c << 1);
  }
  return c;
}

uint16_t crc16(const std::vector<uint8_t>& d) {
  uint16_t c = 0;
  for (uint8_t b : d) {
    c = uint16_t(c ^ (b << 8));
    for (int i = 0; i < 8; ++i) c = uint16_t((c & 0x8000) ? (c << 1) ^ 0x8005 : c << 1);
  }
  return c;
}

// One FLAC frame of 65535 stereo samples of digital silence, 16 bytes (two constant subframes).
std::vector<uint8_t> tiny_flac_frame(uint32_t number) {
  std::vector<uint8_t> f = {0xFF, 0xF8, 0x7A, 0x18};  // fixed block size, 16-bit block size field, 48 kHz, 2 ch, 16 bit
  if (number < 0x80) {
    f.push_back(uint8_t(number));
  } else if (number < 0x800) {
    f.push_back(uint8_t(0xC0 | (number >> 6)));
    f.push_back(uint8_t(0x80 | (number & 0x3F)));
  } else {
    f.push_back(uint8_t(0xE0 | (number >> 12)));
    f.push_back(uint8_t(0x80 | ((number >> 6) & 0x3F)));
    f.push_back(uint8_t(0x80 | (number & 0x3F)));
  }
  f.push_back(0xFF);  // block size - 1 = 65534
  f.push_back(0xFE);
  f.push_back(crc8(f));
  f.insert(f.end(), {0x00, 0x00, 0x00, 0x00, 0x00, 0x00});  // subframe header + 16-bit value, twice
  const uint16_t c = crc16(f);
  f.push_back(uint8_t(c >> 8));
  f.push_back(uint8_t(c & 0xFF));
  return f;
}

// An Ogg FLAC stream (48 kHz stereo, block size 65535) of `frames` tiny frames, in whole pages.
std::vector<uint8_t> hostile_flac_stream(uint32_t frames, uint16_t max_blocksize = 0xFFFF) {
  std::vector<uint8_t> header = {0x7F, 'F', 'L', 'A', 'C', 1, 0, 0, 0, 'f', 'L', 'a', 'C', 0x80, 0, 0, 34};
  header.insert(header.end(), {uint8_t(max_blocksize >> 8), uint8_t(max_blocksize & 0xFF)});  // min block size
  header.insert(header.end(), {uint8_t(max_blocksize >> 8), uint8_t(max_blocksize & 0xFF)});  // max block size
  header.insert(header.end(), {0, 0, 0, 0, 0, 0});                                            // frame sizes unknown
  const uint64_t packed = uint64_t(48000) << 44 | uint64_t(1) << 41 | uint64_t(15) << 36;     // rate, channels-1, bits-1
  for (int i = 7; i >= 0; --i) header.push_back(uint8_t(packed >> (8 * i)));
  header.insert(header.end(), 16, 0);  // MD5

  ogg_stream_state os;
  ogg_stream_init(&os, 4242);
  std::vector<uint8_t> out;
  auto take_pages = [&](bool flush) {
    ogg_page og;
    while ((flush ? ogg_stream_flush(&os, &og) : ogg_stream_pageout(&os, &og)) > 0) {
      out.insert(out.end(), og.header, og.header + og.header_len);
      out.insert(out.end(), og.body, og.body + og.body_len);
    }
  };
  auto put = [&](std::vector<uint8_t>& data, bool bos, long long packetno) {
    ogg_packet op{};
    op.packet = data.data();
    op.bytes = long(data.size());
    op.b_o_s = bos;
    op.granulepos = 0;
    op.packetno = packetno;
    ogg_stream_packetin(&os, &op);
  };
  put(header, true, 0);
  take_pages(true);
  for (uint32_t i = 0; i < frames; ++i) {
    auto frame = tiny_flac_frame(i);
    put(frame, false, i + 1);
    take_pages(false);
  }
  take_pages(true);
  ogg_stream_clear(&os);
  return out;
}

// Feeds `bytes` in `piece`-sized steps and drains each step through pending(); returns the
// per-call maxima and totals.
struct Drained {
  size_t total_frames = 0, max_frames_per_call = 0, calls = 0;
  bool saw_pending = false, ok = true, pending_at_end = false;
  std::string error;
};
Drained drain(be::StreamDecoder& dec, const std::vector<uint8_t>& bytes, size_t piece) {
  Drained r;
  std::vector<float> out;
  auto take = [&] {
    r.max_frames_per_call = std::max(r.max_frames_per_call, out.size() / 2);
    r.total_frames += out.size() / 2;
    ++r.calls;
    out.clear();  // memory stays bounded by one call's output
  };
  for (size_t pos = 0; pos < bytes.size() && r.ok; pos += piece) {
    const size_t n = std::min(piece, bytes.size() - pos);
    r.ok = dec.feed(std::span<const uint8_t>(bytes.data() + pos, n), out, &r.error);
    take();
    while (r.ok && dec.pending()) {
      r.saw_pending = true;
      r.ok = dec.feed({}, out, &r.error);
      take();
    }
  }
  r.pending_at_end = dec.pending();
  return r;
}

}  // namespace

TEST_CASE("encoder input: hostile FLAC (tiny frames of 65535 samples) is decoded under the per-call cap") {
  const uint32_t kFrames = 150;
  const auto bytes = hostile_flac_stream(kFrames);
  REQUIRE(bytes.size() < 4000 + kFrames * 20);  // a few KB hold ~10 million samples
  std::string err;
  for (size_t piece : {size_t(4096), size_t(333)}) {
    CAPTURE(piece);
    auto dec = be::make_stream_decoder(be::StreamFormat::OggFlac, &err);
    REQUIRE(dec);
    const Drained d = drain(*dec, bytes, piece);
    REQUIRE_MESSAGE(d.ok, d.error);
    CHECK(d.saw_pending);
    CHECK_FALSE(d.pending_at_end);
    CHECK(d.max_frames_per_call <= be::detail::kMaxFeedFrames);
    CHECK(d.total_frames == size_t(kFrames) * 65535);
    CHECK(dec->info().sample_rate == 48000);
  }
}

TEST_CASE("encoder input: FLAC frames that do not fit STREAMINFO are dropped") {
  // STREAMINFO promises blocks of at most 4608 samples: every 65535-sample frame is hostile
  const auto bytes = hostile_flac_stream(20, 4608);
  std::string err;
  auto dec = be::make_stream_decoder(be::StreamFormat::OggFlac, &err);
  REQUIRE(dec);
  const Drained d = drain(*dec, bytes, 4096);
  CHECK(d.ok);
  CHECK(d.total_frames == 0);
}

TEST_CASE("encoder input: ADTS silence (many samples per byte) is decoded under the per-call cap") {
  SKIP_UNLESS_AVAILABLE(be::Codec::HeAacV2);
  // fdk-aac decodes nothing from frames without elements, so the densest input is the smallest
  // legitimate stream: HE-AACv2 32 kb/s silence, ~85 bytes for 2048 stereo samples. 60 s.
  const auto bytes = encode_stream(be::Codec::HeAacV2, 32, 44100, 60.0, 0.0);
  std::string err;
  size_t reference = 0;
  for (size_t piece : {size_t(60000), size_t(7000)}) {
    CAPTURE(piece);
    auto dec = be::make_stream_decoder(be::StreamFormat::AacAdts, &err);
    REQUIRE_MESSAGE(dec, err);
    const Drained d = drain(*dec, bytes, piece);
    REQUIRE_MESSAGE(d.ok, d.error);
    CHECK(d.max_frames_per_call <= be::detail::kMaxFeedFrames);
    CHECK_FALSE(d.pending_at_end);
    CHECK(d.saw_pending);  // 60000 bytes decode to ~1.4 million samples
    CHECK(d.total_frames >= size_t(44100 * 58.0));
    if (piece == 60000) reference = d.total_frames;
    else CHECK(d.total_frames == reference);
  }
}

TEST_CASE("encoder input: a decoder that is never drained fails instead of growing") {
  const be::StreamFormat formats[] = {be::StreamFormat::Mp3, be::StreamFormat::AacAdts, be::StreamFormat::OggFlac};
  for (auto fmt : formats) {
    CAPTURE(be::stream_format_name(fmt));
    std::string err;
    auto dec = be::make_stream_decoder(fmt, &err);
    if (!dec) continue;
    const std::vector<uint8_t> big(1024 * 1024 + 1, 0x55);
    std::vector<float> out;
    CHECK_FALSE(dec->feed(big, out, &err));
    CHECK_FALSE(err.empty());
    CHECK_FALSE(dec->pending());
  }
  // the queue of a decoder with a backlog counts too: hostile FLAC pages without draining
  const auto bytes = hostile_flac_stream(150);
  std::string err;
  auto dec = be::make_stream_decoder(be::StreamFormat::OggFlac, &err);
  REQUIRE(dec);
  std::vector<float> out;
  for (int round = 0; round < 400; ++round) {
    out.clear();
    if (!dec->feed(std::span<const uint8_t>(bytes.data(), std::min<size_t>(bytes.size(), 4096)), out, &err)) break;
    CHECK(out.size() <= be::detail::kMaxFeedFrames * 2);
  }
  CHECK_FALSE(err.empty());  // 400 x 4 KiB queued without a drain: over 1 MiB
}

TEST_CASE("encoder input: an ID3 tag split into tiny pieces is skipped as a whole") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  // the tag body looks like MP3 frames: skipping it byte by byte would decode them
  std::vector<uint8_t> tag = {'I', 'D', '3', 4, 0, 0, 0, 0, 0x0D, 0x22};  // 2 * 417 = 834 bytes of body
  for (int i = 0; i < 2; ++i) {
    auto f = mp3_frame_head();
    tag.insert(tag.end(), f.begin(), f.end());
  }
  const auto stream = encode_stream(be::Codec::Mp3, 128, 44100, 1.0);
  const auto bytes = concat({tag, stream});
  const Decoded one = decode_in_pieces(be::StreamFormat::Mp3, bytes, 100000);
  const Decoded tiny = decode_in_pieces(be::StreamFormat::Mp3, bytes, 1);
  REQUIRE(one.ok);
  REQUIRE(tiny.ok);
  CHECK(!one.pcm.empty());
  CHECK(tiny.pcm.size() == one.pcm.size());
}

TEST_CASE("encoder input: a library without decoder functions still encodes, its decoder is unavailable") {
  const std::string mp3_dir = std::string(BAM_MP3LAME_PATH).substr(0, std::string(BAM_MP3LAME_PATH).find_last_of("/\\"));
  const std::string fdk_dir = std::string(BAM_FDKAAC_PATH).substr(0, std::string(BAM_FDKAAC_PATH).find_last_of("/\\"));
  std::string err;
  if (auto lame = be::detail::load_lame_without_decoder({mp3_dir})) {
    CHECK_FALSE(be::detail::make_lame_decoder(lame, &err));
    CHECK(err.find("nie zawiera dekodera") != std::string::npos);
    auto enc = be::detail::make_lame_encoder(lame);
    REQUIRE(enc);
    REQUIRE(enc->open({be::Codec::Mp3, 128, 44100, 2}, &err));
    const auto pcm = sine_stereo(44100, 0.5);
    std::vector<uint8_t> out;
    enc->encode(pcm.data(), pcm.size() / 2, out);
    enc->flush(out);
    CHECK(out.size() > 1000);
  } else {
    MESSAGE("libmp3lame missing, MP3 part skipped");
  }
  if (auto fdk = be::detail::load_fdk_without_decoder({fdk_dir})) {
    err.clear();
    CHECK_FALSE(be::detail::make_fdk_decoder(fdk, &err));
    CHECK(err.find("nie zawiera dekodera") != std::string::npos);
    auto enc = be::detail::make_fdk_encoder(be::Codec::AacLc, fdk);
    REQUIRE(enc);
    REQUIRE(enc->open({be::Codec::AacLc, 128, 48000, 2}, &err));
    const auto pcm = sine_stereo(48000, 0.5);
    std::vector<uint8_t> out;
    enc->encode(pcm.data(), pcm.size() / 2, out);
    enc->flush(out);
    CHECK(out.size() > 500);
  } else {
    MESSAGE("libfdk-aac missing, AAC part skipped");
  }
}

// ---- clock-matching buffer (simulated time, no threads, no sleeping) ----

namespace {

// A source clock that runs `drift_ppm` fast against the station clock, delivering a continuous
// 1 kHz sine at `rate` Hz every 10 ms; the station side pulls 480 frames every 10 ms.
struct BufferSim {
  be::IcecastInputBuffer buf;
  uint32_t rate;
  double drift_ppm;
  double amplitude = 0.5;
  double phase = 0, acc = 0, t = 0;
  float last_l = 0;
  bool have_last = false;
  double max_step = 0;
  uint64_t pulls_true = 0;
  double min_fill_ms = 1e9, max_fill_ms = 0;  // from `watch_from` s on
  double watch_from = 0;
  double ppm_sum = 0;
  uint64_t ppm_n = 0;
  double ppm_from = 1e18;

  BufferSim(uint32_t r, double ppm) : rate(r), drift_ppm(ppm) {}

  void push_seconds(double seconds) { push_frames(size_t(double(rate) * seconds)); }
  void push_frames(size_t n) {
    std::vector<float> v(n * 2);
    const double w = 2 * kPi * 1000.0 / double(rate);
    for (size_t i = 0; i < n; ++i) {
      v[2 * i] = v[2 * i + 1] = float(amplitude * std::sin(phase));
      phase += w;
      if (phase > 2 * kPi) phase -= 2 * kPi;
    }
    buf.push(v.data(), n, rate);
  }
  void change_rate(uint32_t r) { rate = r; }  // the next push comes at the new rate
  // one 10 ms step: the source delivers, the station pulls
  bool step(bool push = true, bool pull = true) {
    if (push) {
      acc += double(rate) * (1.0 + drift_ppm * 1e-6) * 0.01;
      const size_t n = size_t(acc);
      acc -= double(n);
      push_frames(n);
    }
    bool got = false;
    if (pull) {
      std::vector<float> out(480 * 2);
      got = buf.pull(out.data(), 480, 0.01);
      t += 0.01;
      if (got) {
        ++pulls_true;
        for (size_t i = 0; i < 480; ++i) {
          if (have_last) max_step = std::max(max_step, std::fabs(double(out[2 * i]) - double(last_l)));
          last_l = out[2 * i];
          have_last = true;
        }
      } else {
        have_last = false;
      }
      const auto st = buf.stats();
      if (t >= watch_from) {
        min_fill_ms = std::min(min_fill_ms, st.fill_ms);
        max_fill_ms = std::max(max_fill_ms, st.fill_ms);
      }
      if (t >= ppm_from) {
        ppm_sum += st.ratio_ppm;
        ++ppm_n;
      }
    }
    return got;
  }
  double ppm_mean() const { return ppm_n ? ppm_sum / double(ppm_n) : 0; }
};

void run_drift_case(uint32_t rate, double drift_ppm) {
  BufferSim sim(rate, drift_ppm);
  sim.watch_from = 150;
  sim.ppm_from = 1100;
  sim.push_seconds(1.0);  // the cushion the playout starts from
  for (int i = 0; i < 120000; ++i) sim.step();  // 1200 s: the loop settles in minutes
  const auto st = sim.buf.stats();
  CHECK(st.playing);
  CHECK(st.underruns == 0);
  CHECK(st.overflows == 0);
  CHECK(sim.min_fill_ms > 900.0);
  CHECK(sim.max_fill_ms < 1100.0);
  CHECK(std::fabs(sim.ppm_mean() - drift_ppm) < 30.0);  // the measured clock offset, sign included
  CHECK(std::fabs(st.ratio_ppm) <= 500.0);
  // a 1 kHz sine of 0.5 moves at most 0.0654 per output frame; the correction adds nothing audible
  CHECK(sim.max_step < 0.075);
  CHECK(sim.pulls_true > 119900);
}


// The source delivers in blocks (a server sends 250-500 ms at a time): `block_s` seconds, or random
// 250-750 ms (average 500) when `jitter` is set. The audio is produced continuously by a clock
// `drift_ppm` fast; a block is pushed whole when its time has come.
void run_chunked_case(double drift_ppm, bool jitter, double preroll_s = 1.25, int steps = 60000, double settled_from = 400) {
  BufferSim sim(48000, drift_ppm);
  sim.push_seconds(preroll_s);  // the first block; 1.25 s makes the start fill the middle of the swing
  uint32_t lcg = 12345;
  auto next_block_s = [&] {
    if (!jitter) return 0.5;
    lcg = lcg * 1664525u + 1013904223u;
    return 0.25 + 0.5 * double(lcg >> 8) / double(1u << 24);
  };
  double src_acc = 0, src_t = 0, boundary = next_block_s();
  double prev_ppm = 0, max_delta = 0, max_err = 0, min_fill = 1e9, max_fill = 0;
  double last_t = 0;
  for (int i = 0; i < steps; ++i) {
    src_acc += 48000.0 * (1.0 + drift_ppm * 1e-6) * 0.01;
    src_t += 0.01;
    if (src_t >= boundary) {
      const size_t n = size_t(src_acc);
      src_acc -= double(n);
      sim.push_frames(n);
      src_t = 0;
      boundary = next_block_s();
    }
    sim.step(false, true);
    const auto st = sim.buf.stats();
    if (i > 0) max_delta = std::max(max_delta, std::fabs(st.ratio_ppm - prev_ppm));
    prev_ppm = st.ratio_ppm;
    if (sim.t > settled_from) {
      max_err = std::max(max_err, std::fabs(st.ratio_ppm - drift_ppm));
      min_fill = std::min(min_fill, st.fill_ms);
      max_fill = std::max(max_fill, st.fill_ms);
    }
    last_t = sim.t;
  }
  REQUIRE(last_t > double(steps) * 0.01 - 1);
  const auto st = sim.buf.stats();
  CHECK(st.underruns == 0);
  CHECK(st.overflows == 0);
  CHECK(max_err < 100.0);   // the ratio follows the true drift ...
  CHECK(max_delta < 5.0);   // ... and moves by less than 5 ppm from one 10 ms pull to the next
  CHECK(min_fill > 1000.0 - 750.0);
  CHECK(max_fill < 1000.0 + 750.0);
  CHECK(sim.max_step < 0.075);
  CHECK(sim.pulls_true > uint64_t(steps) - 100);
}

}  // namespace

TEST_CASE("encoder input: buffer follows a source clock 200 ppm fast (48 kHz, 1200 s simulated)") { run_drift_case(48000, 200); }

TEST_CASE("encoder input: buffer follows a source clock 200 ppm slow (48 kHz, 1200 s simulated)") { run_drift_case(48000, -200); }

TEST_CASE("encoder input: buffer follows a 44.1 kHz source with 100 ppm drift (1200 s simulated)") { run_drift_case(44100, 100); }

TEST_CASE("encoder input: buffer follows +200 ppm with a server that delivers 500 ms blocks (1000 s simulated)") { run_chunked_case(200, false, 1.25, 100000, 700); }

TEST_CASE("encoder input: buffer follows -200 ppm with a server that delivers 500 ms blocks (1000 s simulated)") { run_chunked_case(-200, false, 1.25, 100000, 700); }

TEST_CASE("encoder input: buffer follows +200 ppm with blocks of 250-750 ms (1500 s simulated)") { run_chunked_case(200, true, 1.25, 150000, 1000); }

TEST_CASE("encoder input: buffer follows -200 ppm with blocks of 250-750 ms (1500 s simulated)") { run_chunked_case(-200, true, 1.25, 150000, 1000); }

TEST_CASE("encoder input: buffer starting half a block below its mean fill still converges (1500 s simulated)") {
  // 1.15 s queued when playing starts: the swing of 500 ms blocks then sits 0.1 s too low; the
  // controller needs minutes to move it (500 ppm is 24 frames per second at most), safely.
  run_chunked_case(200, false, 1.15, 150000, 1300);
}

TEST_CASE("encoder input: buffer limits the rate correction to 500 ppm") {
  BufferSim sim(48000, 20000);  // 2 %: the source is far further off than the controller may follow
  sim.push_seconds(1.1);
  double max_ppm = 0;
  for (int i = 0; i < 30000 && sim.buf.stats().overflows == 0; ++i) {
    sim.step();
    max_ppm = std::max(max_ppm, std::fabs(sim.buf.stats().ratio_ppm));
  }
  CHECK(max_ppm <= 500.0 + 1e-6);
  CHECK(max_ppm > 400.0);
  CHECK(sim.buf.stats().overflows >= 1);  // and the surplus is dropped instead of piling up
}

TEST_CASE("encoder input: buffer stays silent until it holds 1 s, then plays with a fade in") {
  BufferSim sim(48000, 0);
  std::vector<float> out(480 * 2, 1.0f);
  CHECK_FALSE(sim.buf.pull(out.data(), 480, 0.01));  // empty
  for (float v : out) CHECK(v == 0.0f);
  sim.push_seconds(0.9);
  CHECK_FALSE(sim.buf.pull(out.data(), 480, 0.01));  // not enough yet
  CHECK_FALSE(sim.buf.stats().playing);
  sim.push_seconds(0.2);
  CHECK(sim.buf.pull(out.data(), 480, 0.01));
  CHECK(sim.buf.stats().playing);
  CHECK(std::fabs(out[0]) < 0.01f);  // starts from silence
  float peak_first_5ms = 0;
  for (size_t i = 0; i < 240; ++i) peak_first_5ms = std::max(peak_first_5ms, std::fabs(out[2 * i]));
  CHECK(peak_first_5ms < 0.5f);  // not at full level during the ramp
}

TEST_CASE("encoder input: buffer starved: pull returns false, resumes only after refilling 1 s") {
  BufferSim sim(48000, 0);
  sim.push_seconds(1.2);
  std::vector<float> out(480 * 2);
  REQUIRE(sim.buf.pull(out.data(), 480, 0.01));
  sim.have_last = false;
  // drain what is left (about 1.19 s), no more input
  int guard = 0;
  bool got = true;
  while (got && guard++ < 200) got = sim.buf.pull(out.data(), 480, 0.01);
  CHECK_FALSE(got);
  CHECK(sim.buf.stats().underruns == 1);
  CHECK_FALSE(sim.buf.stats().playing);
  for (size_t i = 480 * 2 - 20; i < 480 * 2; ++i) CHECK(out[i] == 0.0f);  // the last pull ends in silence
  // 0.9 s: still silent; only past 1 s does it play again
  sim.push_seconds(0.9);
  CHECK_FALSE(sim.buf.pull(out.data(), 480, 0.01));
  sim.push_seconds(0.2);
  CHECK(sim.buf.pull(out.data(), 480, 0.01));
  CHECK(sim.buf.stats().playing);
  CHECK(sim.buf.stats().underruns == 1);
}

TEST_CASE("encoder input: buffer dropping out mid-pull fades the rest out (no click)") {
  BufferSim sim(48000, 0);
  sim.push_seconds(1.1);
  std::vector<float> out(480 * 2);
  REQUIRE(sim.buf.pull(out.data(), 480, 0.01));
  // leave 100 frames: the next 480-frame pull runs dry
  const size_t left = size_t(sim.buf.stats().fill_ms * 48.0 + 0.5);
  std::vector<float> big((left - 100) * 2);
  REQUIRE(sim.buf.pull(big.data(), big.size() / 2, 0.01));
  CHECK_FALSE(sim.buf.pull(out.data(), 480, 0.01));
  CHECK(std::fabs(out[2 * 99]) < 0.01f);  // the last audio frame is faded to ~0
  for (size_t i = 100; i < 480; ++i) CHECK(out[2 * i] == 0.0f);
}

TEST_CASE("encoder input: buffer overflow above 3 s is counted and trimmed to 1 s without a step") {
  BufferSim sim(48000, 0);
  sim.push_seconds(1.1);
  REQUIRE(sim.step(false, true));  // playing
  sim.push_seconds(2.4);           // 3.5 s queued
  const auto st = sim.buf.stats();
  CHECK(st.overflows == 1);
  CHECK(st.fill_ms == doctest::Approx(1000.0).epsilon(0.01));
  CHECK(st.underruns == 0);
  // playing on across the splice: nothing steps
  for (int i = 0; i < 90; ++i) sim.step(false, true);
  CHECK(sim.max_step < 0.075);
  CHECK(sim.buf.stats().overflows == 1);
  // not playing yet: a long burst is trimmed to the target as well
  BufferSim burst(48000, 0);
  burst.push_seconds(4.0);
  CHECK(burst.buf.stats().overflows == 1);
  CHECK(burst.buf.stats().fill_ms == doctest::Approx(1000.0).epsilon(0.01));
}

TEST_CASE("encoder input: buffer output stays continuous across sample rate changes") {
  BufferSim sim(44100, 0);
  sim.push_seconds(1.0);
  for (int i = 0; i < 500; ++i) sim.step();
  for (uint32_t r : {48000u, 32000u, 96000u, 8000u, 44100u}) {
    sim.change_rate(r);
    for (int i = 0; i < 700; ++i) sim.step();
  }
  CHECK(sim.buf.stats().underruns == 0);
  CHECK(sim.buf.stats().overflows == 0);
  CHECK(sim.pulls_true >= 3990);
  // at 8 kHz the sine is resampled from 8 samples per period: still a smooth 1 kHz tone
  CHECK(sim.max_step < 0.12);
}

TEST_CASE("encoder input: buffer reset empties it, then plays again after refilling") {
  BufferSim sim(48000, 0);
  sim.push_seconds(1.5);
  REQUIRE(sim.step(false, true));
  sim.buf.reset();
  CHECK(sim.buf.stats().fill_ms == 0.0);
  CHECK_FALSE(sim.buf.stats().playing);
  std::vector<float> out(480 * 2);
  CHECK_FALSE(sim.buf.pull(out.data(), 480, 0.01));
  sim.push_seconds(1.1);
  CHECK(sim.buf.pull(out.data(), 480, 0.01));
  CHECK(sim.buf.stats().underruns == 0);  // a reset is not a run-dry
}

TEST_CASE("encoder input: buffer starts playing from the target, audio above it is dropped (not an overflow)") {
  BufferSim sim(48000, 0);
  sim.push_seconds(2.0);  // a burst before the first pull
  REQUIRE(sim.buf.stats().fill_ms > 1900.0);
  REQUIRE(sim.step(false, true));
  const auto st = sim.buf.stats();
  CHECK(st.fill_ms == doctest::Approx(1000.0 - 10.0).epsilon(0.01));
  CHECK(st.overflows == 0);
  CHECK(st.underruns == 0);
  for (int i = 0; i < 50; ++i) CHECK(sim.step(false, true));
  CHECK(sim.max_step < 0.075);
}

// ---- Icecast input thread against a fake server on 127.0.0.1 ----

namespace {

using InClock = std::chrono::steady_clock;

int64_t in_ms_since(InClock::time_point t) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(InClock::now() - t).count();
}

bool in_wait(const std::function<bool()>& pred, int timeout_ms = 15000) {
  const auto deadline = InClock::now() + std::chrono::milliseconds(timeout_ms);
  while (InClock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

// Back to the default reconnect schedule and read timeout when a test ends, also on a failed REQUIRE.
struct InputHooks {
  InputHooks(std::vector<int> schedule, int read_timeout_ms = 0) {
    be::testing::set_icecast_input_retry_schedule_ms(std::move(schedule));
    be::testing::set_icecast_input_read_timeout_ms(read_timeout_ms);
  }
  ~InputHooks() {
    be::testing::set_icecast_input_retry_schedule_ms({});
    be::testing::set_icecast_input_read_timeout_ms(0);
  }
};

// A fake Icecast server: accepts connections one after another and runs `handler(stream, index,
// request_text)` for each (index counts from 0). The handler returns when it is done with the
// connection; it must give up when stop is set. The destructor stops and joins the thread.
class FakeServer {
 public:
  using Handler = std::function<void(bp::TcpStream&, int, const std::string&, const std::atomic<bool>&)>;
  explicit FakeServer(Handler h) : handler_(std::move(h)) {
    std::string err;
    auto l = bp::TcpListener::listen("127.0.0.1", 0, &err);
    REQUIRE_MESSAGE(l, err);
    listener_ = std::move(*l);
    thread_ = std::thread([this] { run(); });
  }
  ~FakeServer() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
  }
  uint16_t port() const { return listener_.port(); }
  std::string url(const std::string& path = "/live.mp3") const { return "http://127.0.0.1:" + std::to_string(port()) + path; }
  int connections() const { return connections_.load(); }
  std::vector<std::string> requests() const {
    std::lock_guard lk(m_);
    return requests_;
  }
  std::atomic<bool>& stop_flag() { return stop_; }

 private:
  void run() {
    while (!stop_) {
      auto s = listener_.accept(50);
      if (!s) continue;
      std::string req;
      std::vector<uint8_t> buf(2048);
      const auto deadline = InClock::now() + std::chrono::seconds(3);
      while (req.find("\r\n\r\n") == std::string::npos && InClock::now() < deadline && !stop_) {
        const int n = s->recv_some(buf, 50);
        if (n < 0) break;
        req.append(reinterpret_cast<const char*>(buf.data()), size_t(n));
      }
      const int index = connections_.fetch_add(1);
      {
        std::lock_guard lk(m_);
        requests_.push_back(req);
      }
      handler_(*s, index, req, stop_);
    }
  }

  Handler handler_;
  bp::TcpListener listener_;
  std::atomic<bool> stop_{false};
  std::atomic<int> connections_{0};
  mutable std::mutex m_;
  std::vector<std::string> requests_;
  std::thread thread_;
};

bool send_text(bp::TcpStream& s, const std::string& text) {
  return s.send_all({reinterpret_cast<const uint8_t*>(text.data()), text.size()}, 5000);
}

bool send_bytes(bp::TcpStream& s, const std::vector<uint8_t>& b, size_t piece = 1400) {
  for (size_t pos = 0; pos < b.size(); pos += piece) {
    if (!s.send_all({b.data() + pos, std::min(piece, b.size() - pos)}, 5000)) return false;
  }
  return true;
}

// Keeps the connection open (sending nothing) until the client hangs up or the test ends.
void hold_open(bp::TcpStream& s, const std::atomic<bool>& stop, int max_ms = 20000) {
  const auto deadline = InClock::now() + std::chrono::milliseconds(max_ms);
  std::vector<uint8_t> buf(256);
  while (!stop && InClock::now() < deadline) {
    if (s.recv_some(buf, 20) < 0) return;
  }
}

// `audio` with a metadata block (text, padded to 16 bytes, length byte first) after every
// `metaint` bytes; every third block is empty (a single 0 byte).
std::vector<uint8_t> with_icy_metadata(const std::vector<uint8_t>& audio, size_t metaint, const std::string& title) {
  std::vector<uint8_t> out;
  int block = 0;
  for (size_t pos = 0; pos < audio.size(); pos += metaint, ++block) {
    const size_t n = std::min(metaint, audio.size() - pos);
    out.insert(out.end(), audio.begin() + long(pos), audio.begin() + long(pos + n));
    if (n < metaint) break;
    if (block % 3 == 2) {
      out.push_back(0);
      continue;
    }
    std::string text = "StreamTitle='" + title + std::to_string(block) + "';StreamUrl='';";
    const size_t units = (text.size() + 15) / 16;
    text.resize(units * 16, '\0');
    out.push_back(uint8_t(units));
    out.insert(out.end(), text.begin(), text.end());
  }
  return out;
}

std::string ok_head(const std::string& content_type, size_t metaint = 0) {
  std::string h = "HTTP/1.0 200 OK\r\nContent-Type: " + content_type + "\r\nicy-name: test\r\n";
  if (metaint) h += "icy-metaint: " + std::to_string(metaint) + "\r\n";
  return h + "\r\n";
}

be::IcecastInputConfig input_config(const std::string& url, const std::string& user = "", const std::string& password = "") {
  be::IcecastInputConfig c;
  c.enabled = true;
  c.url = url;
  c.user = user;
  c.password = password;
  return c;
}

// Pulls like a station thread (480 frames per 10 ms, real time) until `want_frames` of signal
// were collected or `timeout_ms` passed.
std::vector<float> pull_signal(be::IcecastInput& in, size_t want_frames, int timeout_ms = 15000) {
  std::vector<float> got;
  std::vector<float> block(480 * 2);
  const auto deadline = InClock::now() + std::chrono::milliseconds(timeout_ms);
  auto next = InClock::now();
  while (got.size() / 2 < want_frames && InClock::now() < deadline) {
    if (in.pull(block.data(), 480, 0.01)) got.insert(got.end(), block.begin(), block.end());
    next += std::chrono::milliseconds(10);
    std::this_thread::sleep_until(next);
  }
  return got;
}

}  // namespace

TEST_CASE("encoder input: ICY metadata blocks are removed from the stream, byte for byte") {
  std::vector<uint8_t> audio(50000);
  for (size_t i = 0; i < audio.size(); ++i) audio[i] = uint8_t(i * 31 + (i >> 8));
  for (size_t metaint : {size_t(1), size_t(16), size_t(4097), size_t(8192)}) {
    const auto wire = with_icy_metadata(audio, metaint, "Artysta - Tytuł ");
    REQUIRE(wire.size() > audio.size());
    for (size_t piece : {size_t(1), size_t(5), size_t(1000), wire.size()}) {
      if (metaint == 1 && piece == 1) continue;  // 100 000 one-byte calls: not needed
      be::detail::IcyStripper strip(metaint);
      std::vector<uint8_t> got;
      for (size_t pos = 0; pos < wire.size(); pos += piece)
        strip.process({wire.data() + pos, std::min(piece, wire.size() - pos)}, got);
      CHECK(got == audio);
    }
  }
  be::detail::IcyStripper off(0);  // no icy-metaint: everything is audio
  std::vector<uint8_t> got;
  off.process(audio, got);
  CHECK(got == audio);
}

TEST_CASE("encoder input: MP3 stream with ICY metadata plays at the right level") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 2.0);
  constexpr size_t kMetaint = 700;  // a block in every MP3 frame or so: an unstripped one would wreck the decoding
  const auto wire = with_icy_metadata(mp3, kMetaint, "Wykonawca - Utwór ");
  InputHooks hooks({50});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg", kMetaint));
    send_bytes(s, wire, 1000);
    hold_open(s, stop);
  });
  std::vector<float> pcm;
  {
    be::IcecastInput in(input_config(server.url(), "dj", "tajne"), be::encoder_user_agent());
    pcm = pull_signal(in, 48000);  // one second of signal
    const auto st = in.status();
    CHECK(st.state == be::IcecastInputStatus::State::Playing);
    CHECK(st.error.empty());
    CHECK(st.info.codec == "MP3");
    CHECK(st.info.sample_rate == 44100);
    CHECK(st.info.channels == 2);
    CHECK(st.buffer.playing);
    CHECK(st.buffer.underruns == 0);
  }
  REQUIRE(pcm.size() / 2 >= 48000);
  // metadata text (and its 16-byte padding) in the MP3 data would show as glitches and noise
  const Measure m = measure(pcm, 48000, 4800, 38400);
  CHECK(std::fabs(m.rms_db - kSourceRmsDb) <= 1.0);
  CHECK(std::fabs(m.hz - 1000.0) <= 15.0);
  float peak = 0;
  for (size_t i = 4800 * 2; i < pcm.size(); ++i) peak = std::max(peak, std::fabs(pcm[i]));
  CHECK(peak < 0.56f);

  // the request
  REQUIRE(server.requests().size() >= 1);
  const std::string req = server.requests()[0];
  CHECK(req.rfind("GET /live.mp3 HTTP/1.0\r\n", 0) == 0);
  CHECK(req.find("\r\nHost: 127.0.0.1:" + std::to_string(server.port()) + "\r\n") != std::string::npos);
  CHECK(req.find(std::string("\r\nUser-Agent: Bounce Encoder/") + be::kEncoderVersion + "\r\n") != std::string::npos);
  CHECK(req.find("\r\nIcy-MetaData: 1\r\n") != std::string::npos);
  CHECK(req.find("\r\nAuthorization: Basic " + be::testing::base64("dj:tajne") + "\r\n") != std::string::npos);
}

TEST_CASE("encoder input: a request without a login has no Authorization, a #fragment is not sent") {
  InputHooks hooks({10000});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
    send_text(s, "HTTP/1.0 404 Not Found\r\n\r\n");
  });
  be::IcecastInput in(input_config(server.url("/radio/live.mp3?kanal=2#sekcja")), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return server.connections() >= 1; }));
  const std::string req = server.requests()[0];
  CHECK(req.rfind("GET /radio/live.mp3?kanal=2 HTTP/1.0\r\n", 0) == 0);
  CHECK(req.find("Authorization") == std::string::npos);
  CHECK(req.find("#") == std::string::npos);
}

TEST_CASE("encoder input: ICY status line and a header block with bare LF line ends are accepted") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 2.0);
  InputHooks hooks({50});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, "ICY 200 OK\nicy-name: test\ncontent-type: audio/mpeg\n\n");
    send_bytes(s, mp3, 1000);
    hold_open(s, stop);
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  const auto pcm = pull_signal(in, 24000);
  REQUIRE(pcm.size() / 2 >= 24000);
  CHECK(std::fabs(measure(pcm, 48000, 4800, 19200).rms_db - kSourceRmsDb) <= 1.0);
}

TEST_CASE("encoder input: a server burst of 3.5 s is held back by TCP, nothing is dropped") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 3.5);
  InputHooks hooks({50});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    send_bytes(s, mp3, 4000);
    hold_open(s, stop);
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  const auto pcm = pull_signal(in, size_t(48000 * 3.2), 12000);
  CHECK(pcm.size() / 2 >= size_t(48000 * 3.2));
  const auto st = in.status();
  CHECK(st.buffer.overflows == 0);
  CHECK(st.buffer.underruns == 0);
}

TEST_CASE("encoder input: the server closes the stream: it reconnects, counts it and plays again") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 1.6);
  InputHooks hooks({50});
  FakeServer server([&](bp::TcpStream& s, int index, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    send_bytes(s, mp3, 1000);
    if (index == 0) return;  // closes at once
    hold_open(s, stop);
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  // first connection: audio, then it ends
  CHECK(pull_signal(in, 24000).size() / 2 >= 24000);
  std::vector<float> block(480 * 2);
  REQUIRE(in_wait([&] {  // the station keeps pulling, so the reader gets to the end of the stream
    in.pull(block.data(), 480, 0.01);
    return in.status().reconnects >= 1;
  }));
  // second connection: signal again
  const auto pcm = pull_signal(in, 48000);
  REQUIRE(pcm.size() / 2 >= 48000);
  CHECK(std::fabs(measure(pcm, 48000, 4800, 38400).rms_db - kSourceRmsDb) <= 1.0);
  const auto st = in.status();
  CHECK(st.reconnects >= 1);
  CHECK(st.state == be::IcecastInputStatus::State::Playing);
  CHECK(server.connections() >= 2);
}

TEST_CASE("encoder input: after the server hangs up there is no signal, and the error is named") {
  InputHooks hooks({10000});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
    send_text(s, ok_head("audio/mpeg"));  // a head and nothing else
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  const auto st = in.status();
  CHECK(st.error == "serwer zamknął połączenie");
  CHECK(st.retry_in_s >= 9);  // waiting for the next try (the 10 s of the hook)
  CHECK(st.retry_in_s <= 10);
  std::vector<float> block(480 * 2, 1.0f);
  CHECK_FALSE(in.pull(block.data(), 480, 0.01));
  for (float v : block) CHECK(v == 0.0f);
}

TEST_CASE("encoder input: HTTP refusals give the Polish error texts and are retried") {
  struct Refusal {
    const char* status;
    const char* error;
  };
  const Refusal cases[] = {
      {"401 Unauthorized", "błędny login (401)"},
      {"403 Forbidden", "błędny login (403)"},
      {"404 Not Found", "serwer odpowiedział 404"},
      {"503 Service Unavailable", "serwer odpowiedział 503"},
  };
  for (const auto& c : cases) {
    CAPTURE(c.status);
    InputHooks hooks({30});
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
      send_text(s, std::string("HTTP/1.0 ") + c.status + "\r\nContent-Type: text/html\r\n\r\n<html>no</html>");
    });
    be::IcecastInput in(input_config(server.url(), "dj", "zle"), be::encoder_user_agent());
    REQUIRE(in_wait([&] { return server.connections() >= 3; }));  // and it keeps trying
    REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
    CHECK(in.status().error == c.error);
    CHECK(in.status().reconnects >= 2);
  }
}

TEST_CASE("encoder input: it connects from the configured local address (127.0.0.1)") {
  InputHooks hooks({10000});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
    send_text(s, "HTTP/1.0 404 Not Found\r\n\r\n");
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent(), "127.0.0.1");
  REQUIRE(in_wait([&] { return server.connections() >= 1; }));  // the server saw a connection from 127.0.0.1
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  CHECK(in.status().error == "serwer odpowiedział 404");
}

TEST_CASE("encoder input: a local address that is not on this computer is the card error and is retried") {
  InputHooks hooks({20});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
    send_text(s, "HTTP/1.0 404 Not Found\r\n\r\n");
  });
  // 192.0.2.1 is TEST-NET-1: no card has it
  be::IcecastInput in(input_config(server.url(), "dj", "tajne"), be::encoder_user_agent(), "192.0.2.1");
  REQUIRE(in_wait([&] { return in.status().reconnects >= 2; }));  // keeps trying on the schedule
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  const auto st = in.status();
  CHECK(st.error == "karta sieciowa Icecast niedostępna (adres 192.0.2.1)");
  CHECK(st.error.find("tajne") == std::string::npos);
  CHECK(server.connections() == 0);  // nothing reached the server
  std::vector<float> block(480 * 2, 1.0f);
  CHECK_FALSE(in.pull(block.data(), 480, 0.01));
}

TEST_CASE("encoder input: garbage instead of an HTTP reply is an error") {
  InputHooks hooks({10000});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
    send_text(s, "To nie jest HTTP\r\n\r\n");
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  CHECK(in.status().error == "nieprawidłowa odpowiedź serwera");
}

TEST_CASE("encoder input: an https:// address is refused without a connection attempt") {
  be::IcecastInput in(input_config("https://127.0.0.1:1/live.mp3"), be::encoder_user_agent());
  const auto st = in.status();
  CHECK(st.state == be::IcecastInputStatus::State::Error);
  CHECK(st.error == "HTTPS nie jest obsługiwane");
  std::vector<float> block(480 * 2, 1.0f);
  CHECK_FALSE(in.pull(block.data(), 480, 0.01));
  for (float v : block) CHECK(v == 0.0f);
  // a disabled input does nothing at all
  be::IcecastInputConfig off = input_config("http://127.0.0.1:1/live.mp3");
  off.enabled = false;
  be::IcecastInput idle(off, be::encoder_user_agent());
  CHECK(idle.status().state == be::IcecastInputStatus::State::Off);
}

TEST_CASE("encoder input: an Ogg stream that is not FLAC is reported as an unsupported format") {
  InputHooks hooks({10000});
  // an Ogg page whose first packet is "\x01vorbis ...", then enough more pages to decide on
  std::vector<uint8_t> ogg = {'O', 'g', 'g', 'S', 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 30};
  const char vorbis[] = "\x01vorbis\0\0\0\0\x02\x44\xac\0\0\0\0\0\0\x80\xbb\0\0\0\0\0\0\xb8\x01";
  ogg.insert(ogg.end(), vorbis, vorbis + 30);
  ogg.resize(2500, 0x5a);
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("application/ogg"));
    send_bytes(s, ogg);
    hold_open(s, stop, 3000);
  });
  be::IcecastInput in(input_config(server.url("/live.ogg")), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  CHECK(in.status().error == "nieobsługiwany format: Ogg (nieobsługiwany kodek)");
  std::vector<float> block(480 * 2);
  CHECK_FALSE(in.pull(block.data(), 480, 0.01));
}

TEST_CASE("encoder input: a stream of unknown content is reported as an unsupported format") {
  InputHooks hooks({10000});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, "HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n");
    send_text(s, std::string(3000, 'x'));
    hold_open(s, stop, 3000);
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
  CHECK(in.status().error == "nieobsługiwany format: nieznany format");
}

TEST_CASE("encoder input: a server that goes silent is dropped after the read timeout") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 0.5);
  InputHooks hooks({10000}, 700);
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    send_bytes(s, mp3);
    hold_open(s, stop);  // then nothing
  });
  const auto t0 = InClock::now();
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }, 8000));
  CHECK(in.status().error.rfind("brak danych od serwera", 0) == 0);
  CHECK(in_ms_since(t0) >= 600);
}

TEST_CASE("encoder input: the destructor returns within 2 s: connected, silent server, waiting to reconnect") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 1.5);
  {  // connected and receiving audio (nothing pulls here, so the buffer is "buffering", never "playing")
    InputHooks hooks({50});
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
      send_text(s, ok_head("audio/mpeg"));
      send_bytes(s, mp3);
      hold_open(s, stop);
    });
    auto in = std::make_unique<be::IcecastInput>(input_config(server.url()), be::encoder_user_agent());
    REQUIRE(in_wait([&] { return in->status().state == be::IcecastInputStatus::State::Buffering; }));
    const auto t0 = InClock::now();
    in.reset();
    CHECK(in_ms_since(t0) < 2000);
  }
  {  // the server accepts and never answers
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) { hold_open(s, stop); });
    auto in = std::make_unique<be::IcecastInput>(input_config(server.url()), be::encoder_user_agent());
    REQUIRE(in_wait([&] { return server.connections() >= 1; }));
    const auto t0 = InClock::now();
    in.reset();
    CHECK(in_ms_since(t0) < 2000);
  }
  {  // waiting for the next try (10 s away)
    InputHooks hooks({10000});
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
      send_text(s, "HTTP/1.0 401 Unauthorized\r\n\r\n");
    });
    auto in = std::make_unique<be::IcecastInput>(input_config(server.url()), be::encoder_user_agent());
    REQUIRE(in_wait([&] { return in->status().state == be::IcecastInputStatus::State::Error; }));
    const auto t0 = InClock::now();
    in.reset();
    CHECK(in_ms_since(t0) < 2000);
  }
  {  // nobody listens on the port: connection refused, then waiting
    uint16_t dead_port = 0;
    {
      std::string err;
      auto l = bp::TcpListener::listen("127.0.0.1", 0, &err);
      REQUIRE_MESSAGE(l, err);
      dead_port = l->port();
    }
    InputHooks hooks({10000});
    auto in = std::make_unique<be::IcecastInput>(input_config("http://127.0.0.1:" + std::to_string(dead_port) + "/x"),
                                                 be::encoder_user_agent());
    REQUIRE(in_wait([&] { return in->status().state == be::IcecastInputStatus::State::Error; }));
    CHECK(in->status().error == "serwer nieosiągalny");
    const auto t0 = InClock::now();
    in.reset();
    CHECK(in_ms_since(t0) < 2000);
  }
}

TEST_CASE("encoder input: a 32 kb/s start burst of 64 KB does not overflow, playing starts at 1 s") {
  SKIP_UNLESS_AVAILABLE(be::Codec::HeAacV2);
  const auto aac = encode_stream(be::Codec::HeAacV2, 32, 44100, 16.0);
  REQUIRE(aac.size() > 50000);
  InputHooks hooks({50});
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/aac"));
    send_bytes(s, aac, 8192);  // the whole burst at once
    hold_open(s, stop);
  });
  be::IcecastInput in(input_config(server.url("/live.aac")), be::encoder_user_agent());
  std::vector<float> block(480 * 2);
  double min_fill = 1e9, max_fill = 0;
  std::optional<InClock::time_point> since_playing;
  auto next = InClock::now();
  const auto end = InClock::now() + std::chrono::seconds(12);
  while (InClock::now() < end) {
    const bool got = in.pull(block.data(), 480, 0.01);
    const auto st = in.status();
    if (got && !since_playing) since_playing = InClock::now();
    // the first 300 ms of playing: the buffer was cut to the target and the reader is held back
    if (since_playing && in_ms_since(*since_playing) > 300) {
      min_fill = std::min(min_fill, st.buffer.fill_ms);
      max_fill = std::max(max_fill, st.buffer.fill_ms);
      if (in_ms_since(*since_playing) > 3000) break;
    }
    next += std::chrono::milliseconds(10);
    std::this_thread::sleep_until(next);
  }
  REQUIRE(since_playing);
  const auto st = in.status();
  CHECK(st.buffer.overflows == 0);
  CHECK(st.buffer.underruns == 0);
  CHECK(st.state == be::IcecastInputStatus::State::Playing);
  CHECK(min_fill >= 850.0);
  CHECK(max_fill <= 1150.0);
}

TEST_CASE("encoder input: while the buffer fills the status says buffering, not playing") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 0.5);  // half a second: below the 1 s target
  InputHooks hooks({50}, 700);
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    send_bytes(s, mp3, 4000);
    hold_open(s, stop);
  });
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  std::vector<float> block(480 * 2);
  REQUIRE(in_wait([&] {  // the station keeps pulling: it gets silence, the audio waits
    in.pull(block.data(), 480, 0.01);
    return in.status().buffer.fill_ms > 300.0;
  }));
  auto st = in.status();
  CHECK_FALSE(in.pull(block.data(), 480, 0.01));
  CHECK_FALSE(st.buffer.playing);
  CHECK(st.buffer.fill_ms < 1000.0);
  CHECK(st.state == be::IcecastInputStatus::State::Buffering);
  CHECK(st.error.empty());
  CHECK(st.info.codec == "MP3");  // the stream is known, only the buffer has not filled
}

TEST_CASE("encoder input: a station that does not pull is no timeout, and the destructor still returns in 2 s") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 3.5);
  InputHooks hooks({50}, 700);
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    send_bytes(s, mp3, 4000);
    hold_open(s, stop);
  });
  auto in = std::make_unique<be::IcecastInput>(input_config(server.url()), be::encoder_user_agent());
  // nothing pulls, so the buffer never starts to play: the status says it is still buffering
  REQUIRE(in_wait([&] { return in->status().buffer.fill_ms > 1000.0; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(2200));  // no pull(), three times the read timeout
  auto st = in->status();
  CHECK(st.state == be::IcecastInputStatus::State::Buffering);
  CHECK(st.error.empty());
  CHECK(st.reconnects == 0);
  CHECK(st.buffer.overflows == 0);
  CHECK(st.buffer.fill_ms > 1000.0);
  CHECK(st.buffer.fill_ms < 1500.0);  // the reader is held back, TCP keeps the rest
  CHECK(server.connections() == 1);
  const auto pcm = pull_signal(*in, 24000);  // and the audio is all there when the station starts to pull
  CHECK(pcm.size() / 2 >= 24000);
  const auto t0 = InClock::now();
  in.reset();
  CHECK(in_ms_since(t0) < 2000);
}

TEST_CASE("encoder input: data that is not sound for the read timeout is an error, then the normal retry") {
  InputHooks hooks({30}, 700);
  FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>& stop) {
    send_text(s, ok_head("audio/mpeg"));
    const std::string junk(200, 'x');  // no frame sync in it
    const auto end = InClock::now() + std::chrono::seconds(6);
    while (!stop && InClock::now() < end) {
      if (!send_text(s, junk)) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
  });
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
  REQUIRE(in_wait([&] { return in.status().error == "brak dźwięku w strumieniu (nierozpoznane dane)"; }, 8000));
  REQUIRE(in_wait([&] { return server.connections() >= 2; }, 8000));  // retried
}

TEST_CASE("encoder input: an invalid icy-metaint is a bad reply") {
  for (const char* value : {"abc", "", "-5", "99999999999", "5000000", "12 34"}) {
    CAPTURE(value);
    InputHooks hooks({10000});
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
      send_text(s, std::string("HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nicy-metaint: ") + value + "\r\n\r\n");
    });
    be::IcecastInput in(input_config(server.url()), be::encoder_user_agent());
    REQUIRE(in_wait([&] { return in.status().state == be::IcecastInputStatus::State::Error; }));
    CHECK(in.status().error == "nieprawidłowa odpowiedź serwera");
  }
}

TEST_CASE("encoder input: the login, the password and the query of the address never reach the log or the status") {
  SKIP_UNLESS_AVAILABLE(be::Codec::Mp3);
  const std::vector<std::string> secrets = {"loginSEKRETNY", "hasloSEKRETNE", "TAJNYTOKEN123",
                                            be::testing::base64("loginSEKRETNY:hasloSEKRETNE")};
  const auto mp3 = encode_stream(be::Codec::Mp3, 128, 44100, 1.5);
  const int64_t since_ms = bam::Logger::instance().recent().empty() ? 0 : bam::Logger::instance().recent().back().unix_ms;
  std::vector<std::string> texts;
  auto collect = [&](be::IcecastInput& in) {
    const auto st = in.status();
    texts.push_back(st.error);
    texts.push_back(st.info.codec);
  };
  {  // refused: the failure is logged
    InputHooks hooks({20});
    FakeServer server([&](bp::TcpStream& s, int, const std::string&, const std::atomic<bool>&) {
      send_text(s, "HTTP/1.0 401 Unauthorized\r\n\r\n");
    });
    be::IcecastInput in(input_config(server.url("/live.mp3?token=TAJNYTOKEN123"), "loginSEKRETNY", "hasloSEKRETNE"),
                        be::encoder_user_agent());
    REQUIRE(in_wait([&] { return in.status().error == "błędny login (401)"; }));
    collect(in);
  }
  {  // playing, then the server leaves: the start and the loss are logged
    InputHooks hooks({20});
    FakeServer server([&](bp::TcpStream& s, int index, const std::string&, const std::atomic<bool>& stop) {
      send_text(s, ok_head("audio/mpeg"));
      send_bytes(s, mp3);
      if (index == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return;
      }
      hold_open(s, stop);
    });
    be::IcecastInput in(input_config(server.url("/live.mp3?token=TAJNYTOKEN123"), "loginSEKRETNY", "hasloSEKRETNE"),
                        be::encoder_user_agent());
    std::vector<float> block(480 * 2);
    // the station pulls, so the reader gets to the end of the stream and sees the server leave
    REQUIRE(in_wait([&] {
      in.pull(block.data(), 480, 0.01);
      return in.status().reconnects >= 1;
    }));
    collect(in);
  }
  int ours = 0;
  for (const auto& e : bam::Logger::instance().recent()) {
    if (e.unix_ms < since_ms || e.message.rfind("Wejście Icecast", 0) != 0) continue;
    ++ours;
    texts.push_back(e.message);
  }
  CHECK(ours >= 2);
  for (const auto& t : texts)
    for (const auto& secret : secrets) CHECK_MESSAGE(t.find(secret) == std::string::npos, "log or status text holds a secret: ", t);
}

#endif  // BAM_WITH_CODECS
