// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder 1.4, Icecast input (spec §5): format detection and the stream decoders (MP3,
// AAC / HE-AAC / HE-AACv2 in ADTS, FLAC in Ogg), fed with streams made by the project's own
// encoders in odd-sized pieces.
#include <doctest/doctest.h>

#ifdef BAM_WITH_CODECS

#include <lame.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "bam/encoder/audio_encoder.hpp"
#include "bam/platform/dynlib.hpp"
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

std::vector<uint8_t> encode_stream(be::Codec codec, uint32_t kbps, uint32_t rate, double seconds) {
  auto enc = be::make_encoder(codec);
  REQUIRE(enc);
  std::string err;
  REQUIRE_MESSAGE(enc->open({codec, kbps, rate, 2}, &err), err);
  const std::vector<float> pcm = sine_stereo(rate, seconds);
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
    for (size_t pos = 0; pos < bytes.size() && out.empty(); pos += 100)
      REQUIRE(dec->feed(std::span<const uint8_t>(bytes.data() + pos, std::min<size_t>(100, bytes.size() - pos)), out, &err));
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
        if (!dec->feed(noise, out, &err)) break;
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
    for (int i = 0; i < 1024 && !failed; ++i) failed = !dec->feed(junk, out, &err);  // up to 4 MiB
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

#endif  // BAM_WITH_CODECS
