// SPDX-License-Identifier: GPL-3.0-or-later
// The station's Icecast input (spec §5): a thread that listens to an Icecast stream (HTTP/1.0 GET
// with Icy-MetaData, Basic authentication, ICY metadata blocks skipped), decodes it with the
// stream decoders (stream_decoder.hpp) and queues the audio in the clock-matching buffer
// (icecast_input_buffer.hpp). The station thread reads the audio with pull().
//
// A lost or refused connection is retried after 1, 2, 5 and then every 10 s (the schedule of the
// Icecast output client; it starts over after a connection that streamed for 10 s). No data for
// 10 s ends a connection. The destructor returns within about a second: every wait is a short
// slice that looks at the stop flag.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "bam/encoder/config.hpp"
#include "icecast_input_buffer.hpp"
#include "stream_decoder.hpp"

namespace bam::platform {
class TcpStream;
}

namespace bam::encoder {

struct IcecastInputStatus {
  enum class State { Off, Connecting, Playing, Error } state = State::Off;
  // Polish; empty unless Error. It names what went wrong and stays while the input waits to
  // reconnect (retry_in_s counts down); a new attempt (Connecting) clears it.
  std::string error;
  int retry_in_s = 0;  // > 0 while waiting to reconnect ("ponowne łączenie za N s")
  DecodedInfo info;    // codec, sample rate, channels, bitrate of the stream
  IcecastInputBuffer::Stats buffer;
  uint64_t reconnects = 0;  // connection attempts after the first one
};

class IcecastInput {
 public:
  // Starts the thread when cfg.enabled and the URL is valid; a bad URL (also "https://") gives
  // State::Error and no thread, and a disabled input State::Off. user_agent: e.g.
  // encoder_user_agent() ("Bounce Encoder/1.4.0").
  IcecastInput(IcecastInputConfig cfg, std::string user_agent);
  ~IcecastInput();  // stops and joins
  IcecastInput(const IcecastInput&) = delete;
  IcecastInput& operator=(const IcecastInput&) = delete;

  // Station thread: fills `frames` 48 kHz stereo frames and returns true while there is a signal
  // (connected and the buffer playing); otherwise writes silence and returns false.
  bool pull(float* out, size_t frames, double dt_seconds);
  IcecastInputStatus status() const;

 private:
  using Clock = std::chrono::steady_clock;

  void run();
  // One connection, until it ends: `error` says why (empty when stopped), `streamed_s` is how long audio flowed.
  void session(std::string& error, double& streamed_s);
  bool connect_to(platform::TcpStream& out, std::string& error);
  bool wait_for(int ms);  // false when stopped during the wait
  void set_state(IcecastInputStatus::State s, const std::string& error);

  const IcecastInputConfig cfg_;
  const std::string user_agent_;
  std::string host_, path_;
  std::string log_name_;  // prefix of the log lines
  uint16_t port_ = 80;

  IcecastInputBuffer buffer_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> connected_{false};  // the stream is accepted and flowing into the buffer

  mutable std::mutex m_;  // status_, retry_until_, cv_
  std::condition_variable cv_;
  IcecastInputStatus status_;
  Clock::time_point retry_until_{};
  std::thread thread_;
};

namespace detail {
// Removes the ICY metadata blocks from a stream: after every `metaint` audio bytes comes one
// length byte (x16 = the size of the block that follows). Stateful: input in any piece sizes.
class IcyStripper {
 public:
  explicit IcyStripper(size_t metaint = 0) : metaint_(metaint), until_meta_(metaint) {}
  // Appends the audio bytes of `in` to `audio`. metaint 0 = no metadata: everything is audio.
  void process(std::span<const uint8_t> in, std::vector<uint8_t>& audio);

 private:
  size_t metaint_;
  size_t until_meta_;    // audio bytes before the next length byte
  size_t skip_ = 0;      // metadata bytes still to skip
  bool need_length_ = false;
};
}  // namespace detail

namespace testing {
// Test hooks (empty / 0 = back to the default): the waits before the 1st, 2nd, ... reconnect
// (the last repeats) and the time without data after which a connection is dropped (10 s).
void set_icecast_input_retry_schedule_ms(std::vector<int> schedule);
void set_icecast_input_read_timeout_ms(int ms);
}  // namespace testing

}  // namespace bam::encoder
