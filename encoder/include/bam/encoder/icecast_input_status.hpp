// SPDX-License-Identifier: GPL-3.0-or-later
// The status types of the station's Icecast input (spec §5, §6) that the engine's status carries
// (engine.hpp). Plain data; the input itself lives in encoder/src (icecast_input.hpp).
#pragma once
#include <cstdint>
#include <string>

namespace bam::encoder {

// What the stream decoder found in the stream (shown in the status).
struct DecodedInfo {
  uint32_t sample_rate = 0;
  int channels = 0;      // channels in the stream (the decoder always outputs stereo)
  int bitrate_kbps = 0;  // 0 = not known (yet)
  std::string codec;     // "MP3", "AAC-LC", "HE-AAC", "HE-AACv2", "FLAC"
};

// The clock-matching buffer of the input (icecast_input_buffer.hpp).
struct IcecastBufferStats {
  double fill_ms = 0;     // audio waiting in the FIFO
  // How far the source's clock runs ahead (+) or behind (-) the station clock, as measured by
  // the rate controller: the resampling ratio is trimmed by -ratio_ppm. 0 while not playing.
  double ratio_ppm = 0;
  uint64_t overflows = 0;  // times the excess above 3 s was dropped
  uint64_t underruns = 0;  // times the buffer ran dry while playing
  bool playing = false;
};

struct IcecastInputStatus {
  // Buffering: connected and decoding, but the buffer has not (yet, or again after a run-dry) filled
  // to its target, so nothing plays. Playing: the buffer plays (the signal of the input).
  enum class State { Off, Connecting, Buffering, Playing, Error } state = State::Off;
  // Polish; empty unless Error. It names what went wrong and stays while the input waits to
  // reconnect (retry_in_s counts down); a new attempt (Connecting) clears it.
  std::string error;
  int retry_in_s = 0;  // > 0 while waiting to reconnect ("ponowne łączenie za N s")
  DecodedInfo info;    // codec, sample rate, channels, bitrate of the stream
  IcecastBufferStats buffer;
  uint64_t reconnects = 0;  // connection attempts after the first one
};

}  // namespace bam::encoder
