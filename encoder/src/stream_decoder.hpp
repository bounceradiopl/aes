// SPDX-License-Identifier: GPL-3.0-or-later
// Stream decoders for the Icecast input (spec §5): format detection and decoders for MP3 (LAME
// hip_decode*), AAC / HE-AAC / HE-AACv2 in ADTS (fdk-aac) and FLAC in Ogg (libFLAC). LAME and
// fdk-aac are the run-time loaded libraries the encoders use; their decoder functions are
// optional (a library without them still encodes, but the codec cannot be decoded).
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace bam::encoder {

enum class StreamFormat { Unknown, Mp3, AacAdts, OggFlac, OggOther };

// From the Content-Type header and the first bytes of the stream (MP3 frame sync, ADTS sync
// 0xFFF + layer 0, "OggS" + "\x7F""FLAC"). The bytes win over the header when they are
// conclusive; the header decides when they are not (too few, or an ID3 tag longer than `head`).
// Ogg needs the bytes: Content-Type alone gives Unknown.
StreamFormat detect_stream_format(std::string_view content_type, std::span<const uint8_t> head);

// "MP3", "AAC", "FLAC", "Ogg (nieobsługiwany kodek)", "nieznany format".
std::string stream_format_name(StreamFormat);

struct DecodedInfo {
  uint32_t sample_rate = 0;
  int channels = 0;      // channels in the stream (feed() always outputs stereo)
  int bitrate_kbps = 0;  // 0 = not known (yet)
  std::string codec;     // "MP3", "AAC-LC", "HE-AAC", "HE-AACv2", "FLAC"
};

class StreamDecoder {
 public:
  virtual ~StreamDecoder() = default;
  // Feeds compressed bytes (any piece size); appends the decoded interleaved stereo float to
  // `out` (mono duplicated, more than two channels: the first two). Bytes that do not form a
  // frame yet are kept for the next call; damaged parts are skipped. false + Polish *error
  // on an unrecoverable stream error (also after a long stretch without a single frame, and
  // when more than 1 MiB of input is queued undecoded).
  //
  // One call appends at most 65 536 stereo frames (131 072 floats): tiny hostile frames can
  // decode to megabytes. What is not decoded yet stays queued inside the decoder. While
  // pending() is true the caller loops feed({}, out, error) (an empty span) to decode the
  // queue under the same cap, e.g.
  //     ok = dec.feed(bytes, out, &err);
  //     while (ok && dec.pending()) ok = dec.feed({}, out, &err);
  virtual bool feed(std::span<const uint8_t> bytes, std::vector<float>& out, std::string* error) = 0;
  // True when more output may be decoded from the bytes already queued, without new input.
  // It can be true once without any output following (then feed({}) clears it).
  virtual bool pending() const = 0;
  virtual DecodedInfo info() const = 0;  // valid after the first decoded frame
};

// nullptr + Polish *error when the format is unsupported or the codec library / its decoder is
// missing.
std::unique_ptr<StreamDecoder> make_stream_decoder(StreamFormat, std::string* error);

}  // namespace bam::encoder
