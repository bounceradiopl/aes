// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder engine end to end (spec §9 "Cały tor"): test AES67 senders on loopback multicast
// (127.0.0.1 only) -> inputs from SDP -> 2 s delay and a -6 dB second input -> station mix ->
// FLAC 48 kHz -> a fake Icecast server on 127.0.0.1 -> decoded bit for bit against the expected
// mix. Also: editing one stream restarts only that stream (the other keeps its connection),
// disabling the station closes its connections, and the PTP slave follows a BounceAES Master
// engine acting as PTP master on loopback (domain 87). Elsewhere PTP stays off (free-run), but
// for the AES67 output tests of its PTP gating.
// Stereo Tool processing (1.1) runs on the fake library of tests/fake_stereotool: the station's
// path through it bit for bit, switching it on and off without silence, presets, save, restart,
// the automatic retries and the status. The AES67 output of a station (1.2) is received on
// 127.0.0.1: bit for bit at its delay D, through Stereo Tool, never repeating audio when
// processing is switched, waiting for the first PTP lock, holdover, gaps and disabling it.
#include <doctest/doctest.h>

#ifdef BAM_WITH_CODECS

#include <FLAC/stream_decoder.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "bam/constants.hpp"
#include "bam/encoder/audio_encoder.hpp"
#include "bam/encoder/engine.hpp"
#include "bam/engine.hpp"
#include "bam/platform/event.hpp"
#include "bam/platform/process.hpp"
#include "bam/platform/shm.hpp"
#include "bam/platform/tcp.hpp"
#include "bam/platform/time.hpp"
#include "bam/platform/udp.hpp"
#include "bam/rtp.hpp"
#include "bam/sap.hpp"
#include "bam/sdp.hpp"
#include "bam/timeline.hpp"
#include "test_util.hpp"
#include "../encoder/src/aes67_sap.hpp"
#include "../encoder/src/aes67_sender.hpp"     // the failing-interface seam
#include "../encoder/src/engine_internal.hpp"  // AudioQueue (the station -> stream handover)
#include "../encoder/src/source_selector.hpp"
#include "../encoder/src/stereotool_api.hpp"   // the web interface parameter index
#include "bam/log.hpp"
#include "fake_stereotool/fake_control.hpp"

namespace be = bam::encoder;
namespace bp = bam::platform;

namespace {

constexpr const char* kLoopback = "127.0.0.1";  // tests never touch a real network

// Polls `pred` every 10 ms until it holds or `timeout_ms` passes.
bool wait_for(const std::function<bool()>& pred, int timeout_ms) {
  const int64_t deadline = bp::monotonic_ns() + int64_t(timeout_ms) * 1'000'000;
  while (bp::monotonic_ns() < deadline) {
    if (pred()) return true;
    bp::sleep_ns(10'000'000);
  }
  return pred();
}

// ---- test signals, functions of the absolute media-clock sample ----

uint32_t mix_hash(uint64_t t, int ch, uint64_t salt) {
  uint64_t x = t * 2 + uint64_t(ch) + salt * 0x9E3779B97F4A7C15ull;
  x ^= x >> 33;
  x *= 0xFF51AFD7ED558CCDull;
  x ^= x >> 33;
  x *= 0xC4CEB9FE1A85EC53ull;
  x ^= x >> 33;
  return uint32_t(x);
}

// Input A: 24-bit noise within ±0.5 full scale (exact in float).
int32_t sig_a(uint64_t t, int ch) {
  const int32_t m = int32_t(mix_hash(t, ch, 1) >> 9) - (1 << 22);
  return m * 256;
}

// Input B: signed powers of two (or 0) up to 0.25 full scale, so B times any float gain is exact
// in float and the expected mix does not depend on how the compiler fuses multiply-adds.
int32_t sig_b(uint64_t t, int ch) {
  const uint32_t h = mix_hash(t, ch, 2);
  if ((h & 7) == 0) return 0;
  const int k = 2 + int((h >> 3) % 10);
  const int32_t v = int32_t(1) << (31 - k);
  return (h >> 16) & 1 ? -v : v;
}

constexpr uint64_t kDelayFrames = 96000;  // input A: 2 s
constexpr double kGainBDb = -6.0;

float to_float(int32_t s) { return float(s) * (1.0f / 2147483648.0f); }

int32_t pcm16(float x) {  // the encoder's float -> 16-bit conversion (rounded, saturating)
  const float v = x * 32768.0f;
  if (v >= 32767.0f) return 32767;
  if (v <= -32768.0f) return -32768;
  return int32_t(std::lrint(v));
}

// The station mix at media-clock sample t, as 16-bit PCM: A delayed by 2 s plus B at -6 dB.
int32_t expected16(uint64_t t, int ch) {
  static const float g = float(std::pow(10.0, kGainBDb / 20.0));
  const float a = to_float(sig_a(t - kDelayFrames, ch));
  const float b = to_float(sig_b(t, ch)) * g;  // exact
  return pcm16(a + b);
}

// ---- a test AES67 sender (L24 stereo, 1 ms packets) on loopback multicast ----

std::string make_sdp(const std::string& name, const std::string& group, uint16_t port) {
  bam::SdpStream s;
  s.session_name = name;
  s.origin_address = kLoopback;  // also the source filter
  s.multicast_address = group;
  s.ttl = 1;
  s.port = port;
  s.payload_type = 98;
  s.encoding = bam::Encoding::L24;
  s.sample_rate = 48000;
  s.channels = 2;
  s.ptime_ms = 1.0;
  s.frames_per_packet = 48;
  return bam::generate_sdp(s, 1, 1);
}

struct AesSender {
  // Packets go out up to this far ahead of the media clock (receivers keep up to 0.5 s of future
  // packets), so a sender thread delayed by the test host never leaves a hole in the input.
  static constexpr uint64_t kLeadFrames = 9600;  // 200 ms
  static constexpr uint32_t kFrames = 48;

  const be::EncoderEngine& engine;
  std::string group;
  uint16_t port;
  int32_t (*value)(uint64_t, int);
  std::atomic<bool> stop{false};
  // A link that goes away and comes back: nothing is sent while true; afterwards the stream goes on
  // (sequence numbers continue, the timestamps jump to the clock), as a sender does after an outage.
  std::atomic<bool> paused{false};
  std::atomic<uint64_t> first_ts{0};
  std::atomic<uint64_t> sent{0};
  std::thread thread;

  AesSender(const be::EncoderEngine& e, std::string g, uint16_t p, int32_t (*v)(uint64_t, int))
      : engine(e), group(std::move(g)), port(p), value(v) {
    std::string err;
    auto sock = bp::UdpSocket::open(0, &err);
    REQUIRE_MESSAGE(sock, err);
    REQUIRE(sock->set_multicast_out(kLoopback, 1, true));
    thread = std::thread([this, s = std::move(*sock)]() mutable { run(s); });
  }
  ~AesSender() {
    stop = true;
    if (thread.joinable()) thread.join();
  }

  void run(bp::UdpSocket& sock) {
    std::vector<uint8_t> packet(bam::kRtpHeaderSize + kFrames * 6);
    std::vector<int32_t> l(kFrames), r(kFrames);
    uint64_t next = 0;
    uint16_t seq = 1;
    bool was_paused = false;
    while (!stop) {
      const uint64_t now = engine.media_clock().sample_at(bp::monotonic_ns());
      if (paused) {
        was_paused = true;
        bp::sleep_ns(1'000'000);
        continue;
      }
      if (was_paused) {
        next = std::max(next, now / kFrames * kFrames);
        was_paused = false;
      }
      if (next == 0) {
        next = now / kFrames * kFrames;
        first_ts = next;
      }
      while (next <= now + kLeadFrames) {
        for (uint32_t i = 0; i < kFrames; ++i) {
          l[i] = value(next + i, 0);
          r[i] = value(next + i, 1);
        }
        bam::RtpHeader h;
        h.payload_type = 98;
        h.sequence = seq++;
        h.timestamp = uint32_t(next);
        h.ssrc = 0x1234;
        bam::write_rtp_header(h, packet.data());
        const int32_t* planes[] = {l.data(), r.data()};
        bam::encode_l24(planes, 2, kFrames, packet.data() + bam::kRtpHeaderSize);
        sock.send_to(packet, group, port);
        next += kFrames;
        ++sent;
      }
      bp::sleep_ns(1'000'000);
    }
  }
};

// ---- a fake Icecast server on 127.0.0.1: accepts any number of source connections ----

// With refuse_busy, like a real Icecast it answers 403 to a source for a mountpoint another
// source still holds. "Still holds" is decided when the new connection is accepted, by looking
// at the older connections' sockets themselves (a close sent before the new connect is always
// seen), so the check does not depend on thread timing.
struct FakeIcecast {
  struct Conn {
    int id = 0;
    bp::TcpStream s;
    std::mutex io;  // around every read of `s` (the serving thread and the busy check)
    std::atomic<bool> peek_wanted{false};  // the busy check waits for `io`: the serving thread steps aside
    std::string mount;
    std::mutex m;
    std::vector<uint8_t> body;
    std::atomic<size_t> bytes{0};
    std::atomic<bool> open{true};
    bool refused = false;
    std::atomic<bool> holds_mount{false};  // answered 200: a source on its mountpoint
    int64_t accepted_ns = 0;
  };

  bp::TcpListener listener;
  std::atomic<bool> refuse_busy{false};
  std::atomic<int> refused{0};
  std::atomic<bool> stop{false};
  std::mutex m;
  std::vector<std::shared_ptr<Conn>> conns;
  std::vector<std::thread> serving;  // accept thread only
  std::thread acceptor;

  FakeIcecast() {
    std::string err;
    auto l = bp::TcpListener::listen(kLoopback, 0, &err);
    REQUIRE_MESSAGE(l, err);
    listener = std::move(*l);
    acceptor = std::thread([this] { accept_loop(); });
  }
  ~FakeIcecast() {
    stop = true;
    if (acceptor.joinable()) acceptor.join();
    for (auto& t : serving)
      if (t.joinable()) t.join();
  }
  uint16_t port() const { return listener.port(); }

  // True when the peer closed c (checked on its socket now, not when its thread gets to it).
  bool closed_now(Conn& c) {
    if (!c.open) return true;
    c.peek_wanted = true;
    std::lock_guard lock(c.io);
    c.peek_wanted = false;
    if (!c.open) return true;
    std::vector<uint8_t> buf(65536);
    for (int i = 0; i < 256; ++i) {  // bounded: a source that sends without pause is open
      const int n = c.s.recv_some(buf, 0);
      if (n < 0) {
        c.open = false;
        return true;
      }
      if (n == 0) return false;
      std::lock_guard l2(c.m);
      c.body.insert(c.body.end(), buf.begin(), buf.begin() + n);
      c.bytes = c.body.size();
    }
    return false;
  }

  void accept_loop() {
    int next_id = 1;
    while (!stop) {
      auto s = listener.accept(50);
      if (!s) continue;
      auto c = std::make_shared<Conn>();
      c->id = next_id++;
      c->accepted_ns = bp::monotonic_ns();
      c->s = std::move(*s);
      std::vector<std::shared_ptr<Conn>> busy;  // sources holding a mount at this moment
      {
        std::lock_guard lock(m);
        // only sources already on their mountpoint (a connection still sending its request
        // holds none, and its request must not be read here)
        for (const auto& o : conns)
          if (o->holds_mount && !closed_now(*o)) busy.push_back(o);
        conns.push_back(c);
      }
      serving.emplace_back([this, c, busy] { serve(*c, busy); });
    }
  }

  void serve(Conn& c, const std::vector<std::shared_ptr<Conn>>& busy) {
    std::string head;
    std::vector<uint8_t> chunk(65536);
    size_t end = std::string::npos;
    while (!stop && end == std::string::npos) {
      int n;
      while (c.peek_wanted) std::this_thread::yield();
      {
        std::lock_guard lock(c.io);
        n = c.s.recv_some(chunk, 2);
      }
      if (n < 0) {
        c.open = false;
        return;
      }
      head.append(reinterpret_cast<const char*>(chunk.data()), size_t(n));
      end = head.find("\r\n\r\n");
    }
    if (end == std::string::npos) return;
    // "PUT /mount HTTP/1.1"
    const size_t a = head.find(' '), b = head.find(' ', a + 1);
    const std::string mount = head.substr(a + 1, b - a - 1);
    bool taken = false;
    for (const auto& o : busy) {
      std::lock_guard lock(o->m);
      taken = taken || o->mount == mount;
    }
    if (refuse_busy && taken) {
      {
        std::lock_guard lock(c.m);
        c.mount = mount;
        c.refused = true;
      }
      ++refused;
      const std::string no = "HTTP/1.1 403 Forbidden\r\n\r\n";
      c.s.send_all(std::span(reinterpret_cast<const uint8_t*>(no.data()), no.size()), 2000);
      c.s.close();
      c.open = false;
      return;
    }
    {
      std::lock_guard lock(c.m);
      c.mount = mount;
      c.body.assign(head.begin() + std::ptrdiff_t(end + 4), head.end());
      c.bytes = c.body.size();
    }
    const std::string ok = "HTTP/1.1 200 OK\r\n\r\n";
    if (!c.s.send_all(std::span(reinterpret_cast<const uint8_t*>(ok.data()), ok.size()), 2000)) {
      c.open = false;
      return;
    }
    c.holds_mount = true;
    while (!stop && c.open) {
      int n;
      while (c.peek_wanted) std::this_thread::yield();
      {
        std::lock_guard lock(c.io);
        n = c.open ? c.s.recv_some(chunk, 2) : -1;
      }
      if (n < 0) break;
      if (n == 0) continue;
      std::lock_guard lock(c.m);
      c.body.insert(c.body.end(), chunk.begin(), chunk.begin() + n);
      c.bytes = c.body.size();
    }
    c.open = false;
  }

  // The newest accepted (not refused) connection to `mount`, or nullptr.
  std::shared_ptr<Conn> latest(const std::string& mount) {
    std::lock_guard lock(m);
    for (auto it = conns.rbegin(); it != conns.rend(); ++it) {
      std::lock_guard l2((*it)->m);
      if ((*it)->mount == mount && !(*it)->refused) return *it;
    }
    return nullptr;
  }
  std::vector<uint8_t> body(Conn& c) {
    std::lock_guard lock(c.m);
    return c.body;
  }
};

// ---- Ogg FLAC decoding of what the server received ----

struct Decoded {
  std::vector<int32_t> samples;  // interleaved
  unsigned sample_rate = 0, channels = 0, bits = 0;
  bool error = false;
};

// The complete Ogg pages of the last logical stream in `data` (from its BOS page on).
std::vector<uint8_t> last_ogg_stream(const std::vector<uint8_t>& data) {
  size_t pos = 0, bos = std::string::npos, complete = 0;
  while (pos + 27 <= data.size() && std::memcmp(data.data() + pos, "OggS", 4) == 0) {
    const size_t segs = data[pos + 26];
    if (pos + 27 + segs > data.size()) break;
    size_t len = 27 + segs;
    for (size_t i = 0; i < segs; ++i) len += data[pos + 27 + i];
    if (pos + len > data.size()) break;
    if (data[pos + 5] & 0x02) bos = pos;
    pos += len;
    complete = pos;
  }
  if (bos == std::string::npos) return {};
  return std::vector<uint8_t>(data.begin() + std::ptrdiff_t(bos), data.begin() + std::ptrdiff_t(complete));
}

Decoded decode_ogg_flac(const std::vector<uint8_t>& data) {
  struct State {
    const std::vector<uint8_t>* data;
    size_t pos = 0;
    Decoded* out;
  };
  Decoded d;
  State st{&data, 0, &d};
  FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
  auto read_cb = [](const FLAC__StreamDecoder*, FLAC__byte buffer[], size_t* bytes, void* cd) -> FLAC__StreamDecoderReadStatus {
    auto* s = static_cast<State*>(cd);
    const size_t n = std::min(*bytes, s->data->size() - s->pos);
    std::memcpy(buffer, s->data->data() + s->pos, n);
    s->pos += n;
    *bytes = n;
    return n ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
  };
  auto write_cb = [](const FLAC__StreamDecoder*, const FLAC__Frame* frame, const FLAC__int32* const buffer[],
                     void* cd) -> FLAC__StreamDecoderWriteStatus {
    auto* s = static_cast<State*>(cd);
    for (unsigned i = 0; i < frame->header.blocksize; ++i)
      for (unsigned c = 0; c < frame->header.channels; ++c) s->out->samples.push_back(buffer[c][i]);
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
  };
  auto meta_cb = [](const FLAC__StreamDecoder*, const FLAC__StreamMetadata* m, void* cd) {
    auto* s = static_cast<State*>(cd);
    if (m->type == FLAC__METADATA_TYPE_STREAMINFO) {
      s->out->sample_rate = m->data.stream_info.sample_rate;
      s->out->channels = m->data.stream_info.channels;
      s->out->bits = m->data.stream_info.bits_per_sample;
    }
  };
  auto error_cb = [](const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* cd) {
    static_cast<State*>(cd)->out->error = true;
  };
  REQUIRE(FLAC__stream_decoder_init_ogg_stream(dec, read_cb, nullptr, nullptr, nullptr, nullptr, write_cb, meta_cb, error_cb,
                                               &st) == FLAC__STREAM_DECODER_INIT_STATUS_OK);
  FLAC__stream_decoder_process_until_end_of_stream(dec);
  FLAC__stream_decoder_finish(dec);
  FLAC__stream_decoder_delete(dec);
  return d;
}

// ---- configuration ----

be::StreamConfig stream(const std::string& id, be::Codec codec, uint32_t kbps, uint32_t rate, uint16_t port,
                        const std::string& mount) {
  be::StreamConfig s;
  s.id = id;
  s.codec = codec;
  s.bitrate_kbps = kbps;
  s.sample_rate = rate;
  s.host = kLoopback;
  s.port = port;
  s.mount = mount;
  s.user = "source";
  s.password = "hackme";
  return s;
}

// A quiet AES67 input (nobody sends to it) on its own group of the loopback interface, selected for processing.
void add_quiet_input(be::StationConfig& st, size_t index) {
  be::InputConfig in;
  in.sdp = make_sdp("Cisza", "239.69.250." + std::to_string(index + 1), 15990);
  in.latency_us = 20000;
  in.processing = true;
  st.inputs.push_back(in);
}

be::EncoderConfig ready(be::EncoderConfig c) {
  // A config built in code that names the AES67 source for processing (processing.sources.aes67) and
  // selects no input is a 1.5 file: every input is processed, as the file reader makes it (1.6, per
  // input). A test that picks its inputs sets InputConfig::processing and the derived flag itself.
  // A station of such a test without any enabled input (it mixes silence, which Stereo Tool processes
  // all the same) gets one, quiet, on its own group of the loopback interface: processing is routed by the
  // inputs now, and a station with none selected has no Stereo Tool.
  for (size_t i = 0; i < c.stations.size(); ++i) {
    auto& st = c.stations[i];
    if (!st.processing.sources.aes67) continue;
    const bool any = std::any_of(st.inputs.begin(), st.inputs.end(), [](const be::InputConfig& in) { return in.processing; });
    if (!any)
      for (auto& in : st.inputs) in.processing = true;
    const bool enabled = std::any_of(st.inputs.begin(), st.inputs.end(), [](const be::InputConfig& in) { return in.enabled; });
    if (!enabled) add_quiet_input(st, i);
  }
  be::normalize_config(c);
  const auto issues = be::validate_config(c);
  for (const auto& i : issues) MESSAGE(i.field << ": " << i.message);
  REQUIRE(issues.empty());
  return c;
}

be::EncoderEngineOptions no_ptp() {
  be::EncoderEngineOptions o;
  o.enable_ptp = false;
  return o;
}

using SampleFn = std::function<int32_t(uint64_t, int)>;

uint64_t media_now(const be::EncoderEngine& e) { return e.media_clock().sample_at(bp::monotonic_ns()); }

// Receives an AES67 stream on 127.0.0.1 into its own rings (the encoder's output under test).
// While recording, it also copies every position from the start on (`rec_lag` behind the clock, so
// the packets are in) into `rec`, for checks longer than the rings hold. RxStream rejects a packet
// that arrives more than `latency_frames` after its time, so a test that records on a loaded
// machine (the receiver thread or the kernel stalled for tens of ms) gives it a long latency and lag.
struct AesReceiver {
  std::array<std::vector<int32_t>, 2> samples;
  std::array<std::vector<uint32_t>, 2> tags;
  std::array<bam::ChannelRing, 2> rings;
  std::optional<bp::UdpSocket> sock;
  std::unique_ptr<bam::RxStream> rx;
  std::thread thread;
  std::atomic<bool> run{true};
  const be::EncoderEngine& engine;
  std::mutex rec_m;
  bool recording = false;
  uint64_t rec_from = 0, rec_next = 0;
  std::vector<std::array<int32_t, 2>> rec;
  const uint64_t rec_lag;

  AesReceiver(const be::EncoderEngine& e, const std::string& group, uint32_t latency_frames = 480,
              uint64_t lag_frames = 2400)
      : engine(e), rec_lag(lag_frames) {
    for (int ch = 0; ch < 2; ++ch) {
      samples[ch].assign(bam::kRingFrames, 0);
      tags[ch].assign(bam::kBlocksPerRing, 0);
      rings[ch] = bam::ChannelRing(samples[ch].data(), tags[ch].data());
    }
    std::string err;
    sock = bp::UdpSocket::open(bam::kRtpPort, &err);
    REQUIRE_MESSAGE(sock, err);
    REQUIRE_MESSAGE(sock->join(group, kLoopback, "", &err), err);
    const auto sdp = bam::parse_sdp(make_sdp("rx", group, bam::kRtpPort));
    REQUIRE(sdp.stream);
    rx = std::make_unique<bam::RxStream>(*sdp.stream, rings[0], rings[1], latency_frames, 1.0);
    thread = std::thread([this, group] {
      std::vector<uint8_t> buf(2048);
      std::array<std::vector<int32_t>, 2> chunk;
      std::string to;
      while (run) {
        int n;
        // Windows and Linux hand every group joined on the port to each socket: only ours counts
        while ((n = sock->recv(buf, nullptr, &to)) >= 0)
          if (to == group)
            rx->on_packet(std::span<const uint8_t>(buf.data(), size_t(n)), media_now(engine), bp::monotonic_ns());
        {
          std::lock_guard lock(rec_m);
          const uint64_t upto = media_now(engine) - rec_lag;
          if (recording && upto > rec_next) {
            const size_t len = size_t(upto - rec_next);
            for (int ch = 0; ch < 2; ++ch) {
              chunk[ch].resize(len);
              rings[ch].read(rec_next, chunk[ch].data(), len);
            }
            for (size_t i = 0; i < len; ++i) rec.push_back({chunk[0][i], chunk[1][i]});
            rec_next = upto;
          }
        }
        bp::sleep_ns(200'000);
      }
    });
  }
  ~AesReceiver() {
    run = false;
    thread.join();
  }
  uint64_t packets() const { return rx->stats().packets; }
  int32_t at(uint64_t pos, int ch) const {
    int32_t v;
    rings[ch].read(pos, &v, 1);
    return v;
  }
  void start_recording(uint64_t from) {
    std::lock_guard lock(rec_m);
    rec.clear();
    rec_from = rec_next = from;
    recording = true;
  }
  // The frames from start_recording's position on; *from is that position.
  std::vector<std::array<int32_t, 2>> stop_recording(uint64_t* from) {
    std::lock_guard lock(rec_m);
    recording = false;
    *from = rec_from;
    return std::move(rec);
  }
};

// The FLAC stream a server connection carries, decoded.
Decoded decode_conn(FakeIcecast& server, FakeIcecast::Conn& c) {
  const auto ogg = last_ogg_stream(server.body(c));
  REQUIRE(!ogg.empty());
  Decoded d = decode_ogg_flac(ogg);
  CHECK_FALSE(d.error);
  return d;
}

bool frame_is(const Decoded& d, size_t n, uint64_t t, const SampleFn& fn) {
  return d.samples[n * 2] == fn(t, 0) && d.samples[n * 2 + 1] == fn(t, 1);
}

// The media sample at which decoded frames [n0, n0 + len) start, when they equal fn bit for bit
// there; candidates [lo, hi) (the noise in the signals makes a match unique).
std::optional<uint64_t> find_start(const Decoded& d, size_t n0, size_t len, const SampleFn& fn, uint64_t lo, uint64_t hi) {
  REQUIRE(d.samples.size() / 2 >= n0 + len);
  for (uint64_t c = lo; c < hi; ++c) {
    if (!frame_is(d, n0, c, fn)) continue;
    bool all = true;
    for (size_t i = 1; i < len && all; ++i) all = frame_is(d, n0 + i, c + i, fn);
    if (all) return c;
  }
  return std::nullopt;
}

int32_t sig_dc(uint64_t, int) { return 1 << 30; }  // +0.5 full scale: 16384 in 16 bit

}  // namespace

TEST_CASE("encoder engine: AES67 -> 2 s delay + second input at -6 dB -> FLAC 48 kHz -> Icecast, bit for bit") {
  FakeIcecast server;
  const std::string kPort = "15220";
  const uint16_t rtp_port = 15220;
  const std::string group_a = "239.69.220.1", group_b = "239.69.220.2";  // same port: dispatch by group

  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig a;
  a.sdp = make_sdp("Wejście A", group_a, rtp_port);
  a.delay_s = 2.0;
  a.latency_us = 20000;
  be::InputConfig b;
  b.sdp = make_sdp("Wejście B", group_b, rtp_port);
  b.gain_db = kGainBDb;
  b.latency_us = 20000;
  st.inputs = {a, b};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/e2e.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender send_a(engine, group_a, rtp_port, sig_a);
  AesSender send_b(engine, group_b, rtp_port, sig_b);

  // Run until the station has mixed well past the 2 s delay (6.5 s of input on the media clock)
  // and the server has more than a second of the stream.
  REQUIRE(wait_for([&] { return send_a.first_ts != 0 && send_b.first_ts != 0; }, 5000));
  const uint64_t inputs_from = std::max(send_a.first_ts.load(), send_b.first_ts.load());
  const bool ran = wait_for(
      [&] {
        auto c = server.latest("/e2e.ogg");
        return c && c->bytes > 400'000 && engine.media_clock().sample_at(bp::monotonic_ns()) > inputs_from + 6 * 48000 + 24000;
      },
      30000);
  const be::EncoderStatus status = engine.status();
  auto conn = server.latest("/e2e.ogg");
  REQUIRE_MESSAGE(ran, "stream bytes at the server: " << (conn ? conn->bytes.load() : 0));
  const uint64_t now = engine.media_clock().sample_at(bp::monotonic_ns());

  // status: inputs receiving, station level, the stream on air
  REQUIRE(status.running);
  REQUIRE(status.stations.size() == 1);
  const auto& ss = status.stations[0];
  CHECK(ss.running);
  REQUIRE(ss.inputs.size() == 2);
  for (const auto& in : ss.inputs) {
    CHECK_MESSAGE(in.error.empty(), in.error);
    CHECK(in.signal);
    CHECK(in.rx.packets > 1000);
    CHECK(in.peak_db[0] > -20.0f);
  }
  CHECK(ss.inputs[0].name == "Wejście A");
  CHECK(ss.inputs[0].address == group_a + ":" + kPort);
  CHECK(ss.peak_db[0] > -20.0f);
  REQUIRE(ss.streams.size() == 1);
  CHECK(ss.streams[0].icecast.state == be::IcecastState::Streaming);
  CHECK(ss.streams[0].icecast.bytes_sent > 400'000);
  CHECK(ss.streams[0].encoder_error.empty());
  CHECK(ss.streams[0].codec_available);
  CHECK(ss.streams[0].queue_dropped_frames == 0);

  // decode the stream the server received
  const auto ogg = last_ogg_stream(server.body(*conn));
  REQUIRE(!ogg.empty());
  const Decoded dec = decode_ogg_flac(ogg);
  CHECK_FALSE(dec.error);
  CHECK(dec.sample_rate == 48000);
  CHECK(dec.channels == 2);
  CHECK(dec.bits == 16);
  const size_t frames = dec.samples.size() / 2;
  REQUIRE(frames > 48000 + 4800);

  // The last decoded second: find the media-clock sample it starts at (the noise makes the
  // match unique), then it must equal the expected mix bit for bit.
  const size_t n0 = frames - 48000;
  const int32_t* d = dec.samples.data() + n0 * 2;
  std::optional<uint64_t> start;
  for (uint64_t c = inputs_from; c < now && !start; ++c) {
    if (expected16(c, 0) != d[0] || expected16(c, 1) != d[1]) continue;
    bool all = true;
    for (size_t i = 1; i < 48000 && all; ++i) all = expected16(c + i, 0) == d[i * 2] && expected16(c + i, 1) == d[i * 2 + 1];
    if (all) start = c;
  }
  if (!start) {
    // diagnostics: how far off is it, assuming the window ends where the station is now
    size_t zeros = 0;
    for (size_t i = 0; i < 48000 * 2; ++i) zeros += d[i] == 0;
    MESSAGE("no 1 s window of the expected mix found; zero samples in the window: " << zeros);
  }
  REQUIRE(start);
  // the window lies where both inputs were already sending, A seen through its 2 s delay
  CHECK(*start >= inputs_from + kDelayFrames + 4800);
  MESSAGE("decoded second starts at media sample " << *start << ", " << (now - *start) << " frames before now");

  engine.stop();
  CHECK(wait_for([&] { return !conn->open; }, 5000));
  CHECK_FALSE(engine.status().running);
}

TEST_CASE("encoder engine: editing one stream restarts only that stream") {
  if (!be::codec_available(be::Codec::Mp3)) {
    MESSAGE("codec library for mp3 missing, skipped");
    return;
  }
  FakeIcecast server;
  server.refuse_busy = true;  // like Icecast: 403 for a second source on a mountpoint in use
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig in;
  in.sdp = make_sdp("Szum", "239.69.221.1", 15221);
  in.latency_us = 20000;
  st.inputs = {in};
  st.streams = {stream("str1", be::Codec::Mp3, 128, 44100, server.port(), "/a.mp3"),
                stream("str2", be::Codec::Flac, 0, 48000, server.port(), "/b.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, "239.69.221.1", 15221, sig_a);
  auto stream_status = [&](const std::string& id) -> std::optional<be::StreamStatus> {
    const be::EncoderStatus now = engine.status();
    if (now.stations.empty()) return std::nullopt;
    for (const auto& s : now.stations[0].streams)
      if (s.id == id) return s;
    return std::nullopt;
  };
  auto streaming = [&](const std::string& id) {
    const auto s = stream_status(id);
    return s && s->icecast.state == be::IcecastState::Streaming && s->icecast.bytes_sent > 0;
  };
  REQUIRE(wait_for([&] { return streaming("str1") && streaming("str2"); }, 10000));
  auto a1 = server.latest("/a.mp3");
  auto b1 = server.latest("/b.ogg");
  REQUIRE(a1);
  REQUIRE(b1);
  REQUIRE_MESSAGE(wait_for([&] { return a1->bytes > 1000 && b1->bytes > 1000; }, 10000),
                  "a: " << a1->bytes.load() << " bytes, b: " << b1->bytes.load() << " bytes");
  REQUIRE(wait_for([&] { return sender.first_ts != 0; }, 5000));
  const uint64_t inputs_from = sender.first_ts;
  const be::EncoderStatus before = engine.status();
  CHECK_FALSE(before.stations[0].streams[0].codec_library.empty());  // libmp3lame's path
  CHECK(before.stations[0].streams[1].codec_library.empty());        // FLAC is built in

  // str1: 128 -> 192 kb/s; str2: only its gain changes; the input: gain and delay (all live)
  cfg.stations[0].streams[0].bitrate_kbps = 192;
  cfg.stations[0].streams[1].gain_db = -3.0;
  cfg.stations[0].inputs[0].gain_db = -10.0;
  cfg.stations[0].inputs[0].delay_s = 0.5;
  // the same save also adds a station with three inputs (3 x 23 MB of delay lines to build):
  // the edited stream must not reconnect while its old source still holds the mountpoint
  be::StationConfig s2;
  s2.id = "s2";
  s2.name = "Radio Druga";
  for (int i = 0; i < 3; ++i) {
    be::InputConfig x;
    x.sdp = make_sdp("Druga " + std::to_string(i), "239.69.226." + std::to_string(i + 1), 15226);
    s2.inputs.push_back(x);
  }
  cfg.stations.push_back(s2);
  const be::EncoderConfig next = ready(cfg);
  const int64_t apply_from = bp::monotonic_ns();
  engine.apply_config(next);
  const int64_t apply_to = bp::monotonic_ns();
  const uint64_t changed_at = media_now(engine);

  // str1 comes back on a new connection without ever being refused (the old source went first)
  bool saw_error = false;
  REQUIRE(wait_for([&] {
    const auto s1 = stream_status("str1");
    saw_error = saw_error || (s1 && s1->icecast.state == be::IcecastState::Error);
    auto a2 = server.latest("/a.mp3");
    return a2 && a2->id != a1->id && a2->bytes > 1000;
  }, 10000));
  MESSAGE("apply took " << (apply_to - apply_from) / 1000 << " us; str1's new connection accepted "
          << (server.latest("/a.mp3")->accepted_ns - apply_from) / 1000 << " us after the apply began; refused " << server.refused.load());
  CHECK(server.refused == 0);
  CHECK_FALSE(saw_error);
  CHECK(stream_status("str1")->icecast.error.empty());
  CHECK(!a1->open);  // the old str1 connection was closed
  const size_t b_bytes = b1->bytes;
  CHECK(wait_for([&] { return b1->bytes > b_bytes + 1000; }, 5000));  // str2 keeps sending
  CHECK(b1->open);
  CHECK(server.latest("/b.ogg")->id == b1->id);  // on the same connection
  const be::EncoderStatus after = engine.status();
  CHECK(after.stations[0].started_ns == before.stations[0].started_ns);                // station not restarted
  CHECK(after.stations[0].streams[1].started_ns == before.stations[0].streams[1].started_ns);  // str2 neither
  CHECK(after.stations[0].streams[0].started_ns != before.stations[0].streams[0].started_ns);
  CHECK(after.stations[0].streams[0].bitrate_kbps == 192);
  CHECK_MESSAGE(after.stations[0].streams[1].icecast.reconnects == 0, "str2: " << after.stations[0].streams[1].icecast.error);
  // the input kept its socket and RxStream
  CHECK(after.stations[0].inputs[0].receiver_id == before.stations[0].inputs[0].receiver_id);
  CHECK(after.stations[0].inputs[0].rx.packets > before.stations[0].inputs[0].rx.packets);

  // the changes took effect: str2 now carries the input 0.5 s later at -10 dB, times -3 dB
  REQUIRE(wait_for([&] { return media_now(engine) > changed_at + 2 * 48000 + 24000; }, 10000));
  const Decoded dec = decode_conn(server, *b1);
  const size_t frames = dec.samples.size() / 2;
  REQUIRE(frames > 48000 * 2);
  const float g_in = float(std::pow(10.0, -10.0 / 20.0)), g_str = float(std::pow(10.0, -3.0 / 20.0));
  const SampleFn changed = [&](uint64_t t, int ch) { return pcm16(to_float(sig_a(t - 24000, ch)) * g_in * g_str); };
  const auto start = find_start(dec, frames - 48000, 48000, changed, inputs_from, media_now(engine));
  REQUIRE_MESSAGE(start, "the last second of str2 is not the input delayed 0.5 s at -13 dB");
  CHECK(*start >= changed_at);

  // disabling the station closes both connections
  cfg.stations[0].enabled = false;
  engine.apply_config(ready(cfg));
  CHECK(wait_for([&] {
    const auto a = server.latest("/a.mp3");
    return !b1->open && a && !a->open;
  }, 5000));
  const be::EncoderStatus off = engine.status();
  REQUIRE(off.stations.size() == 2);
  CHECK_FALSE(off.stations[0].running);
  CHECK(off.stations[1].running);
  CHECK(off.stations[0].streams[0].icecast.state == be::IcecastState::Idle);
}

TEST_CASE("encoder engine: deleting the first of two inputs leaves the second one as it was") {
  FakeIcecast server;
  const uint16_t port = 15223;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig a;
  a.sdp = make_sdp("A", "239.69.223.1", port);
  a.delay_s = 1.0;
  a.latency_us = 20000;
  be::InputConfig b;
  b.sdp = make_sdp("B", "239.69.223.2", port);
  b.latency_us = 20000;
  st.inputs = {a, b};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/d.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  const int base_rx = be::detail::testing::live_input_receivers();
  const int base_lines = be::detail::testing::live_delay_lines();
  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender send_a(engine, "239.69.223.1", port, sig_a);
  AesSender send_b(engine, "239.69.223.2", port, sig_b);
  REQUIRE(wait_for([&] { return send_a.first_ts != 0 && send_b.first_ts != 0; }, 5000));
  const uint64_t inputs_from = std::max(send_a.first_ts.load(), send_b.first_ts.load());
  REQUIRE(wait_for([&] {
    auto c = server.latest("/d.ogg");
    return c && c->bytes > 200'000 && media_now(engine) > inputs_from + 3 * 48000;
  }, 30000));
  auto conn = server.latest("/d.ogg");
  CHECK(be::detail::testing::live_input_receivers() == base_rx + 2);
  CHECK(be::detail::testing::live_delay_lines() == base_lines + 2);
  const be::EncoderStatus st0 = engine.status();
  const uint64_t b_receiver = st0.stations[0].inputs[1].receiver_id;
  const size_t frames_before = decode_conn(server, *conn).samples.size() / 2;
  REQUIRE(frames_before > 48000);

  cfg.stations[0].inputs.erase(cfg.stations[0].inputs.begin());  // delete A
  engine.apply_config(ready(cfg));
  const uint64_t changed_at = media_now(engine);
  // without any further API call, A's socket and its 23 MB delay line go within about a second
  CHECK(wait_for([&] {
    return be::detail::testing::live_input_receivers() == base_rx + 1 && be::detail::testing::live_delay_lines() == base_lines + 1;
  }, 2000));

  REQUIRE(wait_for([&] { return media_now(engine) > changed_at + 2 * 48000; }, 10000));
  const be::EncoderStatus st1 = engine.status();
  REQUIRE(st1.stations[0].inputs.size() == 1);
  CHECK(st1.stations[0].inputs[0].receiver_id == b_receiver);  // B kept its socket and RxStream
  CHECK(st1.stations[0].inputs[0].signal);
  CHECK(server.latest("/d.ogg")->id == conn->id);
  const Decoded dec = decode_conn(server, *conn);
  const size_t frames = dec.samples.size() / 2;

  const SampleFn both = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t - 48000, ch)) + to_float(sig_b(t, ch))); };
  const SampleFn only_b = [](uint64_t t, int ch) { return pcm16(to_float(sig_b(t, ch))); };
  const size_t n0 = frames_before - 24000;  // before the change: A (delayed 1 s) + B
  const auto t0 = find_start(dec, n0, 4800, both, inputs_from, changed_at);
  REQUIRE_MESSAGE(t0, "no window of A + B before the change");
  CHECK(*t0 >= inputs_from + 48000 + 4800);
  auto t = [&](size_t n) { return *t0 + (n - n0); };
  size_t n = n0;
  while (n < frames && frame_is(dec, n, t(n), both)) ++n;
  const size_t ab_end = n;
  CHECK(ab_end - n0 >= 4800);
  // then A fades out (at most 240 frames) and B goes on alone, bit for bit, with no gap
  size_t b_from = ab_end;
  for (size_t run = 0; b_from + run < frames && run < 16;) {
    if (frame_is(dec, b_from + run, t(b_from + run), only_b)) {
      ++run;
    } else {
      b_from += run + 1;
      run = 0;
    }
  }
  MESSAGE("A + B until frame " << ab_end << ", fade " << (b_from - ab_end) << " frames, B alone for " << (frames - b_from));
  CHECK(b_from - ab_end <= 240);
  size_t wrong = 0;
  for (size_t m = b_from; m < frames; ++m) wrong += !frame_is(dec, m, t(m), only_b);
  CHECK(wrong == 0);
  CHECK(frames - b_from >= 48000);
}

TEST_CASE("encoder engine: a new SDP on an input fades the old source out") {
  FakeIcecast server;
  const uint16_t port = 15224;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig a;
  a.sdp = make_sdp("DC", "239.69.224.1", port);
  a.delay_s = 0.5;
  a.latency_us = 20000;
  st.inputs = {a};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/e.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender dc(engine, "239.69.224.1", port, sig_dc);
  REQUIRE(wait_for([&] { return dc.first_ts != 0; }, 5000));
  REQUIRE(wait_for([&] {
    auto c = server.latest("/e.ogg");
    return c && media_now(engine) > dc.first_ts + 3 * 48000;
  }, 30000));
  auto conn = server.latest("/e.ogg");
  const uint64_t receiver = engine.status().stations[0].inputs[0].receiver_id;

  cfg.stations[0].inputs[0].sdp = make_sdp("Cisza", "239.69.224.2", port);  // nobody sends there
  engine.apply_config(ready(cfg));
  const uint64_t changed_at = media_now(engine);
  REQUIRE(wait_for([&] { return media_now(engine) > changed_at + 2 * 48000; }, 10000));
  CHECK(engine.status().stations[0].inputs[0].receiver_id != receiver);  // a new socket for the new SDP
  CHECK(server.latest("/e.ogg")->id == conn->id);

  const Decoded dec = decode_conn(server, *conn);
  const int32_t* d = dec.samples.data();
  const size_t frames = dec.samples.size() / 2;
  // the steady DC (after the 0.5 s delay filled), then the switch, then silence
  size_t steady = 0;
  for (size_t n = 0, run = 0; n < frames && !steady; ++n) {
    run = (d[n * 2] == 16384 && d[n * 2 + 1] == 16384) ? run + 1 : 0;
    if (run == 24000) steady = n + 1 - run;
  }
  REQUIRE_MESSAGE(steady, "no steady DC in the stream");
  int max_step = 0;
  size_t last_dc = steady;
  for (size_t n = steady + 1; n < frames; ++n) {
    for (int ch = 0; ch < 2; ++ch) max_step = std::max(max_step, std::abs(d[n * 2 + ch] - d[(n - 1) * 2 + ch]));
    if (d[n * 2] == 16384) last_dc = n;
  }
  size_t zeros = 0;
  for (size_t n = frames; n > 0 && d[(n - 1) * 2] == 0 && d[(n - 1) * 2 + 1] == 0; --n) ++zeros;
  MESSAGE("largest step after the DC settled: " << max_step << " LSB; silence at the end: " << zeros << " frames");
  CHECK(max_step <= 32768 / 240 + 1);  // a 5 ms ramp, never a cut
  CHECK(zeros >= 48000);               // nothing of the old source (or its delay line) afterwards
  CHECK(frames - zeros - last_dc <= 241);
}

TEST_CASE("encoder engine: a latency edit keeps the input and its 10 s of delay history") {
  FakeIcecast server;
  const uint16_t port = 15227;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig a;
  a.sdp = make_sdp("A", "239.69.227.1", port);
  a.delay_s = 10.0;
  a.latency_us = 5000;
  st.inputs = {a};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/f.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, "239.69.227.1", port, sig_a);
  REQUIRE(wait_for([&] { return sender.first_ts != 0; }, 5000));
  const uint64_t inputs_from = sender.first_ts;
  // until the 10 s delay has filled and the delayed input has been on air for a while
  REQUIRE(wait_for([&] { return server.latest("/f.ogg") && media_now(engine) > inputs_from + 12 * 48000; }, 40000));
  auto conn = server.latest("/f.ogg");
  const uint64_t receiver = engine.status().stations[0].inputs[0].receiver_id;

  cfg.stations[0].inputs[0].latency_us = 8000;  // 5 -> 8 ms
  engine.apply_config(ready(cfg));
  const uint64_t changed_at = media_now(engine);
  REQUIRE(wait_for([&] { return media_now(engine) > changed_at + 48000 + 24000; }, 10000));
  const be::EncoderStatus after = engine.status();
  CHECK(after.stations[0].inputs[0].receiver_id == receiver);  // the same socket and RxStream
  CHECK(after.stations[0].inputs[0].latency_us == 8000);
  CHECK(server.latest("/f.ogg")->id == conn->id);

  // the last 2 s of the stream, the edit in the middle: the input 10 s late, bit for bit,
  // with no hole and no step
  const Decoded dec = decode_conn(server, *conn);
  const size_t frames = dec.samples.size() / 2;
  REQUIRE(frames > 2 * 48000);
  const SampleFn delayed = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t - 480000, ch))); };
  const size_t n0 = frames - 2 * 48000;
  const auto t0 = find_start(dec, n0, 4800, delayed, inputs_from, changed_at);
  REQUIRE_MESSAGE(t0, "the stream 2 s before its end is not the input delayed by 10 s");
  size_t wrong = 0, first_wrong = 0;
  for (size_t n = n0; n < frames; ++n)
    if (!frame_is(dec, n, *t0 + (n - n0), delayed) && wrong++ == 0) first_wrong = n;
  if (wrong) MESSAGE("frames not matching around the latency edit: " << wrong << ", the first at window frame " << (first_wrong - n0));
  CHECK(wrong == 0);
  CHECK(*t0 < changed_at);                   // the window starts before the edit ...
  CHECK(*t0 + (frames - n0) > changed_at + 24000);  // ... and ends well after it
}

TEST_CASE("encoder engine: an input whose socket failed is tried again") {
  struct Restore {
    ~Restore() {
      be::detail::testing::fail_next_input_opens(0);
      be::detail::testing::set_input_retry_ms(0);
    }
  } restore;
  be::detail::testing::fail_next_input_opens(1);
  be::detail::testing::set_input_retry_ms(300);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig in;
  in.sdp = make_sdp("Szum", "239.69.225.1", 15225);
  in.latency_us = 20000;
  st.inputs = {in};
  cfg.stations = {st};
  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  const be::InputStatus first = engine.status().stations.at(0).inputs.at(0);
  CHECK(first.error.find("gniazdo odbiorcze") != std::string::npos);
  CHECK_FALSE(first.signal);
  AesSender sender(engine, "239.69.225.1", 15225, sig_a);
  CHECK(wait_for([&] {
    const auto in = engine.status().stations.at(0).inputs.at(0);
    return in.error.empty() && in.signal;
  }, 5000));
  CHECK(engine.status().stations[0].inputs[0].receiver_id != first.receiver_id);
}

TEST_CASE("encoder engine: the automatic network card is detected again while running") {
  // At boot the card may have no address yet (or an APIPA one): the engine looks again about
  // every 2 s and moves inputs (and PTP) to the card once it is there. Loopback only: the
  // "detected" cards are 127.0.0.2 (boot) and 127.0.0.1.
  struct Detected {
    std::mutex m;
    std::string ip = "127.0.0.2";
    std::string get() {
      std::lock_guard l(m);
      return ip;
    }
    void set(std::string v) {
      std::lock_guard l(m);
      ip = std::move(v);
    }
  };
  static Detected detected;
  detected.set("127.0.0.2");
  struct Restore {
    ~Restore() { be::detail::testing::set_default_interface_hook({}); }
  } restore;
  be::detail::testing::set_default_interface_hook([] { return detected.get(); });

  FakeIcecast server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = "";  // automatic
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig in;
  in.sdp = make_sdp("A", "239.69.231.1", 15231);
  in.latency_us = 20000;
  st.inputs = {in};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/g.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  CHECK(engine.status().interface_ip == "127.0.0.2");
  REQUIRE(wait_for([&] { return server.latest("/g.ogg") != nullptr; }, 10000));
  auto conn = server.latest("/g.ogg");
  const uint64_t receiver = engine.status().stations.at(0).inputs.at(0).receiver_id;

  // no card found for a while: everything stays as it is
  detected.set("");
  bp::sleep_ns(2'500'000'000);
  CHECK(engine.status().interface_ip == "127.0.0.2");
  CHECK(engine.status().stations[0].inputs[0].receiver_id == receiver);

  detected.set(kLoopback);
  AesSender sender(engine, "239.69.231.1", 15231, sig_a);
  CHECK(wait_for([&] { return engine.status().interface_ip == kLoopback; }, 5000));
  CHECK(wait_for([&] {
    const auto s = engine.status().stations.at(0).inputs.at(0);
    return s.receiver_id != receiver && s.error.empty() && s.signal;
  }, 5000));
  CHECK(engine.config().interface_ip.empty());  // still automatic
  CHECK(server.latest("/g.ogg")->id == conn->id);  // the stream kept its connection
}

TEST_CASE("encoder engine: old receivers are freed off the network thread") {
  // Closing a socket (IGMP leave) and freeing its rings must not run on the real-time network
  // thread, even when the network thread held the last receive set that had them.
  const int base_freed = be::detail::testing::input_receivers_freed_on_rx_thread();
  const int base_rx = be::detail::testing::live_input_receivers();
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig in;
  in.sdp = make_sdp("A", "239.69.232.1", 15232);
  in.latency_us = 20000;
  st.inputs = {in};
  cfg.stations = {st};
  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  for (int i = 0; i < 30; ++i) {
    cfg.stations[0].inputs[0].sdp = make_sdp("A", "239.69.232." + std::to_string(i % 3 + 1), 15232);
    engine.apply_config(ready(cfg));
    bp::sleep_ns(40'000'000);
  }
  // every replaced receiver goes once it has faded out and stopped lingering
  CHECK(wait_for([&] { return be::detail::testing::live_input_receivers() == base_rx + 1; }, 5000));
  engine.stop();
  CHECK(be::detail::testing::live_input_receivers() == base_rx);
  CHECK(be::detail::testing::input_receivers_freed_on_rx_thread() == base_freed);
}

TEST_CASE("encoder engine: a stream whose codec library is missing says so and runs nothing") {
  struct RestoreDefault {
    ~RestoreDefault() { be::set_codec_library_dirs({}); }  // back to the executable directory
  } restore;
  be::set_codec_library_dirs({std::string(BAM_TEST_DATA) + "/no-codecs-here"});
  REQUIRE_FALSE(be::codec_available(be::Codec::Mp3));

  FakeIcecast server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Test";
  be::InputConfig in;
  in.sdp = make_sdp("Szum", "239.69.222.1", 15222);
  in.latency_us = 20000;
  st.inputs = {in};
  st.streams = {stream("str1", be::Codec::Mp3, 128, 44100, server.port(), "/a.mp3"),
                stream("str2", be::Codec::Flac, 0, 48000, server.port(), "/b.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, "239.69.222.1", 15222, sig_a);
  REQUIRE(wait_for([&] {
    const auto b = server.latest("/b.ogg");
    return b && b->bytes > 10000;
  }, 10000));
  bp::sleep_ns(6'000'000'000);  // longer than the 5 s queue: a fed but idle stream would drop
  const be::EncoderStatus s = engine.status();
  const auto& mp3 = s.stations.at(0).streams.at(0);
  CHECK_FALSE(mp3.codec_available);
  CHECK(mp3.codec_library.empty());
  CHECK(mp3.encoder_error.find("niedostępny") != std::string::npos);
  CHECK(mp3.icecast.state == be::IcecastState::Idle);
  CHECK(mp3.queue_dropped_frames == 0);  // not fed
  CHECK(server.latest("/a.mp3") == nullptr);  // never connected
  CHECK(s.stations[0].streams[1].icecast.state == be::IcecastState::Streaming);
}

TEST_CASE("encoder engine: the stream queue keeps the newest frames and counts what it drops") {
  be::detail::AudioQueue q(8);
  auto block = [](float first, size_t frames) {
    std::vector<float> v(frames * 2);
    for (size_t f = 0; f < frames; ++f) v[f * 2] = v[f * 2 + 1] = first + float(f);
    return v;
  };
  std::vector<float> out(16 * 2);
  CHECK(q.pop(out.data(), 16, 0) == 0);  // empty: nothing, no wait
  q.push(block(0, 5).data(), 5);
  q.push(block(5, 5).data(), 5);  // 10 > 8: the 2 oldest frames go
  CHECK(q.dropped_frames() == 2);
  REQUIRE(q.pop(out.data(), 3, 0) == 3);
  CHECK(out[0] == 2.0f);
  CHECK(out[5] == 4.0f);
  q.push(block(10, 3).data(), 3);  // wraps around the ring end
  REQUIRE(q.pop(out.data(), 16, 0) == 8);
  for (size_t f = 0; f < 8; ++f) {
    CHECK(out[f * 2] == float(5 + f));
    CHECK(out[f * 2 + 1] == float(5 + f));
  }
  q.push(block(100, 20).data(), 20);  // larger than the queue: only the newest 8 stay
  CHECK(q.dropped_frames() == 2 + 12);
  REQUIRE(q.pop(out.data(), 16, 0) == 8);
  CHECK(out[0] == 112.0f);
  CHECK(out[14] == 119.0f);
  // a waiting pop returns once woken
  std::thread waker([&] {
    bp::sleep_ns(50'000'000);
    q.wake();
  });
  const int64_t t0 = bp::monotonic_ns();
  CHECK(q.pop(out.data(), 16, 10000) == 0);
  CHECK(bp::monotonic_ns() - t0 < 5'000'000'000);
  waker.join();
  CHECK(be::detail::StreamWorker::kQueueFrames == 5 * 48000);  // spec 4.4: 5 s
}

TEST_CASE("encoder engine: with positions the queue never pops across a jump and keeps them across drops") {
  be::detail::AudioQueue q(8);
  std::vector<float> in(20 * 2, 0.0f), out(16 * 2);
  uint64_t pos = 0;
  q.push(in.data(), 3, 1000);
  q.push(in.data(), 3, 1003);  // follows on
  q.push(in.data(), 2, 5000);  // a jump
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 6);
  CHECK(pos == 1000);
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 2);
  CHECK(pos == 5000);
  q.push(in.data(), 4, 200);
  q.push(in.data(), 4, 300);
  q.push(in.data(), 3, 204);  // 11 > 8: the 3 oldest (200..202) go
  CHECK(q.dropped_frames() == 3);
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 1);
  CHECK(pos == 203);
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 4);
  CHECK(pos == 300);
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 3);
  CHECK(pos == 204);
  q.push(in.data(), 2, 10);
  q.push(in.data(), 20, 50);  // larger than the queue: only 62..69 stay
  CHECK(q.dropped_frames() == 3 + 12 + 2);
  REQUIRE(q.pop(out.data(), 16, 0, &pos) == 8);
  CHECK(pos == 62);
  // more jumps waiting than it keeps: the frames before the oldest one go
  be::detail::AudioQueue many(100);
  for (uint64_t k = 0; k < 40; ++k) many.push(in.data(), 1, k * 10);
  const uint64_t dropped = many.dropped_frames();
  CHECK(dropped > 0);
  for (uint64_t k = dropped; k < 40; ++k) {
    REQUIRE(many.pop(out.data(), 16, 0, &pos) == 1);
    CHECK(pos == k * 10);
  }
}

namespace {

// A BounceAES Master engine on 127.0.0.1 as the PTP master, on a domain nothing else uses.
struct LoopbackPtpMaster {
  std::string suffix = std::to_string(bp::current_pid()) + "." + std::to_string(bp::monotonic_ns() % 100000);
  bam::EngineOptions opts;
  std::unique_ptr<bam::Engine> engine;
  explicit LoopbackPtpMaster(int domain) {
    opts.config_path = "bam_enc_ptp_" + suffix + ".json";
    opts.shm_name = "bamtest.encptp." + suffix;
    opts.event_name = "bamtest.encptpev." + suffix;
    opts.enable_sap = false;
    auto cfg = bam::default_config();
    cfg.interface_ip = kLoopback;
    cfg.station_name = "PTP";
    cfg.ptp_domain = domain;
    cfg.ptp_role = bam::PtpRole::Preferred;
    std::ofstream(opts.config_path) << bam::config_to_json(cfg);
    engine = std::make_unique<bam::Engine>(opts);
  }
  ~LoopbackPtpMaster() {
    engine->stop();
    std::remove(opts.config_path.c_str());
    std::remove((opts.config_path + ".v1.bak").c_str());
    bp::SharedMemory::remove(opts.shm_name);
    bp::NamedEvent::remove(opts.event_name);
  }
};

}  // namespace

TEST_CASE("encoder engine: the PTP slave follows a master on loopback") {
  constexpr int kDomain = 87;
  LoopbackPtpMaster master(kDomain);
  std::string err;
  REQUIRE_MESSAGE(master.engine->start(&err), err);

  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = kDomain;
  be::EncoderEngineOptions opts;  // PTP on (the default), free-running 10 s off the master's time
  opts.free_run_offset_ns = 10'000'000'000;
  be::EncoderEngine engine(opts);
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  CHECK(engine.status().ptp_free_run);  // nothing followed yet

  const bool locked = wait_for(
      [&] {
        const auto st = engine.status();
        return st.ptp.state == bam::PtpState::Locked && !st.ptp_free_run;
      },
      40000);
  const be::EncoderStatus st = engine.status();
  REQUIRE_MESSAGE(locked, "state " << int(st.ptp.state) << ", error: " << st.ptp_error);
  CHECK(st.ptp_enabled);
  CHECK(st.ptp_error.empty());
  CHECK(st.ptp.has_master);
  CHECK(st.ptp.domain == kDomain);
  CHECK(st.ptp.grandmaster == master.engine->status().ptp.grandmaster);
  CHECK(std::llabs(st.ptp.offset_ns) < 1'000'000);
  CHECK_FALSE(st.ptp_free_run);  // free-run: not locked to a master right now
  // the media clock now follows the master's (10 s away before): "now" is the same sample within 1 ms
  const bam::MediaClock mine = engine.media_clock();
  std::optional<bp::SharedMemory> shm = bp::SharedMemory::open(master.opts.shm_name, bam::ShmLayout::total_bytes(), &err);
  REQUIRE_MESSAGE(shm, err);
  uint64_t generation = 0;
  const bam::MediaClock theirs = bam::ShmView(shm->data()).read_clock(&generation);
  const int64_t now = bp::monotonic_ns();
  const int64_t diff = int64_t(mine.sample_at(now)) - int64_t(theirs.sample_at(now));
  CHECK(std::llabs(diff) <= 48);
  engine.stop();
}


namespace {

// A PTP node of the test (a core PtpPort on the loopback group, driven like the encoder's own PTP
// thread) that also records every PTP message it hears from anybody else. It stands in for a
// hardware master or slave and for a capture of what the encoder transmits. 127.0.0.1 only.
struct PtpNode {
  struct Heard {
    bam::PtpMsgType type;
    bam::ClockIdentity source;
    uint8_t priority1 = 0, priority2 = 0;  // Announce only
  };
  bam::ClockIdentity id;
  std::atomic<bool> run{true};
  mutable std::mutex m;
  std::vector<Heard> heard;
  bam::PtpStatus status;
  std::string error;
  std::thread thread;

  PtpNode(uint8_t domain, bam::PtpLocal local, uint8_t id_last) {
    id.bytes = {0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x77, 0x00, id_last};
    thread = std::thread([this, domain, local] { loop(domain, local); });
  }
  ~PtpNode() {
    run = false;
    if (thread.joinable()) thread.join();
  }
  static bam::PtpLocal local_of(bam::PtpRole role, int priority1) {
    bam::PtpLocal l;
    l.role = role;
    l.announce.priority1 = static_cast<uint8_t>(priority1);
    l.announce.priority2 = 128;
    return l;
  }
  bam::PtpStatus current() const {
    std::lock_guard lock(m);
    return status;
  }
  // The messages heard that were not sent by this node.
  std::vector<Heard> from_others() const {
    std::lock_guard lock(m);
    std::vector<Heard> out;
    for (const Heard& h : heard)
      if (!(h.source == id)) out.push_back(h);
    return out;
  }
  size_t count(bam::PtpMsgType type) const {
    size_t n = 0;
    for (const Heard& h : from_others()) n += h.type == type;
    return n;
  }
  size_t others_except_delay_req() const {
    size_t n = 0;
    for (const Heard& h : from_others()) n += h.type != bam::PtpMsgType::DelayReq;
    return n;
  }
  void clear() {
    std::lock_guard lock(m);
    heard.clear();
  }

 private:
  void loop(uint8_t domain, bam::PtpLocal local) {
    std::string err;
    auto ev = bp::UdpSocket::open(bam::kPtpEventPort, &err);
    auto gen = ev ? bp::UdpSocket::open(bam::kPtpGeneralPort, &err) : std::nullopt;
    if (ev && gen && (!ev->join(bam::kPtpGroup, kLoopback, "", &err) || !gen->join(bam::kPtpGroup, kLoopback, "", &err))) ev.reset();
    // Send only via loopback: if that cannot be set, send nothing (never the default card).
    if (ev && gen && (!ev->set_multicast_out(kLoopback, 1, true) || !gen->set_multicast_out(kLoopback, 1, true))) {
      err = "set_multicast_out(127.0.0.1) failed";
      ev.reset();
    }
    if (!ev || !gen) {
      std::lock_guard lock(m);
      error = err;
      return;
    }
    bam::MediaClock clock;
    clock.set_mapping(bp::monotonic_ns(), bp::realtime_ns() + 37LL * 1'000'000'000, 1.0);
    bam::PtpPort port(domain, id, clock, local);
    std::vector<bp::UdpSocket*> socks = {&*ev, &*gen};
    std::vector<uint8_t> ready_flags, buf(1500);
    while (run) {
      bp::wait_readable(socks, 10, ready_flags);
      for (size_t i = 0; i < socks.size(); ++i) {
        if (!ready_flags[i]) continue;
        int n;
        while ((n = socks[i]->recv(buf, nullptr)) >= 0) {
          const auto bytes = std::span<const uint8_t>(buf.data(), static_cast<size_t>(n));
          port.on_message(bytes, bp::monotonic_ns());
          if (const auto msg = bam::parse_ptp(bytes); msg && msg->header.domain == domain) {
            std::lock_guard lock(m);
            heard.push_back({msg->header.type, msg->header.source.clock, msg->announce.priority1, msg->announce.priority2});
          }
        }
      }
      const int64_t now = bp::monotonic_ns();
      for (auto& out : port.poll_master(now)) {
        auto& sock = out.event_port ? *ev : *gen;
        const int64_t t1 = bp::monotonic_ns();
        sock.send_to(out.bytes, bam::kPtpGroup, out.event_port ? bam::kPtpEventPort : bam::kPtpGeneralPort);
        if (out.needs_tx_time) port.on_sync_sent(out.sync_seq, t1);
      }
      if (auto req = port.poll_delay_req(now)) {
        const int64_t t3 = bp::monotonic_ns();
        ev->send_to(*req, bam::kPtpGroup, bam::kPtpEventPort);
        port.on_delay_req_sent(t3);
      }
      port.tick(now);
      std::lock_guard lock(m);
      status = port.status();
    }
  }
};

be::EncoderConfig ptp_config(int domain, bam::PtpRole role, int priority1 = 100) {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = domain;
  cfg.ptp_role = role;
  cfg.ptp_priority1 = priority1;
  return cfg;
}

}  // namespace

TEST_CASE("encoder engine: in role preferred the encoder becomes the PTP master and a core slave locks to it") {
  constexpr int kDomain = 91;
  be::EncoderEngine engine{be::EncoderEngineOptions{}};  // PTP on
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(ptp_config(kDomain, bam::PtpRole::Preferred)), &err), err);
  PtpNode slave(kDomain, PtpNode::local_of(bam::PtpRole::Slave, 128), 1);
  REQUIRE(wait_for([&] { return engine.status().ptp_master_self; }, 15000));  // 3 s to qualify
  be::EncoderStatus st = engine.status();
  CHECK(st.ptp.state == bam::PtpState::Master);
  CHECK(st.ptp_role == bam::PtpRole::Preferred);
  CHECK(st.ptp_priority1 == 100);
  CHECK(st.ptp_priority2 == 128);
  CHECK(st.ptp.has_master);
  CHECK_FALSE(st.ptp_free_run);  // its own clock is the network clock
  CHECK(st.ptp_error.empty());

  const bool locked = wait_for([&] { return slave.current().state == bam::PtpState::Locked; }, 40000);
  const bam::PtpStatus ss = slave.current();
  REQUIRE_MESSAGE(locked, "slave state " << int(ss.state) << ", error: " << slave.error);
  st = engine.status();
  CHECK(ss.has_master);
  CHECK(ss.grandmaster == st.ptp.grandmaster);
  CHECK(std::llabs(ss.offset_ns) < 1'000'000);
  // the whole master side was on the wire
  CHECK(slave.count(bam::PtpMsgType::Announce) > 0);
  CHECK(slave.count(bam::PtpMsgType::Sync) > 0);
  CHECK(slave.count(bam::PtpMsgType::FollowUp) > 0);
  CHECK(slave.count(bam::PtpMsgType::DelayResp) > 0);
  CHECK(slave.count(bam::PtpMsgType::DelayReq) == 0);  // the master never asks
  for (const auto& h : slave.from_others())
    if (h.type == bam::PtpMsgType::Announce) {
      CHECK(h.priority1 == 100);
      CHECK(h.priority2 == 128);
      CHECK(h.source == st.ptp.grandmaster);
    }
  CHECK(st.ptp_master_self);
}

TEST_CASE("encoder engine: in role slave the encoder follows a master and transmits nothing but Delay_Req") {
  constexpr int kDomain = 92;
  PtpNode master(kDomain, PtpNode::local_of(bam::PtpRole::Preferred, 100), 2);
  be::EncoderConfig cfg = be::default_encoder_config();  // role slave is the default
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = kDomain;
  REQUIRE(cfg.ptp_role == bam::PtpRole::Slave);
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  REQUIRE(wait_for([&] { return engine.status().ptp.state == bam::PtpState::Locked; }, 40000));
  CHECK(engine.status().ptp.grandmaster == master.id);
  CHECK_FALSE(engine.status().ptp_master_self);
  CHECK(engine.status().ptp_role == bam::PtpRole::Slave);
  master.clear();
  bp::sleep_ns(5'000'000'000);
  CHECK(master.count(bam::PtpMsgType::DelayReq) > 0);  // it does measure the path
  CHECK(master.others_except_delay_req() == 0);        // and sends no Announce, Sync, Follow_Up or Delay_Resp
}

TEST_CASE("encoder engine: with no master in role slave the encoder sends nothing at all") {
  constexpr int kDomain = 94;
  PtpNode sniffer(kDomain, PtpNode::local_of(bam::PtpRole::Slave, 128), 3);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = kDomain;
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  bp::sleep_ns(5'000'000'000);
  CHECK(sniffer.from_others().empty());
  CHECK_FALSE(engine.status().ptp_master_self);
  CHECK(engine.status().ptp_free_run);
}

TEST_CASE("encoder engine: the PTP role and priorities change live and the encoder keeps its clock identity") {
  constexpr int kDomain = 93;
  PtpNode sniffer(kDomain, PtpNode::local_of(bam::PtpRole::Slave, 128), 4);
  be::EncoderConfig cfg = ptp_config(kDomain, bam::PtpRole::Slave);
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  bp::sleep_ns(3'500'000'000);
  CHECK(sniffer.from_others().empty());  // slave, nobody to follow: silent

  // slave -> preferred
  cfg.ptp_role = bam::PtpRole::Preferred;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return engine.status().ptp_master_self; }, 15000));
  CHECK(engine.status().ptp_role == bam::PtpRole::Preferred);
  REQUIRE(wait_for([&] { return sniffer.count(bam::PtpMsgType::Announce) > 0 && sniffer.count(bam::PtpMsgType::Sync) > 0; }, 3000));
  const bam::ClockIdentity identity = engine.status().ptp.grandmaster;
  CHECK_FALSE(identity.is_zero());

  // the announced priorities follow a live edit
  cfg.ptp_priority1 = 90;
  cfg.ptp_priority2 = 33;
  engine.apply_config(ready(cfg));
  sniffer.clear();
  REQUIRE(wait_for(
      [&] {
        for (const auto& h : sniffer.from_others())
          if (h.type == bam::PtpMsgType::Announce && h.priority1 == 90 && h.priority2 == 33) return true;
        return false;
      },
      4000));
  CHECK(engine.status().ptp_priority1 == 90);
  CHECK(engine.status().ptp_master_self);  // still the master, no restart of the role

  // preferred -> slave: the encoder stops being the master and transmits nothing
  cfg.ptp_role = bam::PtpRole::Slave;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return !engine.status().ptp_master_self; }, 3000));
  CHECK(engine.status().ptp_role == bam::PtpRole::Slave);
  bp::sleep_ns(1'200'000'000);  // anything already in flight
  sniffer.clear();
  bp::sleep_ns(3'000'000'000);
  CHECK(sniffer.from_others().empty());

  // and back: the same clock identity, so no rebuild of the PTP client happened
  cfg.ptp_role = bam::PtpRole::Auto;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return engine.status().ptp_master_self; }, 15000));
  CHECK(engine.status().ptp_role == bam::PtpRole::Auto);
  CHECK(engine.status().ptp.grandmaster == identity);
}

namespace {
size_t ptp_role_log_lines() {
  size_t n = 0;
  for (const bam::LogEntry& e : bam::Logger::instance().recent(500))
    if (e.message.rfind("PTP: rola ", 0) == 0) ++n;
  return n;
}
}  // namespace

TEST_CASE("encoder engine: a save that leaves the PTP role and priorities alone does not touch the PTP port") {
  constexpr int kDomain = 97;
  be::EncoderConfig cfg = ptp_config(kDomain, bam::PtpRole::Auto, 250);
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(cfg), &err), err);
  bp::sleep_ns(500'000'000);
  const size_t before = ptp_role_log_lines();

  // saves that change something else (the meter reference): no role line, so the port was told nothing
  cfg.meter_reference_dbfs = -16;
  engine.apply_config(ready(cfg));
  cfg.meter_reference_dbfs = -14;
  engine.apply_config(ready(cfg));
  bp::sleep_ns(500'000'000);
  CHECK(ptp_role_log_lines() == before);

  // a real change goes through once
  cfg.ptp_priority2 = 77;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return ptp_role_log_lines() == before + 1; }, 3000));
  bp::sleep_ns(300'000'000);
  CHECK(ptp_role_log_lines() == before + 1);
  CHECK(engine.status().ptp_priority2 == 77);
}

TEST_CASE("encoder engine: in role slave even priority 1 = 0 sends only Delay_Req next to a weaker master") {
  constexpr int kDomain = 98;
  PtpNode master(kDomain, PtpNode::local_of(bam::PtpRole::Preferred, 250), 6);  // weaker than the encoder's 0 on paper
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(ptp_config(kDomain, bam::PtpRole::Slave, 0)), &err), err);
  REQUIRE(wait_for([&] { return engine.status().ptp.state == bam::PtpState::Locked; }, 40000));
  CHECK(engine.status().ptp.grandmaster == master.id);  // the role decides, not the priority
  CHECK_FALSE(engine.status().ptp_master_self);
  master.clear();
  bp::sleep_ns(5'000'000'000);  // longer than the 3 s an own dataset would need to qualify
  CHECK_FALSE(engine.status().ptp_master_self);
  CHECK(engine.status().ptp.grandmaster == master.id);
  CHECK(master.count(bam::PtpMsgType::DelayReq) > 0);
  CHECK(master.count(bam::PtpMsgType::Announce) == 0);
  CHECK(master.count(bam::PtpMsgType::Sync) == 0);
  CHECK(master.count(bam::PtpMsgType::FollowUp) == 0);
  CHECK(master.others_except_delay_req() == 0);
}

TEST_CASE("encoder engine: an encoder with a worse priority than the network master stays a slave") {
  constexpr int kDomain = 95;
  PtpNode hard(kDomain, PtpNode::local_of(bam::PtpRole::Preferred, 100), 5);  // the studio master, already running
  REQUIRE(wait_for([&] { return hard.current().state == bam::PtpState::Master; }, 15000));
  hard.clear();
  be::EncoderEngine engine{be::EncoderEngineOptions{}};
  std::string err;
  REQUIRE_MESSAGE(engine.start(ready(ptp_config(kDomain, bam::PtpRole::Auto, 250)), &err), err);  // 250 > 100
  REQUIRE(wait_for([&] { return engine.status().ptp.state == bam::PtpState::Locked; }, 40000));
  bp::sleep_ns(4'000'000'000);  // longer than the 3 s an own dataset must be the best
  CHECK_FALSE(engine.status().ptp_master_self);
  CHECK(engine.status().ptp.state == bam::PtpState::Locked);
  CHECK(engine.status().ptp.grandmaster == hard.id);
  CHECK(hard.others_except_delay_req() == 0);
}

#ifdef BAM_FAKE_STEREOTOOL_PATH

// ---- Stereo Tool processing (the fake library: output = input delayed by `latency` x `gain`) ----

namespace {

namespace fs = std::filesystem;
using fake_st::fake;
using fake_st::UseFake;

constexpr const char* kKey1 = "<FAKE-LICENCE-KEY-0001>";  // test keys only, never a real one
constexpr const char* kKey2 = "<FAKE-LICENCE-KEY-0002>";

std::string fake_preset(double gain, int latency) {
  char buf[96];
  std::snprintf(buf, sizeof buf, "[FakeStereoTool]\ngain=%.9g\nlatency=%d\n", gain, latency);
  return buf;
}

// The stereotool folder of a test engine.
struct StDir {
  std::string path;
  explicit StDir(const std::string& tag) {
    path = (fs::temp_directory_path() / ("bam_enc_st_" + tag + "_" + std::to_string(bp::current_pid()))).string();
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  ~StDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  StDir(const StDir&) = delete;
  StDir& operator=(const StDir&) = delete;
  std::string presets() const { return (fs::path(path) / "presets").string(); }
};

be::EncoderEngineOptions st_options(const StDir& d) {
  be::EncoderEngineOptions o = no_ptp();
  o.stereotool_dir = d.path;
  return o;
}

be::ProcessingConfig processing(const std::string& preset, const std::string& key = kKey1) {
  be::ProcessingConfig p;
  p.enabled = true;
  p.sources.aes67 = true;  // a config built in code: "processing.enabled" alone processes nothing (1.4)
  p.preset = preset;
  p.license_key = key;
  return p;
}

be::StationConfig station(const std::string& id, const std::string& name) {
  be::StationConfig st;
  st.id = id;
  st.name = name;
  return st;
}

be::ProcessingStatus processing_of(const be::EncoderEngine& e, const std::string& id) {
  for (const auto& st : e.status().stations)
    if (st.id == id) return st.processing;
  FAIL("no station " << id);
  return {};
}

bool processing_running(const be::EncoderEngine& e, const std::string& id, int timeout_ms = 10000) {
  return wait_for([&] { return processing_of(e, id).state == be::ProcessingState::Running; }, timeout_ms);
}

// Log lines (of the last 500) that contain `what`.
size_t log_lines_with(const std::string& what) {
  size_t n = 0;
  for (const auto& e : bam::Logger::instance().recent())
    if (e.message.find(what) != std::string::npos) ++n;
  return n;
}

bool logged(const std::string& what) { return log_lines_with(what) > 0; }

// The longest run of frames, after the first one above `limit`, with both sides within ±limit.
size_t longest_quiet(const Decoded& d, int limit) {
  const size_t frames = d.samples.size() / 2;
  auto quiet = [&](size_t n) { return std::abs(d.samples[n * 2]) <= limit && std::abs(d.samples[n * 2 + 1]) <= limit; };
  size_t n = 0;
  while (n < frames && quiet(n)) ++n;
  size_t longest = 0, run = 0;
  for (; n < frames; ++n) {
    run = quiet(n) ? run + 1 : 0;
    longest = std::max(longest, run);
  }
  return longest;
}

// Delays apply_config right after a processing worker is built (as a slow log line would).
struct SlowBuild {
  explicit SlowBuild(int64_t ns) {
    be::detail::testing::set_processing_built_hook([ns] { bp::sleep_ns(ns); });
  }
  ~SlowBuild() { be::detail::testing::set_processing_built_hook({}); }
  SlowBuild(const SlowBuild&) = delete;
  SlowBuild& operator=(const SlowBuild&) = delete;
};

// Walks decoded frames from n0 (media sample t0) to the end: each frame must be `dry`, `proc`
// (= dry x gain in float) or a frame of a 240-frame crossfade between them computed as the
// worker does, with no frame skipped or repeated. Returns the mismatches; `switches` counts the
// crossfades.
size_t walk_path(const Decoded& d, size_t n0, uint64_t t0, float gain, int32_t (*sig)(uint64_t, int), size_t* switches) {
  const size_t frames = d.samples.size() / 2;
  auto x = [&](uint64_t t, int ch) { return to_float(sig(t, ch)); };
  auto dry = [&](uint64_t t, int ch) { return pcm16(x(t, ch)); };
  auto proc = [&](uint64_t t, int ch) { return pcm16(x(t, ch) * gain); };
  auto fade = [&](uint64_t t, int ch, uint32_t k, bool to_proc) {
    const double from = to_proc ? 0.0 : 1.0, target = to_proc ? 1.0 : 0.0;
    const uint32_t left = be::kRampFrames - k;
    const double a = left == 0 ? target : target + (from - target) * (double(left) / be::kRampFrames);
    return pcm16(static_cast<float>(a * double(x(t, ch) * gain) + (1.0 - a) * double(x(t, ch))));
  };
  auto is = [&](size_t n, auto&& fn) { return d.samples[n * 2] == fn(t0 + (n - n0), 0) && d.samples[n * 2 + 1] == fn(t0 + (n - n0), 1); };
  bool processed = false;
  size_t bad = 0;
  *switches = 0;
  for (size_t n = n0; n < frames;) {
    if (processed ? is(n, proc) : is(n, dry)) {
      ++n;
      continue;
    }
    const bool to = !processed;
    if (is(n, [&](uint64_t t, int ch) { return fade(t, ch, 1, to); })) {
      ++*switches;
      for (uint32_t k = 1; k <= be::kRampFrames && n < frames; ++k, ++n)
        bad += !is(n, [&](uint64_t t, int ch) { return fade(t, ch, k, to); });
      processed = to;
      continue;
    }
    ++bad;
    ++n;
  }
  return bad;
}

}  // namespace

TEST_CASE("encoder engine: a new processing worker passes on its first block (switch on, new instance)") {
  UseFake use;
  StDir dir("first");
  FakeIcecast server;
  const uint16_t port = 15243;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig s1 = station("s1", "Radio Pierwszy Blok");
  be::InputConfig in;
  in.sdp = make_sdp("A", "239.69.243.1", port);
  in.latency_us = 20000;
  s1.inputs = {in};
  s1.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/f.ogg")};
  s1.processing = processing("Half.sts");
  s1.processing.enabled = false;
  cfg.stations = {s1};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Half.sts", fake_preset(0.5, 512)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, "239.69.243.1", port, sig_a);
  REQUIRE(wait_for([&] { return sender.first_ts != 0; }, 5000));
  const uint64_t inputs_from = sender.first_ts;
  auto on_air_for = [&](uint64_t frames) {
    const uint64_t from = media_now(engine);
    REQUIRE(wait_for([&] { return media_now(engine) > from + frames; }, 20000));
  };
  on_air_for(48000 + 24000);
  auto conn = server.latest("/f.ogg");
  REQUIRE(conn);
  const size_t before = decode_conn(server, *conn).samples.size() / 2;
  REQUIRE(before > 24000);

  SlowBuild slow(5'000'000);  // like one slow log line: the worker's output thread is waiting for audio before it gets its streams
  cfg.stations[0].processing.enabled = true;
  engine.apply_config(ready(cfg));
  REQUIRE(processing_running(engine, "s1"));
  on_air_for(48000);
  // every frame from before the switch to the end: the input, then (crossfaded) the input at -6 dB
  const Decoded dec = decode_conn(server, *conn);
  const size_t n0 = before - 9600;
  const SampleFn dry = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t, ch))); };
  const auto t0 = find_start(dec, n0, 4800, dry, inputs_from, media_now(engine));
  REQUIRE_MESSAGE(t0, "no window of the unprocessed input before the switch");
  size_t switches = 0;
  const size_t bad = walk_path(dec, n0, *t0, 0.5f, sig_a, &switches);
  CHECK_MESSAGE(bad == 0, "frames not on the path (a lost or repeated block): " << bad);
  CHECK(switches == 1);
  CHECK(server.latest("/f.ogg")->id == conn->id);
}

TEST_CASE("encoder engine: a station through Stereo Tool, bit for bit; a preset change and switching it off and on never silence it") {
  UseFake use;
  StDir dir("e2e");
  FakeIcecast server;
  const uint16_t rtp_port = 15240;
  const std::string group_a = "239.69.240.1", group_b = "239.69.240.2";
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig s1 = station("s1", "Radio Processing");
  be::InputConfig a;
  a.sdp = make_sdp("A", group_a, rtp_port);
  a.latency_us = 20000;
  s1.inputs = {a};
  s1.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/p.ogg")};
  s1.processing = processing("Fake -6 dB.sts");
  be::StationConfig s2 = station("s2", "Radio Czysta");  // no processing: the 1.0 path
  be::InputConfig b;
  b.sdp = make_sdp("B", group_b, rtp_port);
  b.latency_us = 20000;
  s2.inputs = {b};
  s2.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/c.ogg")};
  cfg.stations = {s1, s2};
  cfg = ready(cfg);

  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Fake -6 dB.sts", fake_preset(0.5, 512)).ok());  // before the first start too
  REQUIRE(engine.put_preset("Fake -12 dB.sts", fake_preset(0.25, 1024)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender send_a(engine, group_a, rtp_port, sig_a);
  AesSender send_b(engine, group_b, rtp_port, sig_b);
  REQUIRE(wait_for([&] { return send_a.first_ts != 0 && send_b.first_ts != 0; }, 5000));
  const uint64_t inputs_from = std::max(send_a.first_ts.load(), send_b.first_ts.load());

  const SampleFn proc6 = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t, ch)) * 0.5f); };
  const SampleFn proc12 = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t, ch)) * 0.25f); };
  const SampleFn dry = [](uint64_t t, int ch) { return pcm16(to_float(sig_a(t, ch))); };
  const SampleFn clean_b = [](uint64_t t, int ch) { return pcm16(to_float(sig_b(t, ch))); };
  // the last `len` frames a connection carries are `fn` bit for bit (somewhere on the media clock)
  auto tail_is = [&](FakeIcecast::Conn& c, const SampleFn& fn, size_t len) {
    const Decoded d = decode_conn(server, c);
    const size_t frames = d.samples.size() / 2;
    REQUIRE(frames >= len);
    return find_start(d, frames - len, len, fn, inputs_from, media_now(engine)).has_value();
  };
  auto on_air_for = [&](uint64_t frames) {
    const uint64_t from = media_now(engine);
    REQUIRE(wait_for([&] { return media_now(engine) > from + frames; }, 20000));
  };

  REQUIRE(processing_running(engine, "s1"));
  on_air_for(2 * 48000);
  auto conn_p = server.latest("/p.ogg");
  auto conn_c = server.latest("/c.ogg");
  REQUIRE(conn_p);
  REQUIRE(conn_c);
  const be::EncoderStatus st = engine.status();
  const be::ProcessingStatus& ps = st.stations.at(0).processing;
  CHECK(ps.state == be::ProcessingState::Running);
  CHECK(ps.reason_code == be::ProcessingReason::None);
  CHECK(ps.reason.empty());
  CHECK(ps.enabled);
  CHECK(ps.preset == "Fake -6 dB.sts");
  CHECK(ps.latency_ms == doctest::Approx((512.0 + 240.0) / 48.0));
  CHECK(ps.license_valid);
  CHECK(ps.web_port == be::kDefaultStereoToolWebPortBase);  // base + position 0
  CHECK(ps.retry_in_s == -1);
  CHECK(ps.queue_dropped_frames == 0);
  CHECK(st.stations.at(1).processing.state == be::ProcessingState::Off);
  CHECK_FALSE(st.stations.at(1).processing.enabled);
  CHECK(st.stereotool.available);
  CHECK(st.stereotool.version == 11080);
  CHECK(fake().text("create_key") == std::optional<std::string>(kKey1));
  CHECK(fake().text("create_name") == std::optional<std::string>("station-s1"));
  CHECK(fake().text("create_home") == std::optional<std::string>((fs::path(dir.path) / "station-s1").string()));
  CHECK(fake().text("load_path") == std::optional<std::string>((fs::path(dir.presets()) / "Fake -6 dB.sts").string()));
  CHECK(fake().sts("station-s1", be::detail::st::kParamWebserverPort) == std::optional<std::string>("8100"));
  CHECK(fake().value("live") == 1);  // one instance: the station without processing has none
  CHECK_MESSAGE(tail_is(*conn_p, proc6, 24000), "the processed station is not its input at -6 dB");
  CHECK_MESSAGE(tail_is(*conn_c, clean_b, 48000), "the station without processing is not its input");

  // another preset: loaded into the same instance (here with a longer latency)
  cfg.stations[0].processing.preset = "fake -12 DB.sts";  // any case
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] {
    const auto p = processing_of(engine, "s1");
    return p.state == be::ProcessingState::Running && p.latency_ms > 26.0;
  }, 10000));
  on_air_for(48000 + 24000);
  CHECK_MESSAGE(tail_is(*conn_p, proc12, 24000), "after the preset change the station is not its input at -12 dB");
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("load_calls") == 2);
  CHECK(processing_of(engine, "s1").latency_ms == doctest::Approx((1024.0 + 240.0) / 48.0));

  // processing off: the instance goes, the station is on the 1.0 path again
  cfg.stations[0].processing.enabled = false;
  engine.apply_config(ready(cfg));
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Off);
  CHECK(wait_for([] { return fake().value("live") == 0; }, 5000));
  on_air_for(48000 + 24000);
  CHECK_MESSAGE(tail_is(*conn_p, dry, 48000), "with processing off the station is not its input");

  // and on again
  cfg.stations[0].processing.enabled = true;
  cfg.stations[0].processing.preset = "Fake -6 dB.sts";
  engine.apply_config(ready(cfg));
  REQUIRE(processing_running(engine, "s1"));
  on_air_for(48000 + 24000);
  CHECK_MESSAGE(tail_is(*conn_p, proc6, 24000), "processing on again: not the input at -6 dB");
  CHECK(fake().value("created") == 2);

  // one connection each all along, never a silent moment (the switches are 5 ms ramps)
  CHECK(server.latest("/p.ogg")->id == conn_p->id);
  CHECK(server.latest("/c.ogg")->id == conn_c->id);
  const Decoded dp = decode_conn(server, *conn_p);
  const size_t quiet = longest_quiet(dp, 16);
  MESSAGE("longest quiet run on the processed station: " << quiet << " frames");
  CHECK(quiet <= 8);
  CHECK_MESSAGE(tail_is(*conn_c, clean_b, 48000), "the station without processing changed");
  CHECK(longest_quiet(decode_conn(server, *conn_c), 16) <= 8);
  CHECK(logged("Processing stacji „Radio Processing”: Stereo Tool przetwarza sygnał"));
  CHECK(logged("Processing stacji „Radio Processing”: nowy preset „fake -12 DB.sts”"));
  CHECK(logged("Processing stacji „Radio Processing”: wyłączony"));
  CHECK(log_lines_with(kKey1) == 0);
}

TEST_CASE("encoder engine: switching processing off fades out and in, switching it on is seamless") {
  UseFake use;
  StDir dir("fade");
  FakeIcecast server;
  const uint16_t port = 15241;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig s1 = station("s1", "Radio Rampa");
  be::InputConfig in;
  in.sdp = make_sdp("DC", "239.69.241.1", port);
  in.latency_us = 20000;
  s1.inputs = {in};
  s1.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/r.ogg")};
  s1.processing = processing("Half.sts");
  cfg.stations = {s1};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Half.sts", fake_preset(0.5, 512)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender dc(engine, "239.69.241.1", port, sig_dc);  // 0.5 full scale: 16384, processed 8192
  auto on_air_for = [&](uint64_t frames) {
    const uint64_t from = media_now(engine);
    REQUIRE(wait_for([&] { return media_now(engine) > from + frames; }, 20000));
  };
  REQUIRE(processing_running(engine, "s1"));
  on_air_for(48000);
  SlowBuild slow(5'000'000);  // like one slow log line: a new worker's output thread waits for audio before it gets its streams
  cfg.stations[0].processing.enabled = false;  // fade out (worker) + fade in (station)
  engine.apply_config(ready(cfg));
  on_air_for(48000);
  cfg.stations[0].processing.enabled = true;  // seamless, then a crossfade once Stereo Tool is ready
  engine.apply_config(ready(cfg));
  REQUIRE(processing_running(engine, "s1"));
  on_air_for(48000);
  for (const char* key : {kKey2, kKey1, kKey2}) {  // a new instance each time: fade out, fade in
    cfg.stations[0].processing.license_key = key;
    engine.apply_config(ready(cfg));
    REQUIRE(processing_running(engine, "s1"));
    on_air_for(24000);
  }
  on_air_for(24000);
  CHECK(fake().value("created") == 5);
  CHECK(fake().text("create_key") == std::optional<std::string>(kKey2));
  CHECK(fake().value("live") == 1);

  auto conn = server.latest("/r.ogg");
  REQUIRE(conn);
  const Decoded dec = decode_conn(server, *conn);
  const int32_t* d = dec.samples.data();
  const size_t frames = dec.samples.size() / 2;
  size_t start = 0;
  while (start < frames && d[start * 2] != 16384) ++start;
  REQUIRE(start < frames);
  int max_step = 0;
  size_t zeros = 0, processed = 0, longest_zero = 0, run = 0;
  for (size_t n = start + 1; n < frames; ++n) {
    for (int ch = 0; ch < 2; ++ch) max_step = std::max(max_step, std::abs(d[n * 2 + ch] - d[(n - 1) * 2 + ch]));
    const bool zero = d[n * 2] == 0 && d[n * 2 + 1] == 0;
    zeros += zero;
    run = zero ? run + 1 : 0;
    longest_zero = std::max(longest_zero, run);
    processed += d[n * 2] == 8192;
  }
  MESSAGE("largest step " << max_step << " LSB, zero frames " << zeros << ", processed frames " << processed);
  CHECK(max_step <= 16384 / 240 + 2);  // ramps only, never a cut
  CHECK(longest_zero <= 2);            // the end of a fade out, then the fade in
  CHECK(zeros <= 8);                   // four switches away from a worker
  CHECK(processed > 48000);
  CHECK(server.latest("/r.ogg")->id == conn->id);
}

TEST_CASE("encoder engine: processing settings reach Stereo Tool; a new key or port builds a new instance") {
  UseFake use;
  StDir dir("settings");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stereotool_web_port_base = 8300;
  // no inputs: the stations mix silence, which Stereo Tool processes all the same
  be::StationConfig plain = station("s1", "Radio Bez");
  be::StationConfig proc = station("s2", "Radio Ustawienia");
  proc.processing = processing("Ustawienia.sts");
  cfg.stations = {plain, proc};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Ustawienia.sts", fake_preset(0.5, 256)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s2"));
  CHECK(processing_of(engine, "s2").web_port == 8301);  // base + the station's position
  CHECK(fake().sts("station-s2", be::detail::st::kParamWebserverPort) == std::optional<std::string>("8301"));
  CHECK(fake().sts("station-s2", be::detail::st::kParamWebserverEnable) == std::optional<std::string>("1"));
  CHECK(fs::is_directory(fs::path(dir.path) / "station-s2"));
  CHECK_FALSE(fs::exists(fs::path(dir.path) / "station-s1"));
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Off);
  CHECK(fake().value("created") == 1);

  SUBCASE("a new key") {
    cfg.stations[1].processing.license_key = kKey2;
    engine.apply_config(ready(cfg));
    REQUIRE(processing_running(engine, "s2"));
    CHECK(fake().value("created") == 2);
    CHECK(fake().text("create_key") == std::optional<std::string>(kKey2));
  }
  SUBCASE("the default key when the station has none") {
    cfg.stations[1].processing.license_key.clear();
    cfg.stereotool_default_key = kKey2;
    engine.apply_config(ready(cfg));
    REQUIRE(processing_running(engine, "s2"));
    CHECK(fake().value("created") == 2);
    CHECK(fake().text("create_key") == std::optional<std::string>(kKey2));
  }
  SUBCASE("another web port base") {
    cfg.stereotool_web_port_base = 8400;
    engine.apply_config(ready(cfg));
    REQUIRE(processing_running(engine, "s2"));
    CHECK(fake().value("created") == 2);
    CHECK(processing_of(engine, "s2").web_port == 8401);
  }
  SUBCASE("other stations moved or deleted: the port stays, so does the instance (ruling S3)") {
    std::swap(cfg.stations[0], cfg.stations[1]);
    engine.apply_config(ready(cfg));
    bp::sleep_ns(300'000'000);
    CHECK(processing_of(engine, "s2").web_port == 8301);
    cfg.stations.erase(cfg.stations.begin() + 1);  // the station that was before it
    be::StationConfig added = station("", "Radio Nowa");
    cfg.stations.push_back(added);
    cfg = ready(cfg);
    CHECK(cfg.stations[1].processing.web_port_slot == 0);  // the new one gets the free slot
    engine.apply_config(cfg);
    bp::sleep_ns(300'000'000);
    CHECK(processing_of(engine, "s2").state == be::ProcessingState::Running);
    CHECK(processing_of(engine, "s2").web_port == 8301);
    CHECK(fake().value("created") == 1);
  }
  SUBCASE("only a stream or input change keeps the instance") {
    be::InputConfig in;
    in.sdp = make_sdp("X", "239.69.242.1", 15242);
    cfg.stations[1].inputs = {in};
    engine.apply_config(ready(cfg));
    bp::sleep_ns(300'000'000);
    CHECK(processing_of(engine, "s2").state == be::ProcessingState::Running);
    CHECK(fake().value("created") == 1);
  }
  CHECK(fake().value("live") == 1);
  // the station stopped: its instance goes
  for (auto& st : cfg.stations)
    if (st.id == "s2") st.enabled = false;
  engine.apply_config(ready(cfg));
  CHECK(wait_for([] { return fake().value("live") == 0; }, 5000));
  CHECK(processing_of(engine, "s2").state == be::ProcessingState::Off);
  CHECK(processing_of(engine, "s2").enabled);  // still configured
}

TEST_CASE("encoder engine: the status does not load the Stereo Tool library when no station uses it") {
  UseFake use;
  StDir dir("peek");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {station("s1", "Radio Bez")};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  bp::sleep_ns(200'000'000);
  const be::EncoderStatus s = engine.status();
  CHECK_FALSE(s.stereotool.checked);
  CHECK_FALSE(s.stereotool.available);
  CHECK(fake().value("version_calls") == 0);
  CHECK(s.stations.at(0).processing.state == be::ProcessingState::Off);
  // a station with processing: the library is loaded for it
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  cfg.stations[0].processing = processing("P.sts");
  engine.apply_config(ready(cfg));
  REQUIRE(processing_running(engine, "s1"));
  const be::EncoderStatus s2 = engine.status();
  CHECK(s2.stereotool.checked);
  CHECK(s2.stereotool.available);
  CHECK(s2.stereotool.version == 11080);
  CHECK(s2.stereotool.path.find("fake_stereotool") != std::string::npos);
}

TEST_CASE("encoder engine: without a Stereo Tool folder processing is an error, never Stereo Tool's defaults") {
  UseFake use;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Bez Folderu");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(no_ptp());  // no stereotool_dir
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").state == be::ProcessingState::Error; }, 5000));
  const auto p = processing_of(engine, "s1");
  CHECK(p.reason_code == be::ProcessingReason::Setup);
  CHECK_MESSAGE(p.reason.find("brak folderu presetów") != std::string::npos, p.reason);
  CHECK(fake().value("create_calls") == 0);
  CHECK(engine.list_presets().empty());
  CHECK(engine.put_preset("P.sts", "x").error == be::PresetError::Failed);
}

TEST_CASE("encoder engine: presets are stored with sanitised names and limits, in-use ones stay") {
  UseFake use;
  StDir dir("presets");
  const std::string data = fake_preset(0.5, 0);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Presety");
  st.processing = processing("fm rock.sts");  // as the station refers to it (any case)
  st.enabled = false;  // a stopped station keeps its preset too
  cfg.stations = {st};
  cfg = ready(cfg);
  // left-overs of an upload that never finished, and a file that is not a preset
  fs::create_directories(dir.presets());
  std::ofstream(fs::path(dir.presets()) / ".bounce-7.tmp") << "half";
  std::ofstream(fs::path(dir.presets()) / "notatki.txt") << "x";
  be::EncoderEngine engine(st_options(dir));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  CHECK_FALSE(fs::exists(fs::path(dir.presets()) / ".bounce-7.tmp"));
  CHECK(engine.list_presets().empty());

  CHECK(engine.put_preset("FM Rock.sts", data).ok());
  CHECK(engine.put_preset("ambient-2.STS", data).ok());
  CHECK(engine.put_preset("b_news.sts", std::string("x")).ok());
  const auto list = engine.list_presets();
  REQUIRE(list.size() == 3);
  CHECK(list[0].name == "ambient-2.STS");  // by name, case-insensitively
  CHECK(list[1].name == "b_news.sts");
  CHECK(list[2].name == "FM Rock.sts");
  CHECK(list[2].bytes == data.size());
  std::string got;
  CHECK(engine.get_preset("fm ROCK.sts", &got).ok());
  CHECK(got == data);

  auto error_of = [](const be::PresetResult& r) { return r.error; };
  CHECK(error_of(engine.put_preset("fm rock.STS", data)) == be::PresetError::Exists);
  for (const char* bad : {"../x.sts", "a/b.sts", "a\\b.sts", "C:x.sts", "CON.sts", "x.txt", ".sts", " x.sts", "", "ż.sts"})
    CHECK_MESSAGE(error_of(engine.put_preset(bad, data)) == be::PresetError::BadName, bad);
  CHECK(error_of(engine.put_preset("empty.sts", "")) == be::PresetError::Empty);
  CHECK(error_of(engine.put_preset("big.sts", std::string(be::kMaxPresetBytes + 1, 'x'))) == be::PresetError::TooLarge);
  CHECK(engine.put_preset("max.sts", std::string(be::kMaxPresetBytes, 'x')).ok());
  CHECK(error_of(engine.get_preset("nie-ma.sts", &got)) == be::PresetError::NotFound);
  CHECK(error_of(engine.get_preset("../config.json", &got)) == be::PresetError::NotFound);
  CHECK(error_of(engine.remove_preset("nie-ma.sts")) == be::PresetError::NotFound);
  // in use by a station: refused, whatever the case
  const be::PresetResult in_use = engine.remove_preset("FM ROCK.sts");
  CHECK(in_use.error == be::PresetError::InUse);
  CHECK_MESSAGE(in_use.message.find("„Radio Presety”") != std::string::npos, in_use.message);
  CHECK(engine.list_presets().size() == 4);
  CHECK(engine.remove_preset("B_NEWS.sts").ok());
  CHECK_FALSE(fs::exists(fs::path(dir.presets()) / "b_news.sts"));
  // at most 64
  for (size_t i = engine.list_presets().size(); i < be::kMaxPresets; ++i)
    REQUIRE(engine.put_preset("p" + std::to_string(i) + ".sts", data).ok());
  CHECK(engine.list_presets().size() == be::kMaxPresets);
  CHECK(error_of(engine.put_preset("one-more.sts", data)) == be::PresetError::TooMany);
  // nothing but presets in the folder (no temporary file stays behind)
  size_t files = 0;
  for (const auto& e : fs::directory_iterator(dir.presets())) files += e.path().filename() != "notatki.txt";
  CHECK(files == be::kMaxPresets);
}

TEST_CASE("encoder engine: save the station's settings as a preset, restart processing") {
  UseFake use;
  StDir dir("save");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Zapis");
  st.processing = processing("Start.sts");
  cfg.stations = {st, station("s2", "Radio Bez")};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Start.sts", fake_preset(0.5, 128)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));

  const be::PresetResult saved = engine.save_processing_preset("s1", "Strojony.sts");
  REQUIRE_MESSAGE(saved.ok(), saved.message);
  std::string data;
  REQUIRE(engine.get_preset("strojony.sts", &data).ok());
  CHECK(data.rfind(fake_preset(0.5, 128), 0) == 0);  // what the instance runs with (then its .sts values)
  CHECK(fake().value("save_calls") == 1);
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Running);  // no bypass for a save
  CHECK(engine.save_processing_preset("s1", "STROJONY.sts").error == be::PresetError::Exists);
  CHECK(engine.save_processing_preset("s1", "../x.sts").error == be::PresetError::BadName);
  CHECK(engine.save_processing_preset("s2", "Inny.sts").error == be::PresetError::NotRunning);
  CHECK(engine.save_processing_preset("s9", "Inny.sts").error == be::PresetError::NotRunning);
  fake().set("save_fails", 1);
  const be::PresetResult failed = engine.save_processing_preset("s1", "Nieudany.sts");
  CHECK(failed.error == be::PresetError::Failed);
  CHECK_MESSAGE(failed.message.find("nie zapisał presetu") != std::string::npos, failed.message);
  CHECK(engine.list_presets().size() == 2);
  size_t files = 0;
  for ([[maybe_unused]] const auto& e : fs::directory_iterator(dir.presets())) ++files;
  CHECK(files == 2);  // no temporary file left
  fake().set("save_fails", 0);
  CHECK(logged("Processing stacji „Radio Zapis”: ustawienia zapisane jako preset „Strojony.sts”"));

  // restart: a failed instance is built anew
  fake().set("process_throws", 1);
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").reason_code == be::ProcessingReason::Process; }, 5000));
  fake().set("process_throws", 0);
  bp::sleep_ns(300'000'000);
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Bypass);  // not retried on its own
  REQUIRE(engine.restart_processing("s1", &err));
  REQUIRE(processing_running(engine, "s1"));
  CHECK(fake().value("created") == 2);
  CHECK_FALSE(engine.restart_processing("s2", &err));
  CHECK_MESSAGE(err.find("nie ma działającego processingu") != std::string::npos, err);
  CHECK(logged("Processing stacji „Radio Zapis”: ponowne uruchomienie (ręczne)"));
  CHECK(logged("Processing stacji „Radio Zapis”: Stereo Tool zgłosił wyjątek w stereoTool_Process"));
}

TEST_CASE("encoder engine: a Stereo Tool too slow is retried automatically, a licence bypass is not") {
  UseFake use;
  StDir dir("retry");
  struct Restore {
    ~Restore() {
      be::detail::testing::set_processing_retry_ms({}, 0);
      be::detail::testing::set_processing_stop_timeout_ms(0);
    }
  } restore;
  be::detail::testing::set_processing_retry_ms({400, 800}, 60000);
  be::detail::testing::set_processing_stop_timeout_ms(1000);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Wolna");
  st.processing = processing("Wolny.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("Wolny.sts", fake_preset(0.5, 128)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  const std::string who = "Processing stacji „Radio Wolna”: ";
  auto too_slow = [&] { return processing_of(engine, "s1").reason_code == be::ProcessingReason::TooSlow; };

  fake().set("process_sleep_us", 300000);  // stuck for 300 ms in every call
  REQUIRE(wait_for(too_slow, 5000));
  const auto waiting = processing_of(engine, "s1");
  CHECK(waiting.state == be::ProcessingState::Bypass);
  CHECK(wait_for([&] { return logged(who + "automatyczna ponowna próba za 400 ms"); }, 2000));
  // still too slow at the first retry: it fails, the next one waits longer
  REQUIRE(wait_for([&] { return logged(who + "automatyczna ponowna próba nr 1"); }, 3000));
  REQUIRE(wait_for([&] { return logged(who + "ponowna próba nieudana: Stereo Tool znów nie nadąża"); }, 5000));
  CHECK(wait_for([&] { return logged(who + "automatyczna ponowna próba za 800 ms"); }, 2000));
  CHECK(processing_of(engine, "s1").retries == 1);
  fake().set("process_sleep_us", 0);  // fast again: the next retry succeeds
  REQUIRE(wait_for([&] { return logged(who + "automatyczna ponowna próba nr 2"); }, 5000));
  REQUIRE(processing_running(engine, "s1"));
  CHECK(wait_for([&] { return logged(who + "ponowna próba udana: Stereo Tool znów przetwarza sygnał"); }, 2000));
  CHECK(processing_of(engine, "s1").retry_in_s == -1);
  CHECK(fake().value("created") == 1);  // the instance was kept: a restart, not a new one

  // a licence that does not cover the settings: no automatic retry
  const size_t retries_logged = log_lines_with(who + "automatyczna ponowna próba");
  fake().set("license_valid", 0);
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").reason_code == be::ProcessingReason::Licence; }, 5000));
  bp::sleep_ns(1'500'000'000);
  const auto licence = processing_of(engine, "s1");
  CHECK(licence.reason_code == be::ProcessingReason::Licence);
  CHECK(licence.retry_in_s == -1);
  CHECK(licence.unlicensed_features == "Fake: Declipper, Fake: Multiband");
  CHECK(log_lines_with(who + "automatyczna ponowna próba") == retries_logged);
  CHECK(logged(who + "licencja Stereo Tool nie obejmuje funkcji"));
  // the worker's own line names the station like the engine's, with the features
  CHECK(logged(who + "licencja Stereo Tool nie obejmuje funkcji: Fake: Declipper, Fake: Multiband"));
  CHECK(log_lines_with("Processing stacji s1:") == 0);
  CHECK(log_lines_with(kKey1) == 0);
}

TEST_CASE("encoder engine: a preset uploaded after the station asked for it starts its processing") {
  UseFake use;
  StDir dir("late");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Spóźniona");
  st.processing = processing("Late.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").state == be::ProcessingState::Error; }, 5000));
  CHECK(processing_of(engine, "s1").reason_code == be::ProcessingReason::Setup);
  REQUIRE(engine.put_preset("late.STS", fake_preset(0.5, 64)).ok());  // any case
  CHECK(processing_running(engine, "s1", 5000));
  CHECK(fake().text("load_path") == std::optional<std::string>((fs::path(dir.presets()) / "late.STS").string()));
}

TEST_CASE("encoder engine: at the end of the service Stereo Tool instances are not deleted, a removed station's is (ruling S7)") {
  UseFake use;
  StDir dir("exit");
  struct DropLive {
    ~DropLive() { fake().drop_live(); }  // the end of the process, for the tests that follow
  } drop;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  for (int i = 1; i <= 3; ++i) {
    be::StationConfig st = station("s" + std::to_string(i), "Radio Koniec " + std::to_string(i));
    st.processing = processing("P.sts", i == 1 ? kKey1 : kKey2);
    cfg.stations.push_back(st);
  }
  // and one whose preset is not there: its worker runs without an instance (nothing to leave)
  be::StationConfig no_preset = station("s4", "Radio Bez Presetu");
  no_preset.processing = processing("Brak.sts", kKey2);
  cfg.stations.push_back(no_preset);
  cfg = ready(cfg);
  be::EncoderEngineOptions opts = st_options(dir);
  opts.keep_stereotool_at_stop = true;
  be::EncoderEngine engine(opts);
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  for (const char* id : {"s1", "s2", "s3"}) REQUIRE(processing_running(engine, id));
  REQUIRE(wait_for([&] { return processing_of(engine, "s4").state == be::ProcessingState::Error; }, 5000));
  REQUIRE(wait_for([] { return fake().value("live") == 3; }, 5000));
  const long long deleted0 = fake().value("delete_calls");  // s4's instance, deleted when its preset failed
  fake().set("delete_sleep_us", 1'000'000);  // like the real library: deleting takes a while
  // a station removed while the service runs: its instance is deleted
  be::EncoderConfig fewer = cfg;
  fewer.stations.erase(fewer.stations.begin() + 2);
  engine.apply_config(fewer);
  CHECK(wait_for([&] { return fake().value("deleted") == deleted0 + 1; }, 5000));
  CHECK(fake().value("live") == 2);
  // the end of the service: no Delete, and no waiting for one
  const int64_t t0 = bp::monotonic_ns();
  engine.stop();
  const int64_t took = bp::monotonic_ns() - t0;
  CHECK_MESSAGE(took < 900'000'000, "stop took " << took / 1'000'000 << " ms");
  CHECK(fake().value("delete_calls") == deleted0 + 1);
  CHECK(fake().value("live") == 2);
  CHECK(logged("instancje Stereo Tool (2) nie są usuwane przy zatrzymaniu usługi"));
}

TEST_CASE("encoder engine: the status does not wait for the Stereo Tool library to load") {
  UseFake use;
  StDir dir("loading");
  REQUIRE(fake().value("version_calls") == 0);
  fake().set("version_sleep_us", 1'000'000);  // the library takes a second to load
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Ładowanie");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);  // the worker's Stereo Tool thread loads it
  REQUIRE(wait_for([] { return fake().value("version_calls") == 1; }, 2000));
  const int64_t t0 = bp::monotonic_ns();
  const be::EncoderStatus s = engine.status();
  const int64_t took = bp::monotonic_ns() - t0;
  CHECK_MESSAGE(took < 200'000'000, "status took " << took / 1'000'000 << " ms");
  CHECK(s.stereotool.loading);
  CHECK_FALSE(s.stereotool.available);
  CHECK(processing_running(engine, "s1", 5000));
  CHECK_FALSE(engine.status().stereotool.loading);
  CHECK(engine.status().stereotool.available);
}

TEST_CASE("encoder engine: the retry waits repeat their last value and start over after a good stretch") {
  UseFake use;
  StDir dir("retry2");
  struct Restore {
    ~Restore() {
      be::detail::testing::set_processing_retry_ms({}, 0);
      be::detail::testing::set_processing_stop_timeout_ms(0);
    }
  } restore;
  be::detail::testing::set_processing_retry_ms({300, 500}, 1500);  // stands for 30 s, 2 min ... and 10 min
  be::detail::testing::set_processing_stop_timeout_ms(1000);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Licznik");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  const std::string who = "Processing stacji „Radio Licznik”: ";
  auto lines = [&](const std::string& what) { return log_lines_with(who + what); };

  fake().set("process_sleep_us", 300000);  // stuck: every retry fails
  REQUIRE(wait_for([&] { return lines("automatyczna ponowna próba nr 3") == 1; }, 10000));
  CHECK(lines("automatyczna ponowna próba za 300 ms") == 1);
  CHECK(wait_for([&] { return lines("automatyczna ponowna próba za 500 ms") == 2; }, 3000));  // the last wait repeats
  fake().set("process_sleep_us", 0);
  REQUIRE(processing_running(engine, "s1", 5000));
  CHECK(processing_of(engine, "s1").retries >= 3);
  // a good stretch longer than the reset: the count starts over
  CHECK(wait_for([&] { return processing_of(engine, "s1").retries == 0; }, 4000));
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Running);
  fake().set("process_sleep_us", 300000);
  CHECK(wait_for([&] { return lines("automatyczna ponowna próba za 300 ms") == 2; }, 5000));  // the first wait again
  fake().set("process_sleep_us", 0);
}

TEST_CASE("encoder engine: a slow save bypasses as a save, never as too slow, and needs no retry") {
  UseFake use;
  StDir dir("slowsave");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Wolny Zapis");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  fake().set("save_sleep_us", 600000);
  const be::PresetResult r = engine.save_processing_preset("s1", "Wolny.sts");
  fake().set("save_sleep_us", 0);
  CHECK_MESSAGE(r.ok(), r.message);
  CHECK(processing_running(engine, "s1", 3000));
  bp::sleep_ns(300'000'000);
  const std::string who = "Processing stacji „Radio Wolny Zapis”: ";
  CHECK(logged(who + "zapis presetu"));
  CHECK(log_lines_with(who + "Stereo Tool nie nadąża") == 0);
  CHECK(log_lines_with(who + "automatyczna ponowna próba") == 0);
  CHECK(fake().value("created") == 1);
}

TEST_CASE("encoder engine: a station added as another is deleted gets a new id and a new instance (ruling S4)") {
  UseFake use;
  StDir dir("reuse");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("", "Radio Stara");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  REQUIRE(cfg.stations[0].id == "s1");
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));

  // one update: s1 goes, a new station comes (the counter travels with the configuration)
  be::StationConfig added = station("", "Radio Nowa");
  added.processing = processing("P.sts", kKey2);
  cfg.stations = {added};
  cfg = ready(cfg);
  CHECK(cfg.stations[0].id == "s2");
  engine.apply_config(cfg);
  REQUIRE(processing_running(engine, "s2"));
  CHECK(fake().value("created") == 2);  // its own instance, not s1's with its settings
  CHECK(fake().text("create_name") == std::optional<std::string>("station-s2"));
  CHECK(fake().text("create_key") == std::optional<std::string>(kKey2));
  CHECK(wait_for([] { return fake().value("live") == 1; }, 5000));
}

TEST_CASE("encoder engine: a web interface port is bound by one instance at a time") {
  UseFake use;
  StDir dir("port");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stereotool_web_port_base = 8500;
  be::StationConfig st = station("s1", "Radio Port");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  SlowBuild slow(150'000'000);  // the old instance would still hold the port while the new one starts

  SUBCASE("a new key: the new instance takes the port once the old one is gone") {
    cfg.stations[0].processing.license_key = kKey2;
    engine.apply_config(ready(cfg));
    REQUIRE(processing_running(engine, "s1"));
    CHECK(fake().value("created") == 2);
    CHECK(processing_of(engine, "s1").web_port == 8500);
  }
  SUBCASE("a slot freed and given to a new station in the same update") {
    be::StationConfig added = station("", "Radio Nowa");
    added.processing = processing("P.sts", kKey2);
    cfg.stations = {added};
    cfg = ready(cfg);
    REQUIRE(cfg.stations[0].processing.web_port_slot == 0);
    engine.apply_config(cfg);
    REQUIRE(processing_running(engine, cfg.stations[0].id));
    CHECK(processing_of(engine, cfg.stations[0].id).web_port == 8500);
  }
  CHECK(fake().value("port_conflicts") == 0);
  CHECK(fake().value("live") == 1);
}

TEST_CASE("encoder engine: a new instance without a web port waits for the old one to let go of the station's home folder") {
  UseFake use;
  StDir dir("samehome");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {station("s1", "Radio Ten Sam Folder")};
  cfg.stations[0].processing = processing("P.sts");
  add_quiet_input(cfg.stations[0], 0);  // processing is routed by the inputs: a station with none selected has no Stereo Tool
  REQUIRE(cfg.stations[0].processing.web_port_slot == -1);  // not normalized: no web port (port 0)
  REQUIRE(be::validate_config(cfg).empty());
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  fake().set("delete_sleep_us", 400'000);  // the old instance lets go of the folder slowly
  cfg.stations[0].processing.license_key = kKey2;  // a new instance, in the same station-s1 folder
  engine.apply_config(cfg);
  REQUIRE(processing_running(engine, "s1"));
  CHECK(fake().value("created") == 2);
  CHECK(fake().value("home_conflicts") == 0);
  CHECK(fake().value("live") == 1);
}

TEST_CASE("encoder engine: one preset save at a time in the whole service") {
  UseFake use;
  StDir dir("onesave");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {station("s1", "Radio Zapis Jeden"), station("s2", "Radio Zapis Dwa")};
  cfg.stations[0].processing = processing("P.sts");
  cfg.stations[1].processing = processing("P.sts", kKey2);
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  REQUIRE(processing_running(engine, "s2"));
  fake().set("save_sleep_us", 800'000);
  be::PresetResult first;
  std::thread a([&] { first = engine.save_processing_preset("s1", "Pierwszy.sts"); });
  bp::sleep_ns(200'000'000);
  const int64_t t0 = bp::monotonic_ns();
  const be::PresetResult second = engine.save_processing_preset("s2", "Drugi.sts");  // another station
  const int64_t took = bp::monotonic_ns() - t0;
  a.join();
  CHECK(first.ok());
  CHECK(second.error == be::PresetError::Busy);
  CHECK_MESSAGE(second.message.find("już trwa") != std::string::npos, second.message);
  CHECK_MESSAGE(took < 300'000'000, "the refusal waited " << took / 1'000'000 << " ms");  // no HTTP thread held
  std::string data;
  CHECK_FALSE(engine.get_preset("Drugi.sts", &data).ok());
  fake().set("save_sleep_us", 0);
  CHECK(engine.save_processing_preset("s2", "Drugi.sts").ok());  // once the first is over
}

TEST_CASE("encoder engine: a configuration without a web port slot runs Stereo Tool without its web interface") {
  UseFake use;
  StDir dir("noslot");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {station("s1", "Radio Bez Portu"), station("s2", "Radio Bez Slotu")};
  cfg.stations[1].processing = processing("P.sts");
  add_quiet_input(cfg.stations[1], 1);  // processing is routed by the inputs: a station with none selected has no Stereo Tool
  REQUIRE(cfg.stations[1].processing.web_port_slot == -1);  // not normalized
  REQUIRE(be::validate_config(cfg).empty());
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s2"));
  CHECK(processing_of(engine, "s2").web_port == 0);  // never a port taken from the position
  CHECK(fake().sts("station-s2", be::detail::st::kParamWebserverEnable) == std::optional<std::string>("0"));
}

namespace {
// A processing station with a flagged AES input that is disabled (AES 1) and an enabled one that is not flagged (AES 2).
be::EncoderConfig flagged_but_disabled_config(bool station_enabled) {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Wejście Wyłączone");
  st.enabled = station_enabled;
  st.processing = processing("P.sts");
  add_quiet_input(st, 0);  // AES 1, flagged
  st.inputs[0].enabled = false;
  be::InputConfig b;
  b.sdp = make_sdp("Cisza 2", "239.69.250.2", 15990);
  b.latency_us = 20000;
  b.processing = false;
  st.inputs.push_back(b);  // AES 2
  cfg.stations = {st};
  return ready(cfg);
}
}  // namespace

TEST_CASE("encoder engine: a flagged input that is disabled keeps the worker up, unfed; enabling it routes the same worker") {
  UseFake use;
  StDir dir("flagoff");
  be::EncoderConfig cfg = flagged_but_disabled_config(true);
  REQUIRE(cfg.stations[0].processing.sources.aes67);  // derived: any flagged input (for a 1.5 reader)
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  // the worker exists (ruling 1.6-R7) but nothing is routed to it: "źródło bez processingu"
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").state == be::ProcessingState::Bypass &&
                                processing_of(engine, "s1").reason_code == be::ProcessingReason::SourceBypassed; }, 5000));
  REQUIRE(wait_for([&] { return fake().value("created") == 1; }, 5000));  // the instance is built on the worker's own thread
  CHECK(fake().value("live") == 1);
  CHECK(processing_of(engine, "s1").processed_inputs.empty());  // the flagged input does not play
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").web_port > 0; }, 5000));  // known once its instance is set up
  const int port = processing_of(engine, "s1").web_port;
  // (a licence check runs on the audio the worker is fed, so it is no sign of a new instance: a new
  // instance is told by "created" and by the preset load it does once)
  REQUIRE(wait_for([&] { return fake().value("load_calls") >= 1; }, 5000));
  const long long loads = fake().value("load_calls");
  // AES 1 enabled: it plays and is routed to the same worker: no new instance, no new preset load, no new web port
  cfg.stations[0].inputs[0].enabled = true;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").reason_code != be::ProcessingReason::SourceBypassed; }, 5000));
  CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"Cisza"});
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("load_calls") == loads);
  CHECK(processing_of(engine, "s1").web_port == port);
  // and disabled again: the same worker, unfed again, never rebuilt
  cfg.stations[0].inputs[0].enabled = false;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").reason_code == be::ProcessingReason::SourceBypassed; }, 5000));
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("deleted") == 0);
  CHECK(fake().value("load_calls") == loads);
  CHECK(processing_of(engine, "s1").web_port == port);
}

TEST_CASE("encoder engine: processed_inputs lists the Icecast input only when it is enabled, and an input without a name as AES n") {
  UseFake use;
  StDir dir("pinames");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Nazwy");
  st.enabled = false;  // the list comes from the configuration: no worker needed
  st.processing = processing("P.sts");
  st.processing.sources.icecast = true;
  add_quiet_input(st, 0);
  st.inputs[0].sdp = make_sdp("", "239.69.250.1", 15990);  // no session name: the input has no name at all
  be::InputConfig b;
  b.sdp = make_sdp("Cisza 2", "239.69.250.2", 15990);
  b.latency_us = 20000;
  b.processing = false;
  st.inputs.push_back(b);
  be::InputConfig c = b;  // AES 3
  c.sdp = make_sdp("Cisza 3", "239.69.250.3", 15990);
  c.processing = true;
  st.inputs.push_back(c);
  cfg.stations = {st};
  cfg = ready(cfg);
  REQUIRE(cfg.stations[0].inputs[0].name.empty());
  cfg.stations[0].inputs[2].name = "Studio C";
  REQUIRE_FALSE(cfg.stations[0].icecast_input.enabled);
  be::EncoderEngine engine(st_options(dir));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  // the Icecast input is off: sources.icecast does not put "Icecast" in the list
  CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"AES 1", "Studio C"});
  cfg.stations[0].icecast_input.enabled = true;
  cfg.stations[0].icecast_input.url = "http://127.0.0.1:1/x";
  engine.apply_config(cfg);
  CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"AES 1", "Studio C", "Icecast"});
}

namespace {

// The crash-loop guard's marker of a test engine (EncoderEngineOptions::crash_marker_path).
struct Marker {
  std::string path;
  explicit Marker(const StDir& dir) : path((fs::path(dir.path) / "running.marker").string()) { fs::create_directories(dir.path); }
  bool exists() const { return fs::exists(path); }
  std::string text() const { return read_file(path); }
  void write(const std::string& text) const { write_file(path, text); }
};

be::EncoderConfig guarded_config() {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig a = station("s1", "Radio Awaria");
  a.processing = processing("P.sts");
  be::StationConfig b = station("s2", "Radio Awaria Dwa");
  b.processing = processing("P.sts", kKey2);
  cfg.stations = {a, b, station("s3", "Radio Bez Processingu")};
  return ready(cfg);
}

bool held(const be::EncoderEngine& e, const std::string& id) {
  const be::ProcessingStatus p = processing_of(e, id);
  return p.state == be::ProcessingState::Error && p.reason_code == be::ProcessingReason::PreviousCrash &&
         p.reason.find("awaria przy poprzednim uruchomieniu") != std::string::npos;
}

}  // namespace

TEST_CASE("encoder engine: the crash-loop guard's marker: written at start, says when processing ran, removed by a clean stop") {
  UseFake use;
  StDir dir("marker");
  const Marker marker(dir);
  be::EncoderEngineOptions opts = st_options(dir);
  opts.crash_marker_path = marker.path;
  {
    be::EncoderConfig cfg = guarded_config();
    cfg.stations[0].processing.enabled = false;
    cfg.stations[1].processing.enabled = false;
    be::EncoderEngine engine(opts);
    REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
    std::string err;
    REQUIRE_MESSAGE(engine.start(cfg, &err), err);
    CHECK(marker.text() == "processing=0\n");  // nothing of Stereo Tool ran yet
    cfg.stations[0].processing.enabled = true;
    engine.apply_config(cfg);
    CHECK(marker.text() == "processing=1\n");  // from the first worker on
    REQUIRE(processing_running(engine, "s1"));
    engine.stop();
    CHECK_FALSE(marker.exists());  // a clean stop
  }
  {
    // an unclean end of a run without processing: no guard
    marker.write("processing=0\n");
    be::EncoderEngine engine(opts);
    std::string err;
    REQUIRE_MESSAGE(engine.start(guarded_config(), &err), err);
    CHECK(processing_running(engine, "s1"));
    CHECK(processing_running(engine, "s2"));
    CHECK(marker.text() == "processing=1\n");
  }
  CHECK_FALSE(marker.exists());  // the destructor stops cleanly too
}

TEST_CASE("encoder engine: the crash-loop guard's marker goes when the stop begins, not after a slow end") {
  UseFake use;
  StDir dir("marker-slow");
  const Marker marker(dir);
  be::EncoderEngineOptions opts = st_options(dir);
  opts.crash_marker_path = marker.path;
  be::EncoderEngine engine(opts);
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(guarded_config(), &err), err);
  REQUIRE(processing_running(engine, "s1"));
  REQUIRE(marker.text() == "processing=1\n");
  fake().set("delete_sleep_us", 1'500'000);  // the end of the stop takes a while
  std::atomic<bool> stopped{false};
  std::thread stopper([&] {
    engine.stop();
    stopped = true;
  });
  // Windows may end the service before a slow stop is over (a reboot): the marker is gone by then
  CHECK(wait_for([&] { return !marker.exists(); }, 1000));
  CHECK_FALSE(stopped.load());
  stopper.join();
  CHECK_FALSE(marker.exists());
}

TEST_CASE("encoder engine: after an unclean end with processing, every processing station starts without it until restarted by hand") {
  UseFake use;
  StDir dir("guard");
  const Marker marker(dir);
  marker.write("processing=1\n");  // the previous run crashed with Stereo Tool running
  be::EncoderEngineOptions opts = st_options(dir);
  opts.crash_marker_path = marker.path;
  be::EncoderEngine engine(opts);
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  REQUIRE(engine.put_preset("Q.sts", fake_preset(0.25, 32)).ok());
  be::EncoderConfig cfg = guarded_config();
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  CHECK(held(engine, "s1"));
  CHECK(held(engine, "s2"));
  CHECK(processing_of(engine, "s3").state == be::ProcessingState::Off);
  CHECK(logged("poprzednie uruchomienie usługi nie zakończyło się poprawnie"));
  CHECK(marker.text() == "processing=0\n");
  bp::sleep_ns(300'000'000);
  CHECK(fake().value("create_calls") == 0);  // Stereo Tool is not touched at all
  for (const auto& st : engine.status().stations) CHECK(st.running);  // the stations play, unprocessed

  // "Uruchom ponownie processing" of one station: it runs, the other stays held
  REQUIRE_MESSAGE(engine.restart_processing("s1", &err), err);
  CHECK(processing_running(engine, "s1"));
  CHECK(marker.text() == "processing=1\n");
  CHECK(held(engine, "s2"));
  CHECK(logged("Processing stacji „Radio Awaria”: ponowne uruchomienie (ręczne)"));
  // a save of the other station in the panel
  CHECK(engine.release_processing_hold("s2"));
  CHECK(processing_running(engine, "s2"));
  CHECK_FALSE(engine.release_processing_hold("s2"));  // not held any more
  CHECK(fake().value("created") == 2);
  engine.stop();
  CHECK_FALSE(marker.exists());
}

TEST_CASE("encoder engine: a held station gets its processing back when its processing settings change") {
  UseFake use;
  StDir dir("guardchange");
  const Marker marker(dir);
  marker.write("processing=1\n");
  be::EncoderEngineOptions opts = st_options(dir);
  opts.crash_marker_path = marker.path;
  be::EncoderEngine engine(opts);
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  REQUIRE(engine.put_preset("Q.sts", fake_preset(0.25, 32)).ok());
  be::EncoderConfig cfg = guarded_config();
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(held(engine, "s1"));
  // a change elsewhere (a name) keeps it held
  cfg.stations[2].name = "Radio Inna Nazwa";
  engine.apply_config(cfg);
  CHECK(held(engine, "s1"));
  // another preset for s1: back
  cfg.stations[0].processing.preset = "Q.sts";
  engine.apply_config(cfg);
  CHECK(processing_running(engine, "s1"));
  CHECK(held(engine, "s2"));
  // switched off and on again: back as well
  cfg.stations[1].processing.enabled = false;
  engine.apply_config(cfg);
  CHECK(processing_of(engine, "s2").state == be::ProcessingState::Off);
  cfg.stations[1].processing.enabled = true;
  engine.apply_config(cfg);
  CHECK(processing_running(engine, "s2"));
}

TEST_CASE("encoder engine: a save Stereo Tool does not finish in time is reported, processing comes back after it") {
  UseFake use;
  StDir dir("hungsave");
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Zawieszony Zapis");
  st.processing = processing("P.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(st_options(dir));
  REQUIRE(engine.put_preset("P.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(processing_running(engine, "s1"));
  be::detail::testing::set_save_preset_timeout_ms(400);
  fake().set("save_sleep_us", 1'500'000);
  const be::PresetResult r = engine.save_processing_preset("s1", "Zawieszony.sts");
  be::detail::testing::set_save_preset_timeout_ms(0);
  CHECK(r.error == be::PresetError::Failed);
  CHECK_MESSAGE(r.message.find("nie zakończył zapisu presetu w ciągu 0,4 s") != std::string::npos, r.message);
  const std::string who = "Processing stacji „Radio Zawieszony Zapis”: ";
  CHECK(logged(who + "nie zapisano presetu „Zawieszony.sts”: Stereo Tool nie zakończył zapisu presetu w ciągu 0,4 s"));
  // still saving: the status says so, the reason stays "saving"
  const be::ProcessingStatus during = processing_of(engine, "s1");
  CHECK(during.state == be::ProcessingState::Bypass);
  CHECK(during.reason_code == be::ProcessingReason::Saving);
  CHECK_MESSAGE(during.reason.find("nie zakończył zapisu") != std::string::npos, during.reason);
  fake().set("save_sleep_us", 0);
  CHECK(processing_running(engine, "s1", 5000));
  CHECK(log_lines_with(who + "automatyczna ponowna próba") == 0);
  CHECK(engine.list_presets().size() == 1);  // the late file is not a preset
}

// ---- the AES67 output of a station (1.2), received on 127.0.0.1 ----

namespace {

be::Aes67Status aes67_of(const be::EncoderEngine& e, const std::string& id) {
  for (const auto& st : e.status().stations)
    if (st.id == id) return st.aes67;
  FAIL("no station " << id);
  return {};
}

// Tests start sending at once (no PTP master on loopback) and announce nothing.
be::EncoderEngineOptions aes67_options(be::EncoderEngineOptions o) {
  o.aes67_require_ptp = false;
  o.enable_sap = false;
  return o;
}

// One input (20 ms receive latency: 960 frames) and the AES67 output switched on.
be::StationConfig aes67_station(const std::string& group, uint16_t port) {
  be::StationConfig st = station("s1", "Radio AES67");
  be::InputConfig a;
  a.sdp = make_sdp("Wejście", group, port);
  a.latency_us = 20000;
  st.inputs = {a};
  st.aes67_output.enabled = true;
  return st;
}

int32_t l24(int32_t v) { return v & int32_t(0xffffff00); }  // what an L24 packet keeps

void wait_media(const be::EncoderEngine& e, uint64_t frames) {
  const uint64_t from = media_now(e);
  REQUIRE(wait_for([&] { return media_now(e) > from + frames; }, int(frames / 48) + 10000));
}

}  // namespace

TEST_CASE("encoder engine: a station's AES67 output carries its mix bit for bit at a constant delay") {
  // one input at 0 dB carrying sig_a, no processing; the input ring and the mix share the media
  // timeline (mix position p = input sample p), and packet T carries mix position T - D
  const std::string group = "239.69.160.1";
  constexpr uint16_t kInPort = 15260;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {aes67_station(group, kInPort)};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, sig_a);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  const be::Aes67Status first = aes67_of(engine, "s1");
  CHECK(first.address == be::aes67_default_address(cfg.stations[0].processing.web_port_slot));
  CHECK(first.name == "Radio AES67");
  CHECK(first.ptime_us == 1000);
  CHECK(first.reason.empty());
  AesReceiver out(engine, first.address);
  REQUIRE(wait_for([&] { return out.packets() > 2000; }, 10000));
  const be::Aes67Status s = aes67_of(engine, "s1");
  CHECK(s.gaps == 0);
  CHECK(s.send_errors == 0);
  CHECK(s.packets >= out.packets());
  constexpr uint64_t kD = 960 + 480 + 0 + 480;  // latency + tick + no processing + margin
  CHECK(s.output_latency_ms == doctest::Approx(kD / 48.0));
  const uint64_t end = media_now(engine) - 4800;
  for (uint64_t t = end - 1000; t < end; ++t) {
    REQUIRE(out.at(t, 0) == sig_a(t - kD, 0));
    REQUIRE(out.at(t, 1) == sig_a(t - kD, 1));
  }
}

TEST_CASE("encoder engine: the AES67 output follows Stereo Tool") {
  UseFake use;
  StDir dir("aes67_st");
  const std::string group = "239.69.161.1";
  constexpr uint16_t kInPort = 15261;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.processing = processing("Half.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  REQUIRE(engine.put_preset("Half.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, sig_a);
  REQUIRE(processing_running(engine, "s1"));
  const uint64_t pd = uint64_t(std::lround(processing_of(engine, "s1").latency_ms * 48.0));
  CHECK(pd == 64 + 240);  // Stereo Tool's latency + the crossfade margin
  const uint64_t kD = 960 + 480 + pd + 480 + 480;  // + one more block with processing
  // the housekeeping moves D once the worker's delay grew (it starts unprocessed, undelayed)
  REQUIRE(wait_for([&] { return std::abs(aes67_of(engine, "s1").output_latency_ms - kD / 48.0) < 1e-6; }, 2000));
  CHECK(aes67_of(engine, "s1").output_latency_ms == doctest::Approx(kD / 48.0));
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  REQUIRE(wait_for([&] { return out.packets() > 1000; }, 10000));
  CHECK(aes67_of(engine, "s1").state == be::Aes67State::Sending);
  const uint64_t end = media_now(engine) - 4800;
  for (uint64_t t = end - 1000; t < end; ++t) {
    REQUIRE(out.at(t, 0) == l24(sig_a(t - kD, 0) / 2));  // the fake: x 0.5, exact in float
    REQUIRE(out.at(t, 1) == l24(sig_a(t - kD, 1) / 2));
  }
}

TEST_CASE("encoder engine: switching processing on and off never repeats audio on the AES67 output") {
  UseFake use;
  StDir dir("aes67_switch");
  const std::string group = "239.69.162.1";
  constexpr uint16_t kInPort = 15262;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.processing = processing("Unity.sts");
  st.processing.enabled = false;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  // a latency longer than what the worker has written ahead of the sending (as the real ~90 ms)
  REQUIRE(engine.put_preset("Unity.sts", fake_preset(1.0, 2048)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, sig_a);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  // 0.5 s of receive latency: the encoder sent every packet on time, but on a loaded runner the
  // receiver (thread or kernel) can stall for tens of ms and RxStream would reject the late packets,
  // which shows as silences with hard edges that the output never had
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  const uint64_t gaps_before = aes67_of(engine, "s1").gaps;

  out.start_recording(media_now(engine));
  // like the real library, Stereo Tool is ready only after the worker started unprocessed: its
  // delay then grows while it runs
  fake().set("create_sleep_us", 300000);
  cfg.stations[0].processing.enabled = true;
  engine.apply_config(ready(cfg));
  REQUIRE(processing_running(engine, "s1"));
  const uint64_t pd = uint64_t(std::lround(processing_of(engine, "s1").latency_ms * 48.0));
  wait_media(engine, 48000);
  const uint64_t off = media_now(engine);
  const uint64_t gaps_on = aes67_of(engine, "s1").gaps;
  cfg.stations[0].processing.enabled = false;
  engine.apply_config(ready(cfg));
  wait_media(engine, 3 * 48000 + 4800);
  uint64_t from = 0;
  const auto rec = out.stop_recording(&from);
  REQUIRE(rec.size() > 3 * 48000);
  REQUIRE(off > from);
  REQUIRE(off - from < rec.size());

  // both switches re-map the output with a fade: no gap, and the output pauses only about as
  // long as the delay changes (the processing delay, plus the ramps and a station tick)
  CHECK(out.rx->stats().overruns == 0);  // the receiver dropped nothing: a failure below is the encoder's
  CHECK(aes67_of(engine, "s1").send_errors == 0);
  MESSAGE("gaps after on: " << gaps_on - gaps_before);
  CHECK(aes67_of(engine, "s1").gaps == gaps_before);
  struct Silence {
    size_t at = 0, len = 0;
  };
  auto longest_silence = [&](size_t a, size_t b) {
    Silence longest, run;
    for (size_t i = a; i < b; ++i) {
      if (rec[i][0] != 0 || rec[i][1] != 0) {
        run = Silence{};
        continue;
      }
      if (run.len++ == 0) run.at = i;
      if (run.len > longest.len) longest = run;
    }
    return longest;
  };
  auto loudest = [&](size_t a, size_t b) {
    int64_t m = 0;
    for (size_t i = a; i < b; ++i) m = std::max<int64_t>({m, std::llabs(rec[i][0]), std::llabs(rec[i][1])});
    return m;
  };
  const Silence on = longest_silence(0, size_t(off - from));
  const Silence quiet = longest_silence(size_t(off - from), rec.size());
  MESSAGE("longest silence: switch on " << on.len << ", switch off " << quiet.len << " frames (processing delay " << pd << ")");
  CHECK(on.len <= pd + 480 + 720);  // the processing delay, its extra margin block, the ramps and a tick
  CHECK(quiet.len <= pd + 480 + 720);
  // no hard cut: the 24 frames on either side of each pause are within a 5 ms ramp of the ±0.5 FS signal
  constexpr int64_t kRampEdge = (int64_t(1) << 30) * 24 / 240;
  for (const Silence& z : {on, quiet}) {
    REQUIRE(z.at >= 24);
    REQUIRE(z.at + z.len + 24 <= rec.size());
    CHECK(loudest(z.at - 24, z.at) <= kRampEdge);
    CHECK(loudest(z.at + z.len, z.at + z.len + 24) <= kRampEdge);
  }

  // source positions by their (left, right) pair over the range the output can carry
  constexpr uint64_t kAmbiguous = UINT64_MAX;
  auto key = [](int32_t l, int32_t r) { return uint64_t(uint32_t(l)) << 32 | uint32_t(r); };
  std::unordered_map<uint64_t, uint64_t> where;
  where.reserve(rec.size() + 48000);
  for (uint64_t p = from - 48000; p < from + rec.size(); ++p) {
    auto [it, fresh] = where.emplace(key(sig_a(p, 0), sig_a(p, 1)), p);
    if (!fresh) it->second = kAmbiguous;
  }
  // silence and ramp frames match no pair: skipped
  std::unordered_set<uint64_t> seen;
  size_t matched = 0, repeated = 0, backwards = 0;
  uint64_t last = 0;
  for (const auto& f : rec) {
    const auto it = where.find(key(f[0], f[1]));
    if (it == where.end() || it->second == kAmbiguous) continue;
    const uint64_t src = it->second;
    if (!seen.insert(src).second) ++repeated;
    if (matched > 0 && src <= last) ++backwards;
    last = src;
    ++matched;
  }
  CHECK(matched > rec.size() * 9 / 10);
  CHECK(repeated == 0);
  CHECK(backwards == 0);
}

TEST_CASE("encoder engine: without PTP lock the AES67 output does not send") {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = 89;  // no master on loopback
  be::StationConfig st = station("s1", "Radio Bez Zegara");
  st.aes67_output.enabled = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngineOptions opts;  // PTP on, aes67_require_ptp by default
  opts.enable_sap = false;
  be::EncoderEngine engine(opts);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  bp::sleep_ns(1'000'000'000);
  CHECK(out.packets() == 0);
  const be::Aes67Status s = aes67_of(engine, "s1");
  CHECK(s.state == be::Aes67State::WaitingForPtp);
  CHECK_MESSAGE(s.reason.find("czeka na zegar PTP") != std::string::npos, s.reason);
  CHECK(s.packets == 0);
}

TEST_CASE("encoder engine: with PTP switched off the AES67 output says it needs the PTP clock") {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Bez PTP");
  st.aes67_output.enabled = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngineOptions opts = no_ptp();  // aes67_require_ptp by default
  opts.enable_sap = false;
  be::EncoderEngine engine(opts);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  bp::sleep_ns(500'000'000);
  CHECK(out.packets() == 0);
  const be::Aes67Status s = aes67_of(engine, "s1");
  CHECK(s.state == be::Aes67State::WaitingForPtp);
  CHECK(s.reason == "PTP wyłączony — wyjście AES67 wymaga zegara PTP");
}

TEST_CASE("encoder engine: after a lock the AES67 output keeps sending in holdover") {
  constexpr int kDomain = 87;
  LoopbackPtpMaster master(kDomain);
  std::string err;
  REQUIRE_MESSAGE(master.engine->start(&err), err);
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.ptp_domain = kDomain;
  be::StationConfig st = station("s1", "Radio Holdover");
  st.aes67_output.enabled = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngineOptions opts;  // PTP on, aes67_require_ptp by default
  opts.enable_sap = false;
  be::EncoderEngine engine(opts);
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(wait_for([&] { return engine.status().ptp.state == bam::PtpState::Locked; }, 40000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 2000));
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  REQUIRE(wait_for([&] { return out.packets() > 200; }, 5000));

  master.engine->stop();
  uint64_t last = out.packets();
  for (int i = 0; i < 4; ++i) {  // 2 s
    bp::sleep_ns(500'000'000);
    const uint64_t now = out.packets();
    CHECK(now > last);
    last = now;
  }
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Holdover; }, 10000));
  const be::Aes67Status s = aes67_of(engine, "s1");
  CHECK(s.reason == "zegar podtrzymany (brak mastera PTP)");
  const uint64_t in_holdover = out.packets();
  bp::sleep_ns(500'000'000);
  CHECK(out.packets() > in_holdover);
  CHECK(log_lines_with("Wyjście AES67: zegar podtrzymany") == 1);
}

TEST_CASE("encoder engine: an AES67 output sends when this encoder is the PTP master (aes67_require_ptp on)") {
  constexpr int kDomain = 96;
  be::EncoderConfig cfg = ptp_config(kDomain, bam::PtpRole::Preferred);
  be::StationConfig st = station("s1", "Radio Master");
  st.aes67_output.enabled = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngineOptions opts;  // PTP on, aes67_require_ptp by default
  opts.enable_sap = false;
  be::EncoderEngine engine(opts);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  CHECK(aes67_of(engine, "s1").state == be::Aes67State::WaitingForPtp);  // before it has qualified as master
  REQUIRE(wait_for([&] { return engine.status().ptp_master_self; }, 15000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 3000));
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  REQUIRE(wait_for([&] { return out.packets() > 200; }, 5000));
  CHECK(aes67_of(engine, "s1").reason.empty());

  // role back to slave: the clock is held (never silent after a lock), the output keeps sending
  cfg.ptp_role = bam::PtpRole::Slave;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Holdover; }, 5000));
  const uint64_t seen = out.packets();
  bp::sleep_ns(500'000'000);
  CHECK(out.packets() > seen);
}

TEST_CASE("encoder engine: a stalled Stereo Tool gives silence on the AES67 output and counts gaps, then the bypass refills it") {
  UseFake use;
  StDir dir("aes67_stall");
  const std::string group = "239.69.164.1";
  constexpr uint16_t kInPort = 15264;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.processing = processing("Half.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  REQUIRE(engine.put_preset("Half.sts", fake_preset(0.5, 64)).ok());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, sig_a);
  REQUIRE(processing_running(engine, "s1"));
  constexpr double kDms = (960 + 480 + 64 + 240 + 480 + 480) / 48.0;
  REQUIRE(wait_for([&] { return std::abs(aes67_of(engine, "s1").output_latency_ms - kDms) < 1e-6; }, 2000));
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  const be::Aes67Status before = aes67_of(engine, "s1");

  fake().set("process_sleep_us", 300000);  // stuck for 300 ms in every call
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").gaps > before.gaps; }, 3000));
  const uint64_t received = out.packets();
  CHECK(aes67_of(engine, "s1").packets > before.packets);
  // the worker bypasses after 200 ms behind: the content is back and the gaps stop
  bool stopped = false;
  uint64_t gaps = aes67_of(engine, "s1").gaps;
  int64_t since = bp::monotonic_ns();
  const int64_t deadline = since + 2'000'000'000;
  while (!stopped && bp::monotonic_ns() < deadline + 500'000'000) {
    bp::sleep_ns(50'000'000);
    const uint64_t g = aes67_of(engine, "s1").gaps;
    if (g != gaps) {
      gaps = g;
      since = bp::monotonic_ns();
      if (since > deadline) break;
    } else if (bp::monotonic_ns() - since >= 500'000'000) {
      stopped = true;
    }
  }
  CHECK_MESSAGE(stopped, "gaps still rising: " << gaps);
  CHECK(out.packets() > received);
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Bypass);
  fake().set("process_sleep_us", 0);
}

TEST_CASE("encoder engine: an AES67 multicast interface that failed is tried again") {
  // like a card that is not up yet when the service starts (an explicit interface_ip at boot)
  struct Seams {
    Seams() {
      be::detail::testing::fail_next_aes67_interfaces(1);
      be::detail::testing::set_input_retry_ms(300);
    }
    ~Seams() {
      be::detail::testing::fail_next_aes67_interfaces(0);
      be::detail::testing::set_input_retry_ms(0);
    }
  } seams;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = station("s1", "Radio Późna Karta");
  st.aes67_output.enabled = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::Aes67Status failed = aes67_of(engine, "s1");
  CHECK(failed.state == be::Aes67State::Error);
  CHECK(failed.reason == "nie można nadawać multicastu przez kartę 127.0.0.1");
  AesReceiver out(engine, failed.address);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 3000));
  CHECK(aes67_of(engine, "s1").reason.empty());
  CHECK(wait_for([&] { return out.packets() > 100; }, 5000));
  CHECK(log_lines_with("Wyjście AES67: nadawanie przez kartę 127.0.0.1 działa") == 1);
}

TEST_CASE("encoder engine: disabling the AES67 output stops its packets; a station without one sends none") {
  const std::string group = "239.69.165.1";
  constexpr uint16_t kInPort = 15265;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {aes67_station(group, kInPort), station("s2", "Radio Bez Wyjścia")};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, sig_a);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  const be::Aes67Status quiet = aes67_of(engine, "s2");
  CHECK(quiet.state == be::Aes67State::Off);
  REQUIRE(quiet.address != aes67_of(engine, "s1").address);
  AesReceiver out(engine, aes67_of(engine, "s1").address);
  AesReceiver none(engine, quiet.address);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  CHECK(none.packets() == 0);
  CHECK(aes67_of(engine, "s2").packets == 0);

  cfg.stations[0].aes67_output.enabled = false;
  engine.apply_config(ready(cfg));
  const be::Aes67Status s = aes67_of(engine, "s1");
  CHECK(s.state == be::Aes67State::Off);
  CHECK(s.packets == 0);
  bp::sleep_ns(100'000'000);
  const uint64_t p = out.packets();
  bp::sleep_ns(1'000'000'000);
  CHECK(out.packets() == p);
  CHECK(none.packets() == 0);
}

// ---- the meter wall: layout and levels (spec 2026-12-04 §5) ----

namespace {

// A 1 kHz sine at `db` dBFS peak, as a function of the absolute media-clock sample.
int32_t sine_at(double db, uint64_t t) {
  const double amp = std::pow(10.0, db / 20.0);
  return int32_t(std::lround(2147483647.0 * amp * std::sin(2.0 * 3.14159265358979323846 * 1000.0 * double(t) / 48000.0)));
}
int32_t sine_m6(uint64_t t, int) { return sine_at(-6.0, t); }
int32_t sine_m12(uint64_t t, int) { return sine_at(-12.0, t); }

const be::MeterLevel* level_of(const be::MeterLevels& l, const std::string& key) {
  for (const auto& lv : l.levels)
    if (lv.key == key) return &lv;
  return nullptr;
}

// Both sides of the meter `key` read `db` within ±1 dB.
bool meter_reads(const be::EncoderEngine& e, const std::string& key, double db) {
  const auto l = e.meter_levels();
  const auto* lv = level_of(l, key);
  return lv && std::fabs(lv->peak_db[0] - db) < 1.0 && std::fabs(lv->peak_db[1] - db) < 1.0;
}

}  // namespace

TEST_CASE("encoder engine: the meter layout lists only selected meters of enabled stations") {
  FakeIcecast server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.meter_reference_dbfs = -12;
  auto make_station = [&](const std::string& id, const std::string& name, uint16_t port) {
    be::StationConfig st = station(id, name);
    for (int i = 0; i < 2; ++i) {
      be::InputConfig in;
      in.name = "Wejście " + name + std::to_string(i);
      in.sdp = make_sdp("In" + std::to_string(i), "239.69.180." + std::to_string(i + 1), uint16_t(port + i));
      in.latency_us = 20000;
      st.inputs.push_back(in);
    }
    st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/" + id + ".ogg")};
    return st;
  };
  be::StationConfig s0 = make_station("s0", "Pierwsza", 15280);
  s0.inputs[0].meter = true;
  s0.inputs[0].name = "Antena";
  s0.meter_output = true;
  be::StationConfig s1 = make_station("s1", "Druga", 15284);  // enabled, nothing selected
  be::StationConfig s2 = make_station("s2", "Trzecia", 15288);
  s2.enabled = false;
  s2.inputs[0].meter = true;
  cfg.stations = {s0, s1, s2};
  cfg = ready(cfg);

  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::MeterLayout a = engine.meter_layout();
  CHECK(a.version > 0);
  CHECK(a.reference_dbfs == -12);
  REQUIRE(a.groups.size() == 1);
  CHECK(a.groups[0].station == "Pierwsza");
  REQUIRE(a.groups[0].meters.size() == 2);
  CHECK(a.groups[0].meters[0].key == "s0i0");
  CHECK(a.groups[0].meters[0].label == "Antena");
  CHECK_FALSE(a.groups[0].meters[0].output);
  CHECK(a.groups[0].meters[1].key == "s0o");
  CHECK(a.groups[0].meters[1].label == "wyjście");
  CHECK(a.groups[0].meters[1].output);

  // an input with no name takes "Wejście <n>"; another selection grows the version
  cfg.stations[1].inputs[1].meter = true;
  cfg.stations[1].inputs[1].name.clear();
  engine.apply_config(cfg);
  const be::MeterLayout b = engine.meter_layout();
  CHECK(b.version > a.version);
  REQUIRE(b.groups.size() == 2);
  CHECK(b.groups[1].station == "Druga");
  REQUIRE(b.groups[1].meters.size() == 1);
  CHECK(b.groups[1].meters[0].key == "s1i1");
  CHECK(b.groups[1].meters[0].label == "Wejście 2");

  // a change that no viewer sees (a stream bitrate) leaves the version alone
  cfg.stations[0].streams[0].bitrate_kbps = 256;
  engine.apply_config(cfg);
  CHECK(engine.meter_layout().version == b.version);
  // the reference level is part of the layout
  cfg.meter_reference_dbfs = -18;
  engine.apply_config(cfg);
  const be::MeterLayout c = engine.meter_layout();
  CHECK(c.version > b.version);
  CHECK(c.reference_dbfs == -18);
  // one level per meter, in the layout's order
  const be::MeterLevels l = engine.meter_levels();
  CHECK(l.version == c.version);
  REQUIRE(l.levels.size() == 3);
  CHECK(l.levels[0].key == "s0i0");
  CHECK(l.levels[1].key == "s0o");
  CHECK(l.levels[2].key == "s1i1");
  engine.stop();
}

TEST_CASE("encoder engine: a selected input that is disabled stays on the wall and reads no signal") {
  const std::string group = "239.69.184.1";
  constexpr uint16_t kInPort = 15285;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.aes67_output.enabled = false;
  be::InputConfig second;
  second.name = "Zapas";
  second.sdp = make_sdp("Zapas", "239.69.184.2", uint16_t(kInPort + 2));
  second.latency_us = 20000;
  second.meter = false;
  st.inputs.push_back(second);
  st.inputs[0].meter = true;
  st.inputs[1].meter = true;
  st.inputs[1].enabled = false;  // selected for the wall, but switched off
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::MeterLayout layout = engine.meter_layout();
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 2);  // the disabled input keeps its place
  CHECK(layout.groups[0].meters[0].key == "s0i0");
  CHECK(layout.groups[0].meters[1].key == "s0i1");
  AesSender send(engine, group, kInPort, sine_m6);
  REQUIRE(wait_for([&] { return meter_reads(engine, "s0i0", -6.0); }, 10000));
  {
    const be::MeterLevels l = engine.meter_levels();
    REQUIRE(l.version == layout.version);
    REQUIRE(l.levels.size() == 2);
    CHECK(l.levels[0].signal);
    CHECK_FALSE(l.levels[1].signal);
    CHECK(l.levels[1].peak_db[0] == -120.0f);
    CHECK(l.levels[1].peak_db[1] == -120.0f);
  }
  // switching the live input off while it is selected: the layout stays, the level goes to no signal
  cfg.stations[0].inputs[0].enabled = false;
  engine.apply_config(ready(cfg));
  CHECK(engine.meter_layout().version == layout.version);
  CHECK(wait_for([&] { return !engine.meter_levels().levels[0].signal; }, 5000));
  const be::MeterLevels off = engine.meter_levels();
  REQUIRE(off.levels.size() == 2);
  CHECK(off.levels[0].peak_db[0] == -120.0f);
  CHECK(off.levels[0].peak_db[1] == -120.0f);
  engine.stop();
}

TEST_CASE("encoder engine: meter levels follow the input and the station output") {
  const std::string group = "239.69.181.1";
  constexpr uint16_t kInPort = 15281;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.aes67_output.enabled = false;
  st.inputs[0].meter = true;
  st.inputs[0].gain_db = -10;  // the input meter reads before this gain, the output after it
  st.meter_output = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::MeterLayout layout = engine.meter_layout();
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 2);
  const std::string in_key = layout.groups[0].meters[0].key, out_key = layout.groups[0].meters[1].key;

  {  // nothing is sent yet: no signal, floor level
    const be::MeterLevels idle = engine.meter_levels();
    REQUIRE(idle.levels.size() == 2);
    CHECK_FALSE(idle.levels[0].signal);
    CHECK(idle.levels[0].peak_db[0] == -120.0f);
    CHECK(idle.levels[1].signal);  // the station runs
  }

  AesSender send(engine, group, kInPort, sine_m6);
  REQUIRE(wait_for(
      [&] {
        const auto l = engine.meter_levels();
        return l.levels.size() == 2 && l.levels[0].signal && meter_reads(engine, in_key, -6.0) &&
               meter_reads(engine, out_key, -16.0);
      },
      10000));
  const be::MeterLevels l = engine.meter_levels();
  CHECK(l.version == layout.version);
  CHECK(l.levels[0].signal);

  // reading does not reset: a run of reads never falls to the floor between two windows
  for (int i = 0; i < 20; ++i) {
    const auto lv = engine.meter_levels();
    CHECK(lv.levels[0].peak_db[0] > -7.0f);
    CHECK(lv.levels[1].peak_db[1] > -17.0f);
    bp::sleep_ns(2'000'000);
  }
  // the status keeps its own ~100 ms peaks, unchanged by the meter reads
  // the status peaks are published once per 50 ms meter window, so poll until they settle
  be::EncoderStatus status;
  wait_for(
      [&] {
        status = engine.status();
        return status.stations.size() == 1 && status.stations[0].inputs.size() == 1 &&
               status.stations[0].inputs[0].peak_db[0] == doctest::Approx(-6.0f).epsilon(0.2) &&
               status.stations[0].peak_db[0] == doctest::Approx(-16.0f).epsilon(0.1);
      },
      5000);
  REQUIRE(status.stations.size() == 1);
  REQUIRE(status.stations[0].inputs.size() == 1);
  CHECK(status.stations[0].inputs[0].peak_db[0] == doctest::Approx(-6.0f).epsilon(0.2));
  CHECK(status.stations[0].peak_db[0] == doctest::Approx(-16.0f).epsilon(0.1));

  send.stop = true;  // the sender goes quiet: the input has no signal after a second
  send.thread.join();
  CHECK(wait_for([&] { return !engine.meter_levels().levels[0].signal; }, 5000));
  CHECK(engine.meter_levels().levels[1].signal);  // the station output is still "running"
  engine.stop();
}

TEST_CASE("encoder engine: the output meter reads what the streams get with processing") {
  UseFake use;
  StDir dir("meter");
  const std::string group = "239.69.182.1";
  constexpr uint16_t kInPort = 15282;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.aes67_output.enabled = false;
  st.inputs[0].meter = true;
  st.meter_output = false;  // only the input is on the wall to begin with
  st.processing = processing("Plus6.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  REQUIRE(engine.put_preset("Plus6.sts", fake_preset(std::pow(10.0, 6.0 / 20.0), 64)).ok());  // +6 dB
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::MeterLayout first = engine.meter_layout();
  REQUIRE(first.groups.size() == 1);
  REQUIRE(first.groups[0].meters.size() == 1);  // the input only
  const std::string in_key = first.groups[0].meters[0].key;
  AesSender send(engine, group, kInPort, sine_m12);
  REQUIRE(processing_running(engine, "s1"));
  CHECK(wait_for([&] { return meter_reads(engine, in_key, -12.0); }, 10000));

  // the station output joins the wall while processing runs: only that setting changes, and the
  // worker starts measuring what it delivers
  cfg.stations[0].meter_output = true;
  engine.apply_config(ready(cfg));
  const be::MeterLayout layout = engine.meter_layout();
  CHECK(layout.version > first.version);
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 2);
  const std::string out_key = layout.groups[0].meters[1].key;
  CHECK(processing_of(engine, "s1").state == be::ProcessingState::Running);
  // through Stereo Tool: -12 dBFS in, +6 dB, so about -6 dBFS out
  CHECK(wait_for([&] { return meter_reads(engine, out_key, -6.0) && meter_reads(engine, in_key, -12.0); }, 10000));

  // switched off, the streams get the mix again: the output meter follows it
  cfg.stations[0].processing.enabled = false;
  engine.apply_config(ready(cfg));
  CHECK(wait_for([&] { return meter_reads(engine, out_key, -12.0) && meter_reads(engine, in_key, -12.0); }, 10000));
  engine.stop();
}

TEST_CASE("encoder engine: the output meter reads the unprocessed signal while processing is bypassed") {
  UseFake use;
  StDir dir("meterbypass");
  const std::string group = "239.69.183.1";
  constexpr uint16_t kInPort = 15283;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.aes67_output.enabled = false;
  st.meter_output = true;
  st.processing = processing("Plus6.sts");
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  REQUIRE(engine.put_preset("Plus6.sts", fake_preset(std::pow(10.0, 6.0 / 20.0), 64)).ok());  // +6 dB
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::MeterLayout layout = engine.meter_layout();
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 1);
  const std::string out_key = layout.groups[0].meters[0].key;
  CHECK(layout.groups[0].meters[0].output);
  AesSender send(engine, group, kInPort, sine_m12);
  REQUIRE(processing_running(engine, "s1"));
  CHECK(wait_for([&] { return meter_reads(engine, out_key, -6.0); }, 10000));  // -12 dBFS in, +6 dB

  // Stereo Tool fails: the worker bypasses (and is not retried on its own); the streams get the
  // unprocessed mix, and so does the meter
  fake().set("process_throws", 1);
  REQUIRE(wait_for([&] { return processing_of(engine, "s1").state == be::ProcessingState::Bypass; }, 5000));
  CHECK(wait_for([&] { return meter_reads(engine, out_key, -12.0); }, 10000));
  CHECK(engine.meter_layout().version == layout.version);  // the wall itself did not change
  fake().set("process_throws", 0);
  engine.stop();
}

#endif  // BAM_FAKE_STEREOTOOL_PATH

// ---- SAP announcements of the AES67 output, on 127.0.0.1 ----

namespace {

// Listens on the SAP group (loopback): every packet received so far.
struct SapListener {
  std::optional<bp::UdpSocket> sock;
  std::vector<bam::SapPacket> got;
  SapListener() {
    std::string err;
    sock = bp::UdpSocket::open(bam::kSapPort, &err);
    REQUIRE_MESSAGE(sock, err);
    REQUIRE_MESSAGE(sock->join(bam::kSapGroup, kLoopback, "", &err), err);
  }
  void poll() {
    std::vector<uint8_t> buf(4096);
    int n;
    while ((n = sock->recv(buf, nullptr)) >= 0)
      if (auto p = bam::parse_sap(std::span<const uint8_t>(buf.data(), size_t(n)))) got.push_back(*p);
  }
  // A packet (announcement or deletion) of the SDP's session name, not seen before `from`.
  bool wait_for_packet(bool deletion, const std::string& name, size_t from, bam::SapPacket* out, int ms = 2000) {
    return wait_for(
        [&] {
          poll();
          for (size_t i = from; i < got.size(); ++i) {
            const auto s = bam::parse_sdp(got[i].sdp);
            if (got[i].deletion == deletion && s.stream && s.stream->session_name == name) {
              *out = got[i];
              return true;
            }
          }
          return false;
        },
        ms);
  }
};

be::EncoderEngineOptions sap_options() {
  be::EncoderEngineOptions o = no_ptp();
  o.aes67_require_ptp = false;
  o.enable_sap = true;
  return o;
}

be::EncoderConfig sap_config(const std::string& group, uint16_t port) {
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {aes67_station(group, port)};
  return ready(cfg);
}

}  // namespace

TEST_CASE("AES67 output: announced by SAP with its SDP, withdrawn when disabled and at stop") {
  SapListener sap;
  be::EncoderConfig cfg = sap_config("239.69.170.1", 15270);
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  bam::SapPacket ann;
  REQUIRE(sap.wait_for_packet(false, "Radio AES67", 0, &ann));
  const auto parsed = bam::parse_sdp(ann.sdp);
  REQUIRE(parsed.stream);
  CHECK(parsed.stream->multicast_address == be::aes67_default_address(cfg.stations[0].processing.web_port_slot));
  CHECK(parsed.stream->frames_per_packet == 48);
  CHECK(parsed.stream->ptime_ms == doctest::Approx(1.0));
  CHECK(ann.hash == bam::sap_hash(ann.sdp));
  // disabled: a deletion with the same hash
  size_t from = sap.got.size();
  cfg.stations[0].aes67_output.enabled = false;
  engine.apply_config(cfg);
  bam::SapPacket del;
  REQUIRE(sap.wait_for_packet(true, "Radio AES67", from, &del));
  CHECK(del.hash == ann.hash);
  // enabled again, then stop: announced, then withdrawn
  from = sap.got.size();
  cfg.stations[0].aes67_output.enabled = true;
  engine.apply_config(cfg);
  REQUIRE(sap.wait_for_packet(false, "Radio AES67", from, &ann));
  from = sap.got.size();
  engine.stop();
  REQUIRE(sap.wait_for_packet(true, "Radio AES67", from, &del));
  CHECK(del.hash == ann.hash);
}

// Windows binds these sockets to the card, POSIX ignores the address, so only the call itself can be
// checked on every system: each caller hands the AoIP card to UdpSocket::open (via open_card_socket).
// A caller that passes "" (0.0.0.0) or opens the socket another way fails here.
TEST_CASE("encoder engine: inputs, PTP and SAP open their sockets on the AoIP card") {
  namespace dt = be::detail::testing;
  struct Restore {
    ~Restore() {
      dt::record_card_opens(false);
      dt::set_default_interface_hook({});
    }
  } restore;
  constexpr uint16_t kInPort = 15272;
  const auto run = [&](const std::string& configured_card) {
    be::EncoderConfig cfg = sap_config("239.69.172.1", kInPort);  // an input, and an AES67 output announced by SAP
    cfg.interface_ip = configured_card;
    be::EncoderEngineOptions opts = sap_options();
    opts.enable_ptp = true;
    dt::record_card_opens(true);
    be::EncoderEngine engine(opts);
    std::string err;
    REQUIRE_MESSAGE(engine.start(cfg, &err), err);
    const uint16_t ports[] = {kInPort, bam::kPtpEventPort, bam::kPtpGeneralPort, bam::kSapPort};
    CHECK(wait_for(
        [&] {
          for (uint16_t port : ports)
            if (!dt::last_card_open(port)) return false;
          return true;
        },
        5000));
    for (uint16_t port : ports) {
      const auto card = dt::last_card_open(port);
      REQUIRE_MESSAGE(card, "port " << port << ": no socket was opened through open_card_socket");
      CHECK_MESSAGE(*card == kLoopback, "port " << port << " was opened for card '" << *card << "'");
    }
    engine.stop();
  };
  SUBCASE("the card is chosen in the settings") { run(kLoopback); }
  SUBCASE("the card is automatic: the one the system picks") {
    dt::set_default_interface_hook([] { return std::string(kLoopback); });
    run("");
  }
}

// Ruling 1.7-R7: "aoip_bind_card": false is the 1.6 wildcard bind. Every caller then passes "" to
// UdpSocket::open, which open_card_socket records.
TEST_CASE("encoder engine: aoip_bind_card false opens the inputs, PTP and SAP sockets on 0.0.0.0") {
  namespace dt = be::detail::testing;
  struct Restore {
    ~Restore() { dt::record_card_opens(false); }
  } restore;
  constexpr uint16_t kInPort = 15278;
  be::EncoderConfig cfg = sap_config("239.69.178.1", kInPort);
  cfg.interface_ip = kLoopback;  // the card is still the multicast interface
  cfg.aoip_bind_card = false;
  be::EncoderEngineOptions opts = sap_options();
  opts.enable_ptp = true;
  dt::record_card_opens(true);
  be::EncoderEngine engine(opts);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const uint16_t ports[] = {kInPort, bam::kPtpEventPort, bam::kPtpGeneralPort, bam::kSapPort};
  CHECK(wait_for(
      [&] {
        for (uint16_t port : ports)
          if (!dt::last_card_open(port)) return false;
        return true;
      },
      5000));
  for (uint16_t port : ports) {
    const auto card = dt::last_card_open(port);
    REQUIRE_MESSAGE(card, "port " << port << ": no socket was opened through open_card_socket");
    CHECK_MESSAGE(card->empty(), "port " << port << " was opened for card '" << *card << "'");
  }
  // the input still works, on the wildcard socket joined on the card
  AesSender sender(engine, "239.69.178.1", kInPort, sig_a);
  CHECK(wait_for([&] {
    const auto in = engine.status().stations.at(0).inputs.at(0);
    return in.error.empty() && in.signal;
  }, 5000));
  engine.stop();
}

// A card whose address goes away (cable out, switch reboot, driver reset) and comes back: the
// sockets bound to it are opened again, the panel is not the engine's business (see the HTTP tests).
TEST_CASE("encoder engine: a card whose address goes away and returns gets its input, PTP and SAP sockets rebuilt") {
  namespace dt = be::detail::testing;
  struct Present {
    std::atomic<bool> up{true};
  };
  static Present present;
  present.up = true;
  struct Restore {
    ~Restore() {
      dt::record_card_opens(false);
      dt::set_address_present_hook({});
    }
  } restore;
  dt::set_address_present_hook([](const std::string& ip) { return ip != kLoopback || present.up.load(); });
  constexpr uint16_t kInPort = 15279;
  be::EncoderConfig cfg = sap_config("239.69.179.1", kInPort);  // the card is chosen: interface_ip = 127.0.0.1
  be::EncoderEngineOptions opts = sap_options();
  opts.enable_ptp = true;
  dt::record_card_opens(true);
  be::EncoderEngine engine(opts);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const uint16_t ports[] = {kInPort, bam::kPtpEventPort, bam::kPtpGeneralPort, bam::kSapPort};
  REQUIRE(wait_for(
      [&] {
        for (uint16_t port : ports)
          if (dt::card_open_count(port) == 0) return false;
        return true;
      },
      5000));
  const uint64_t receiver = engine.status().stations.at(0).inputs.at(0).receiver_id;
  std::map<uint16_t, int> before;
  for (uint16_t port : ports) before[port] = dt::card_open_count(port);

  // the address is gone for a while: nothing is rebuilt meanwhile
  present.up = false;
  bp::sleep_ns(2'500'000'000);
  for (uint16_t port : ports) CHECK_MESSAGE(dt::card_open_count(port) == before[port], "port " << port << " reopened while the card was gone");
  CHECK(engine.status().stations[0].inputs[0].receiver_id == receiver);

  // and back: every socket bound to the card is opened again
  present.up = true;
  CHECK(wait_for(
      [&] {
        for (uint16_t port : ports)
          if (dt::card_open_count(port) <= before[port]) return false;
        return true;
      },
      8000));
  for (uint16_t port : ports) CHECK_MESSAGE(dt::card_open_count(port) > before[port], "port " << port << " was not reopened");
  CHECK(engine.status().stations[0].inputs[0].receiver_id != receiver);
  AesSender sender(engine, "239.69.179.1", kInPort, sig_a);
  CHECK(wait_for([&] {
    const auto in = engine.status().stations.at(0).inputs.at(0);
    return in.error.empty() && in.signal;
  }, 5000));
  // a card that stays does not cause more rebuilds
  const int settled = dt::card_open_count(kInPort);
  bp::sleep_ns(2'500'000'000);
  CHECK(dt::card_open_count(kInPort) == settled);
  engine.stop();
}

// The same for the card the system picks (automatic): the address is the same when it returns.
TEST_CASE("encoder engine: the automatic card that goes away and returns at the same address gets its sockets rebuilt") {
  namespace dt = be::detail::testing;
  static std::atomic<bool> up;
  up = true;
  struct Restore {
    ~Restore() {
      dt::record_card_opens(false);
      dt::set_address_present_hook({});
      dt::set_default_interface_hook({});
    }
  } restore;
  dt::set_default_interface_hook([] { return up.load() ? std::string(kLoopback) : std::string(); });
  dt::set_address_present_hook([](const std::string& ip) { return ip != kLoopback || up.load(); });
  constexpr uint16_t kInPort = 15280;
  be::EncoderConfig cfg = sap_config("239.69.180.1", kInPort);
  cfg.interface_ip = "";  // automatic
  dt::record_card_opens(true);
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(wait_for([&] { return dt::card_open_count(kInPort) > 0; }, 5000));
  const int before = dt::card_open_count(kInPort);
  up = false;
  bp::sleep_ns(2'500'000'000);
  CHECK(dt::card_open_count(kInPort) == before);
  up = true;
  CHECK(wait_for([&] { return dt::card_open_count(kInPort) > before; }, 8000));
  engine.stop();
}

TEST_CASE("AES67 output: another device announcing the same address is reported, the address stays") {
  be::EncoderConfig cfg = sap_config("239.69.171.1", 15271);
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const be::Aes67Status before = aes67_of(engine, "s1");
  CHECK(before.conflict.empty());
  // a foreign device (another origin) announces the same address
  bam::SdpStream f;
  f.session_name = "Obcy nadajnik";
  f.origin_address = "127.0.0.2";
  f.multicast_address = before.address;
  f.ttl = 15;
  f.port = bam::kRtpPort;
  f.payload_type = 98;
  f.encoding = bam::Encoding::L24;
  f.sample_rate = 48000;
  f.channels = 2;
  f.frames_per_packet = 48;
  f.ptime_ms = 1.0;
  const std::string sdp = bam::generate_sdp(f, 0x1234, 1);
  std::string serr;
  auto tx = bp::UdpSocket::open(bam::kSapPort, &serr);
  REQUIRE_MESSAGE(tx, serr);
  tx->set_multicast_out(kLoopback, 1, true);
  const auto pkt = bam::build_sap(false, 0x1111, {127, 0, 0, 2}, sdp);
  REQUIRE(wait_for(
      [&] {
        tx->send_to(pkt, bam::kSapGroup, bam::kSapPort);
        return aes67_of(engine, "s1").conflict.find("Obcy nadajnik") != std::string::npos;
      },
      2000));
  const be::Aes67Status after = aes67_of(engine, "s1");
  CHECK(after.address == before.address);
  CHECK(after.state == be::Aes67State::Sending);
  CHECK(logged("ten sam adres ogłasza"));
  CHECK(after.conflict.find("127.0.0.2") != std::string::npos);
}

TEST_CASE("AES67 output: the SDP") {
  be::EncoderConfig cfg = sap_config("239.69.172.1", 15272);
  cfg.stations[0].aes67_output.ptime_us = 4000;
  cfg.stations[0].aes67_output.address = "239.69.172.9";
  cfg.stations[0].aes67_output.name = "Nazwa SDP";
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  CHECK_FALSE(engine.aes67_sdp("s1", &err));  // not running
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const auto sdp = engine.aes67_sdp("s1", &err);
  REQUIRE_MESSAGE(sdp, err);
  const auto parsed = bam::parse_sdp(*sdp);
  REQUIRE_MESSAGE(parsed.stream, parsed.error);
  CHECK(parsed.stream->multicast_address == "239.69.172.9");
  CHECK(parsed.stream->session_name == "Nazwa SDP");
  CHECK(parsed.stream->channels == 2);
  CHECK(parsed.stream->encoding == bam::Encoding::L24);
  CHECK(parsed.stream->frames_per_packet == 192);
  CHECK(parsed.stream->ptime_ms == doctest::Approx(4.0));
  CHECK(sdp->find("a=ts-refclk:") != std::string::npos);
}

namespace {

std::string foreign_sdp(const std::string& name, const std::string& origin, const std::string& address, uint64_t session_id) {
  bam::SdpStream f;
  f.session_name = name;
  f.origin_address = origin;
  f.multicast_address = address;
  f.ttl = 15;
  f.port = bam::kRtpPort;
  f.payload_type = 98;
  f.encoding = bam::Encoding::L24;
  f.sample_rate = 48000;
  f.channels = 2;
  f.frames_per_packet = 48;
  f.ptime_ms = 1.0;
  return bam::generate_sdp(f, session_id, 1);
}

}  // namespace

TEST_CASE("AES67 output: a foreign stream from the same computer (same origin, other session id) is a conflict") {
  be::EncoderConfig cfg = sap_config("239.69.173.1", 15273);
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  const std::string address = aes67_of(engine, "s1").address;
  std::string serr;
  auto tx = bp::UdpSocket::open(bam::kSapPort, &serr);
  REQUIRE_MESSAGE(tx, serr);
  tx->set_multicast_out(kLoopback, 1, true);
  const auto pkt = bam::build_sap(false, 0x2222, {127, 0, 0, 1}, foreign_sdp("Master na tym komputerze", kLoopback, address, 0x1234));
  REQUIRE(wait_for(
      [&] {
        tx->send_to(pkt, bam::kSapGroup, bam::kSapPort);
        return aes67_of(engine, "s1").conflict.find("Master na tym komputerze") != std::string::npos;
      },
      2000));
  CHECK(aes67_of(engine, "s1").conflict.find("127.0.0.1") != std::string::npos);
}

TEST_CASE("AES67 output: its own announcement is not a conflict") {
  SapListener sap;
  be::EncoderConfig cfg = sap_config("239.69.174.1", 15274);
  const size_t warnings = log_lines_with("ten sam adres ogłasza");
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  bam::SapPacket ann;
  REQUIRE(sap.wait_for_packet(false, "Radio AES67", 0, &ann));  // it looped back to every listener
  bp::sleep_ns(1'000'000'000);
  CHECK(aes67_of(engine, "s1").conflict.empty());
  CHECK(log_lines_with("ten sam adres ogłasza") == warnings);
}

TEST_CASE("AES67 output: waiting for PTP, nothing is announced") {
  SapListener sap;
  be::EncoderConfig cfg = sap_config("239.69.175.1", 15275);
  be::EncoderEngineOptions o = sap_options();
  o.aes67_require_ptp = true;  // no PTP master on loopback
  be::EncoderEngine engine(o);
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::WaitingForPtp; }, 2000));
  bam::SapPacket p;
  CHECK_FALSE(sap.wait_for_packet(false, "Radio AES67", 0, &p, 1500));
}

TEST_CASE("AES67 output: without an AES67 output the encoder sends no SAP") {
  SapListener sap;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {station("s1", "Radio 1.1")};
  cfg.stations[0].inputs = {};
  be::InputConfig a;
  a.sdp = make_sdp("Wejście", "239.69.176.1", 15276);
  cfg.stations[0].inputs = {a};
  cfg = ready(cfg);
  be::EncoderEngine engine(sap_options());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  bp::sleep_ns(1'500'000'000);
  sap.poll();
  CHECK(sap.got.empty());
}

TEST_CASE("AES67 output: after an interface change its own old announcement is not a conflict") {
  SapListener sap;
  const std::string sdp1 = foreign_sdp("Własny", kLoopback, "239.69.177.1", 0x42454E01);
  const std::string sdp2 = foreign_sdp("Własny", "127.0.0.2", "239.69.177.1", 0x42454E01);
  be::detail::Aes67Sap own;
  own.set_announcements(kLoopback, {{"s1", sdp1}});
  // the entry exists: seen from another origin it reads as foreign
  REQUIRE(wait_for([&] { return !own.conflict("239.69.177.1", "127.0.0.2").empty(); }, 2000));
  own.set_announcements("127.0.0.2", {{"s1", sdp2}});
  bp::sleep_ns(1'000'000'000);
  CHECK(own.conflict("239.69.177.1", "127.0.0.2").empty());
}

// ---- the station's source selector (spec §6): pure logic in simulated time ----

namespace {

using Obs = be::SourceSelector::Observation;
constexpr double kLoud = -20.0;    // above the default -50 dBFS threshold
constexpr double kQuiet = -80.0;   // below it
constexpr Obs kGood{true, kLoud};
constexpr Obs kGone{false, -120.0};
constexpr Obs kSilent{true, kQuiet};

be::SourceConfig failover_config(be::StationSource primary = be::StationSource::Aes67) {
  be::SourceConfig c;
  c.primary = primary;
  c.failover = true;
  c.silence_dbfs = -50;
  c.silence_s = 10;
  c.return_s = 10;
  return c;
}

// Steps a selector in 125 ms ticks with fixed observations; returns the first tick (seconds from
// `*t` at the call) at which the playing source changed, or -1 when it did not within `seconds`.
struct Sim {
  be::SourceSelector sel;
  double t = 100.0;  // ticks of 0.125 s: exact in binary, so the 2 s and 10 s limits are met exactly
  std::string reason;  // of the last change
  explicit Sim(be::SourceConfig c) : sel(c) {}
  double run(Obs aes, Obs ice, double seconds) {
    const double t0 = t;
    const be::StationSource before = sel.playing();
    for (int i = 0; i < int(std::lround(seconds * 8)); ++i) {
      t += 0.125;
      std::string r;
      const be::StationSource now = sel.update(aes, ice, t, &r);
      if (now != before) {
        reason = r;
        return t - t0;
      }
      CHECK(r.empty());
    }
    return -1;
  }
};

}  // namespace

TEST_CASE("encoder engine: source selector without failover always plays the main source") {
  for (auto primary : {be::StationSource::Aes67, be::StationSource::Icecast}) {
    be::SourceConfig c = failover_config(primary);
    c.failover = false;
    Sim sim(c);
    CHECK(sim.run(kGone, kGood, 60) < 0);
    CHECK(sim.run(kGood, kGone, 60) < 0);
    CHECK(sim.run(kSilent, kSilent, 60) < 0);
    CHECK(sim.sel.playing() == primary);
    CHECK_FALSE(sim.sel.on_backup());
  }
}

TEST_CASE("encoder engine: source selector fails over after 2 s without a signal, not before") {
  Sim sim(failover_config());
  CHECK(sim.run(kGood, kGood, 3) < 0);  // all fine
  const double after = sim.run(kGone, kGood, 5);
  CHECK(after == doctest::Approx(2.0).epsilon(0.07));  // 2 s: the tick that reaches it
  CHECK(sim.sel.playing() == be::StationSource::Icecast);
  CHECK(sim.sel.on_backup());
  CHECK(sim.reason == "brak sygnału AES67");
}

TEST_CASE("encoder engine: source selector: a gap shorter than 2 s is no failover") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 3);
  CHECK(sim.run(kGone, kGood, 1.9) < 0);
  CHECK(sim.run(kGood, kGood, 30) < 0);  // the gap is over: the 2 s count is gone
  CHECK(sim.run(kGone, kGood, 1.9) < 0);
}

TEST_CASE("encoder engine: source selector fails over after silence_s of quiet, with the silence reason") {
  Sim sim(failover_config());
  CHECK(sim.run(kGood, kGood, 3) < 0);
  const double after = sim.run(kSilent, kGood, 15);
  // the last loud tick was just before: the quiet counts from there
  CHECK(after == doctest::Approx(10.0).epsilon(0.02));
  CHECK(sim.sel.playing() == be::StationSource::Icecast);
  CHECK(sim.reason == "cisza na wejściach AES67");
}

TEST_CASE("encoder engine: source selector counts every tick above the threshold, at the threshold it is silent") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 1);
  // one loud tick every 5 s keeps the main source ok (the window is 10 s)
  for (int i = 0; i < 6; ++i) {
    CHECK(sim.run(kSilent, kGood, 4.9) < 0);
    CHECK(sim.run(kGood, kGood, 0.1) < 0);
  }
  // exactly the threshold is not above it
  Sim edge(failover_config());
  edge.run(kGood, kGood, 1);
  CHECK(edge.run(Obs{true, -50.0}, kGood, 15) > 0);
  Sim above(failover_config());
  above.run(kGood, kGood, 1);
  CHECK(above.run(Obs{true, -49.9}, kGood, 30) < 0);
}

TEST_CASE("encoder engine: source selector uses the configured threshold and silence time") {
  be::SourceConfig c = failover_config();
  c.silence_dbfs = -30;
  c.silence_s = 4;
  Sim sim(c);
  sim.run(kGood, kGood, 1);
  CHECK(sim.run(Obs{true, -35.0}, kGood, 10) == doctest::Approx(4.0).epsilon(0.03));
  CHECK(sim.reason == "cisza na wejściach AES67");
}

TEST_CASE("encoder engine: source selector does not switch to a backup that is not ok") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 1);
  CHECK(sim.run(kGone, kGone, 30) < 0);        // both gone: the main source stays
  CHECK(sim.run(kGone, kSilent, 30) < 0);      // the backup has a signal but was never loud
  CHECK(sim.run(kGone, kGood, 5) > 0);         // now it is ok: over it goes
  CHECK(sim.sel.on_backup());
}

TEST_CASE("encoder engine: source selector: a backup that was loud within silence_s counts as ok, an older one does not") {
  Sim recent(failover_config());
  recent.run(kGood, kGood, 1);
  recent.run(kGood, kSilent, 5);  // the backup is silent now, but was loud 5 s ago
  CHECK(recent.run(kGone, kSilent, 5) == doctest::Approx(2.0).epsilon(0.07));
  CHECK(recent.sel.on_backup());
  Sim old(failover_config());
  old.run(kGood, kGood, 1);
  old.run(kGood, kSilent, 12);  // loud 12 s ago: not ok
  CHECK(old.run(kGone, kSilent, 10) < 0);
  CHECK(old.run(kGone, kGood, 2) > 0);  // loud again: now it is
}

TEST_CASE("encoder engine: source selector returns after return_s of an ok main source") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 1);
  REQUIRE(sim.run(kGone, kGood, 5) > 0);
  CHECK(sim.run(kGone, kGood, 20) < 0);  // main still gone: stays on the backup
  const double back = sim.run(kGood, kGood, 20);
  CHECK(back == doctest::Approx(10.0).epsilon(0.03));
  CHECK(sim.sel.playing() == be::StationSource::Aes67);
  CHECK_FALSE(sim.sel.on_backup());
  CHECK(sim.reason == "powrót do głównego źródła");
}

TEST_CASE("encoder engine: source selector: a short dropout of the main source restarts the return timer") {
  be::SourceConfig c = failover_config();
  c.return_s = 5;
  Sim sim(c);
  sim.run(kGood, kGood, 1);
  REQUIRE(sim.run(kGone, kGood, 5) > 0);
  CHECK(sim.run(kGood, kGood, 4.5) < 0);  // 4.5 s of 5
  CHECK(sim.run(kGone, kGood, 0.1) < 0);  // one tick without a signal
  CHECK(sim.run(kGood, kGood, 4.5) < 0);  // the count is back at 4.5 s, not 9
  CHECK(sim.run(kGood, kGood, 1) > 0);
}

TEST_CASE("encoder engine: source selector: a main source that is back but silent does not take over") {
  be::SourceConfig c = failover_config();
  c.return_s = 3;
  Sim sim(c);
  sim.run(kGood, kGood, 1);
  REQUIRE(sim.run(kGone, kGood, 5) > 0);
  CHECK(sim.run(kSilent, kGood, 30) < 0);  // a signal without sound is not "ok"
  CHECK(sim.run(kGood, kGood, 5) > 0);
}

TEST_CASE("encoder engine: source selector: both sources bad on the backup puts the main source back") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 1);
  REQUIRE(sim.run(kGone, kGood, 5) > 0);
  CHECK(sim.run(kGone, kGone, 5) > 0);  // the backup is gone for 2 s too
  CHECK(sim.sel.playing() == be::StationSource::Aes67);
  CHECK(sim.reason == "brak sygnału na obu źródłach");
  CHECK(sim.run(kGone, kGone, 30) < 0);  // and stays there (no flapping)
}

TEST_CASE("encoder engine: source selector with Icecast as the main source names the Icecast reasons") {
  Sim a(failover_config(be::StationSource::Icecast));
  a.run(kGood, kGood, 1);
  REQUIRE(a.run(kGood, kGone, 5) > 0);
  CHECK(a.sel.playing() == be::StationSource::Aes67);
  CHECK(a.reason == "brak strumienia Icecast");
  Sim b(failover_config(be::StationSource::Icecast));
  b.run(kGood, kGood, 1);
  REQUIRE(b.run(kGood, kSilent, 15) > 0);
  CHECK(b.reason == "cisza w strumieniu Icecast");
  CHECK(b.run(kGood, kGood, 15) > 0);  // Icecast ok again for return_s
  CHECK(b.sel.playing() == be::StationSource::Icecast);
}

TEST_CASE("encoder engine: source selector: a new main source or failover off takes effect at once, other edits keep the state") {
  Sim sim(failover_config());
  sim.run(kGood, kGood, 1);
  REQUIRE(sim.run(kGone, kGood, 5) > 0);
  be::SourceConfig c = failover_config();
  c.silence_s = 30;  // an edit of the times only
  sim.sel.set_config(c);
  CHECK(sim.sel.on_backup());
  CHECK(sim.sel.playing() == be::StationSource::Icecast);
  c.failover = false;
  sim.sel.set_config(c);
  CHECK_FALSE(sim.sel.on_backup());
  CHECK(sim.sel.playing() == be::StationSource::Aes67);
  c = failover_config(be::StationSource::Icecast);
  sim.sel.set_config(c);
  CHECK(sim.sel.playing() == be::StationSource::Icecast);
}

TEST_CASE("encoder engine: source selector: a main source with a signal that never was loud fails after silence_s") {
  Sim sim(failover_config());
  CHECK(sim.run(kSilent, kGood, 15) == doctest::Approx(10.0).epsilon(0.03));
  CHECK(sim.reason == "cisza na wejściach AES67");
}

TEST_CASE("encoder engine: source selector: nothing is ok before the first observation") {
  be::SourceSelector sel(failover_config());
  std::string r;
  CHECK(sel.update(kGone, kGone, 1.0, &r) == be::StationSource::Aes67);
  CHECK(r.empty());
  CHECK(sel.playing() == be::StationSource::Aes67);
}

// ---- the station's Icecast input as a source: switching, failover, the meter (spec §6) ----
//
// The station's two sources are told apart by their frequency: the AES67 input carries a 500 Hz
// tone, the Icecast stream (a fake server on 127.0.0.1 serving FLAC in Ogg) a 1200 Hz tone, both
// -12 dBFS. Both periods divide a 480-frame window, so the tone's level in a window is exact.

namespace {

constexpr double kPi2 = 6.283185307179586;
constexpr uint64_t kSrcD = 960 + 480 + 480;  // the AES67 output's delay: receive latency 20 ms + tick + margin
constexpr double kFull = 2147483648.0;

// 500 Hz, period 96 frames, a function of the media sample. The sender's packets of 48 frames start
// at zero crossings, so a link that stops cuts a tone that is already at zero (the outages of
// these tests make no click of their own).
int32_t tone_aes(uint64_t t, int) {
  return l24(int32_t(std::lround(0.25 * 2147483647.0 * std::sin(kPi2 * double(t % 96) / 96.0))));
}

// Back to the default reconnect schedule when a test ends, also on a failed REQUIRE.
struct IceRetry {
  explicit IceRetry(int ms) { be::testing::set_icecast_input_retry_schedule_ms({ms}); }
  ~IceRetry() { be::testing::set_icecast_input_retry_schedule_ms({}); }
};

// A fake Icecast server on 127.0.0.1 that streams a 1200 Hz tone, -12 dBFS, as FLAC in Ogg, at
// real time with `lead_s` of audio sent ahead at the start. drop() ends the running connections
// (they are served again at once), refuse() answers new ones with 404 until it is switched off.
class ToneServer {
 public:
  explicit ToneServer(double lead_s = 1.3) : lead_s_(lead_s) {
    std::string err;
    auto l = bp::TcpListener::listen(kLoopback, 0, &err);
    REQUIRE_MESSAGE(l, err);
    listener_ = std::move(*l);
    acceptor_ = std::thread([this] { accept_loop(); });
  }
  ~ToneServer() {
    stop_ = true;
    if (acceptor_.joinable()) acceptor_.join();
    for (auto& t : serving_)
      if (t.joinable()) t.join();
  }
  std::string url() const { return "http://127.0.0.1:" + std::to_string(listener_.port()) + "/live.ogg"; }
  void drop() { ++generation_; }
  void refuse(bool on) { refuse_ = on; }
  int connections() const { return connections_; }

 private:
  void accept_loop() {
    while (!stop_) {
      auto s = listener_.accept(50);
      if (!s) continue;
      ++connections_;
      serving_.emplace_back([this, st = std::make_shared<bp::TcpStream>(std::move(*s)), gen = generation_.load()] { serve(*st, gen); });
    }
  }
  static bool send(bp::TcpStream& s, const std::vector<uint8_t>& b) {
    return b.empty() || s.send_all({b.data(), b.size()}, 5000);
  }
  void serve(bp::TcpStream& s, uint64_t gen) {
    std::string req;
    std::vector<uint8_t> buf(2048);
    const int64_t deadline = bp::monotonic_ns() + 3'000'000'000;
    while (req.find("\r\n\r\n") == std::string::npos && bp::monotonic_ns() < deadline && !stop_) {
      const int n = s.recv_some(buf, 50);
      if (n < 0) return;
      req.append(reinterpret_cast<const char*>(buf.data()), size_t(n));
    }
    if (refuse_) {
      const std::string no = "HTTP/1.0 404 Not Found\r\n\r\n";
      send(s, std::vector<uint8_t>(no.begin(), no.end()));
      return;
    }
    const std::string head = "HTTP/1.0 200 OK\r\nContent-Type: audio/ogg\r\nicy-name: test\r\n\r\n";
    if (!send(s, std::vector<uint8_t>(head.begin(), head.end()))) return;
    auto enc = be::make_encoder(be::Codec::Flac);
    REQUIRE(enc);
    std::string err;
    REQUIRE_MESSAGE(enc->open({be::Codec::Flac, 0, 48000, 2}, &err), err);
    const int64_t start = bp::monotonic_ns();
    uint64_t sent = 0;
    std::vector<float> pcm;
    std::vector<uint8_t> out;
    while (!stop_ && generation_ == gen) {
      const double elapsed = double(bp::monotonic_ns() - start) / 1e9;
      const uint64_t target = uint64_t((elapsed + lead_s_) * 48000.0);
      while (sent < target) {
        const size_t n = size_t(std::min<uint64_t>(4800, target - sent));
        pcm.resize(n * 2);
        for (size_t i = 0; i < n; ++i)
          // a phase of 7 frames: the station's blocks (480 frames, a multiple of the period) end at a
          // high point of the tone, so that a cut there would be a step, not a zero crossing
          pcm[i * 2] = pcm[i * 2 + 1] = float(0.25 * std::sin(kPi2 * double((sent + i + 7) % 40) / 40.0));
        out.clear();
        enc->encode(pcm.data(), n, out);
        if (!send(s, out)) return;
        sent += n;
      }
      bp::sleep_ns(10'000'000);
    }
  }

  const double lead_s_;
  bp::TcpListener listener_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> refuse_{false};
  std::atomic<uint64_t> generation_{0};
  std::atomic<int> connections_{0};
  std::thread acceptor_;
  std::vector<std::thread> serving_;  // the accepting thread only
};

// One station: the AES67 input (500 Hz tone from AesSender) and the AES67 output, plus the Icecast
// input at `url`.
be::StationConfig source_station(const std::string& group, uint16_t port, const std::string& url) {
  be::StationConfig st = aes67_station(group, port);
  st.icecast_input.enabled = true;
  st.icecast_input.url = url;
  return st;
}

be::StationStatus status_of(const be::EncoderEngine& e, const std::string& id) {
  for (auto& st : e.status().stations)
    if (st.id == id) return st;
  FAIL("no station " << id);
  return {};
}

bool ice_playing(const be::EncoderEngine& e, const std::string& id) {
  const auto st = status_of(e, id).icecast_input;
  return st.state == be::IcecastInputStatus::State::Playing && st.buffer.playing;
}

bool playing_source(const be::EncoderEngine& e, const std::string& id, be::StationSource src) {
  return status_of(e, id).source_playing == src;
}

using Frames = std::vector<std::array<int32_t, 2>>;
constexpr size_t kWin = 480;

// The level (0..1 of full scale) of a 500 Hz and a 1200 Hz tone in the left side of window w.
struct Tones {
  double a500 = 0, a1200 = 0;
};
Tones tones_in(const Frames& rec, size_t w) {
  double s5 = 0, c5 = 0, s12 = 0, c12 = 0;
  for (size_t i = 0; i < kWin; ++i) {
    const double x = double(rec[w * kWin + i][0]) / kFull;
    s5 += x * std::sin(kPi2 * 500.0 * double(i) / 48000.0);
    c5 += x * std::cos(kPi2 * 500.0 * double(i) / 48000.0);
    s12 += x * std::sin(kPi2 * 1200.0 * double(i) / 48000.0);
    c12 += x * std::cos(kPi2 * 1200.0 * double(i) / 48000.0);
  }
  return {2.0 * std::hypot(s5, c5) / kWin, 2.0 * std::hypot(s12, c12) / kWin};
}

enum class Heard { Aes, Ice, Quiet, Mixed };
Heard heard_in(const Frames& rec, size_t w) {
  const Tones t = tones_in(rec, w);
  if (t.a500 > 0.05 && t.a1200 < 0.02) return Heard::Aes;
  if (t.a1200 > 0.05 && t.a500 < 0.02) return Heard::Ice;
  if (t.a500 < 0.02 && t.a1200 < 0.02) return Heard::Quiet;
  return Heard::Mixed;
}

// The largest step between neighbouring frames, either side, as a fraction of full scale.
double max_step(const Frames& rec, size_t from = 0, size_t to = SIZE_MAX) {
  double m = 0;
  to = std::min(to, rec.size());
  for (size_t i = from + 1; i < to; ++i)
    for (int ch = 0; ch < 2; ++ch) m = std::max(m, std::fabs(double(rec[i][ch]) - double(rec[i - 1][ch])) / kFull);
  return m;
}
// 1200 Hz at 0.25 steps 0.0393 per frame, plus the crossfade's own slope (0.25 over 240 frames, twice)
constexpr double kStepBound = 0.07;

// What the recording heard, window by window, as a string: "A" AES67, "I" Icecast, "." quiet, "x" mixed.
std::string heard_map(const Frames& rec) {
  std::string m;
  for (size_t w = 0; w < rec.size() / kWin; ++w) {
    switch (heard_in(rec, w)) {
      case Heard::Aes: m += 'A'; break;
      case Heard::Ice: m += 'I'; break;
      case Heard::Quiet: m += '.'; break;
      case Heard::Mixed: m += 'x'; break;
    }
  }
  return m;
}
// the map with runs collapsed: "AIAIA"
std::string runs_of(const std::string& map) {
  std::string r;
  for (char c : map)
    if (c != 'x' && (r.empty() || r.back() != c)) r += c;
  return r;
}

// Every window of `rec` that the map calls AES67 and whose neighbours do too carries the AES67
// tone bit for bit at the output delay: nothing repeated, nothing skipped. `from` is the media
// position of rec[0].
size_t aes_windows_exact(const Frames& rec, uint64_t from, const std::string& map) {
  size_t checked = 0;
  for (size_t w = 1; w + 1 < map.size(); ++w) {
    if (map[w - 1] != 'A' || map[w] != 'A' || map[w + 1] != 'A') continue;
    for (size_t i = 0; i < kWin; ++i)
      for (int ch = 0; ch < 2; ++ch) {
        const uint64_t t = from + w * kWin + i;
        REQUIRE(rec[w * kWin + i][ch] == tone_aes(t - kSrcD, ch));
      }
    ++checked;
  }
  return checked;
}

}  // namespace

TEST_CASE("encoder engine: Icecast as the main source: the AES67 output carries the Icecast tone") {
  const std::string group = "239.69.190.1";
  constexpr uint16_t kInPort = 15290;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.primary = be::StationSource::Icecast;
  st.icecast_input.meter = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
  CHECK_FALSE(status_of(engine, "s1").on_backup);
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  out.start_recording(media_now(engine));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  REQUIRE(rec.size() >= kWin * 50);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map.substr(0, 60));
  CHECK(runs_of(map) == "I");  // only the Icecast tone, on every window, from the first to the last
  CHECK(map.find('x') == std::string::npos);
  const Tones t = tones_in(rec, 20);
  CHECK(t.a1200 == doctest::Approx(0.25).epsilon(0.05));
  // the status: the Icecast signal's level before its gain, and the meter wall's
  const auto ss = status_of(engine, "s1");
  CHECK(ss.icecast_peak_db[0] == doctest::Approx(-12.0).epsilon(0.1));
  CHECK(ss.icecast_input.state == be::IcecastInputStatus::State::Playing);
  CHECK(ss.icecast_input.info.codec == "FLAC");
  const auto layout = engine.meter_layout();
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 1);
  CHECK(layout.groups[0].meters[0].key == "s0c");
  CHECK(layout.groups[0].meters[0].label == "Icecast");
  CHECK_FALSE(layout.groups[0].meters[0].output);
  REQUIRE(wait_for([&] { return meter_reads(engine, "s0c", -12.0); }, 3000));
  const auto levels = engine.meter_levels();
  REQUIRE(level_of(levels, "s0c"));
  CHECK(level_of(levels, "s0c")->signal);
}

TEST_CASE("encoder engine: switching the main source crossfades: no click, nothing repeated") {
  const std::string group = "239.69.190.2";
  constexpr uint16_t kInPort = 15291;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {source_station(group, kInPort, server.url())};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));

  auto set_main = [&](be::StationSource src) {
    cfg.stations[0].source.primary = src;
    engine.apply_config(ready(cfg));
    CHECK(playing_source(engine, "s1", src));
  };
  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  set_main(be::StationSource::Icecast);
  wait_media(engine, 3 * 48000 / 2);
  set_main(be::StationSource::Aes67);
  wait_media(engine, 3 * 48000 / 2);
  set_main(be::StationSource::Icecast);
  wait_media(engine, 48000);
  set_main(be::StationSource::Aes67);
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  REQUIRE(rec.size() > 6 * 48000);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  CHECK(runs_of(map) == "AIAIA");
  CHECK(out.rx->stats().overruns == 0);  // the receiver dropped nothing: a failure below is the station's
  CHECK(aes67_of(engine, "s1").gaps == 0);
  // each switch is a ramp of 5 ms: at most two windows hold both tones
  size_t mixed_run = 0, longest_mixed = 0;
  for (char c : map) {
    mixed_run = c == 'x' ? mixed_run + 1 : 0;
    longest_mixed = std::max(longest_mixed, mixed_run);
  }
  CHECK(longest_mixed <= 2);
  CHECK(max_step(rec) < kStepBound);
  // the AES67 stretches are the input bit for bit at the output delay, also after the way back
  CHECK(aes_windows_exact(rec, from, map) > 40);
  CHECK(logged("źródło stacji zmienione na Icecast (przyczyna: zmiana ustawień)"));
}

TEST_CASE("encoder engine: failover to Icecast when the AES67 signal is gone, and back after return_s") {
  const std::string group = "239.69.190.3";
  constexpr uint16_t kInPort = 15292;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.failover = true;
  st.source.silence_s = 2;
  st.source.return_s = 2;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  // both sources fine for a while: the main one plays, nothing flaps
  bp::sleep_ns(3'000'000'000);
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
  CHECK_FALSE(status_of(engine, "s1").on_backup);
  CHECK(status_of(engine, "s1").source_reason.empty());

  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  // the studio fails: the sender stops
  const int64_t stopped = bp::monotonic_ns();
  sender.paused = true;
  REQUIRE(wait_for([&] { return status_of(engine, "s1").on_backup; }, 15000));
  const double switched_s = double(bp::monotonic_ns() - stopped) / 1e9;
  MESSAGE("failover " << switched_s << " s after the last packet");
  CHECK(switched_s > 1.5);  // 2 s without packets (the sender sent up to 0.2 s ahead of the clock)
  CHECK(switched_s < 6.0);
  CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
  CHECK(status_of(engine, "s1").source_reason == "brak sygnału AES67");
  CHECK(logged("źródło stacji zmienione na Icecast (przyczyna: brak sygnału AES67)"));
  wait_media(engine, 2 * 48000);
  // the studio comes back; the main source returns after return_s of good signal, not before
  const int64_t restarted = bp::monotonic_ns();
  sender.paused = false;
  REQUIRE(wait_for([&] { return !status_of(engine, "s1").on_backup; }, 15000));
  const double back_s = double(bp::monotonic_ns() - restarted) / 1e9;
  MESSAGE("return " << back_s << " s after the sender restarted");
  CHECK(back_s > 1.5);
  CHECK(back_s < 8.0);
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
  CHECK(status_of(engine, "s1").source_reason == "powrót do głównego źródła");
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  // AES67 tone, then (after the sender's silence) the Icecast tone, then AES67 again
  // (the quiet between them: the output is silent until the failover is decided, 2 s after the last packet)
  CHECK(runs_of(map) == "A.IA");
  CHECK(max_step(rec) < kStepBound);
}

TEST_CASE("encoder engine: a lost Icecast stream is faded out, never cut, and comes back") {
  const std::string group = "239.69.190.4";
  constexpr uint16_t kInPort = 15293;
  IceRetry retry(300);
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.primary = be::StationSource::Icecast;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  // several cuts, so that one at a lucky phase of the tone cannot hide a click
  out.start_recording(media_now(engine));
  for (int i = 0; i < 4; ++i) {
    wait_media(engine, 24000);
    server.refuse(true);
    server.drop();
    REQUIRE(wait_for([&] { return !ice_playing(engine, "s1"); }, 5000));
    wait_media(engine, 24000);
    server.refuse(false);
    REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  }
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  CHECK(runs_of(map) == "I.I.I.I.I");
  CHECK(max_step(rec) < kStepBound);
  CHECK(server.connections() >= 5);
  CHECK(aes67_of(engine, "s1").gaps == 0);
}

TEST_CASE("encoder engine: removing the Icecast input while it plays fades it out and leaves the AES67 signal") {
  const std::string group = "239.69.190.5";
  constexpr uint16_t kInPort = 15294;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.primary = be::StationSource::Icecast;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  cfg.stations[0].icecast_input.enabled = false;
  cfg.stations[0].source.primary = be::StationSource::Aes67;
  engine.apply_config(ready(cfg));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  CHECK(runs_of(map) == "IA");
  CHECK(max_step(rec) < kStepBound);
  const auto ss = status_of(engine, "s1");
  CHECK(ss.icecast_input.state == be::IcecastInputStatus::State::Off);
  CHECK(ss.source_playing == be::StationSource::Aes67);
  CHECK(aes_windows_exact(rec, from, map) > 40);
  // the input is gone: the meter has nothing, the layout has no Icecast meter
  cfg.stations[0].icecast_input.meter = true;
  engine.apply_config(ready(cfg));
  const auto levels = engine.meter_levels();
  REQUIRE(level_of(levels, "s0c"));
  CHECK_FALSE(level_of(levels, "s0c")->signal);
}

TEST_CASE("encoder engine: a station without an Icecast input has the AES67 source, no Icecast meter and an idle status") {
  const std::string group = "239.69.190.6";
  constexpr uint16_t kInPort = 15295;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.inputs[0].meter = true;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  const auto ss = status_of(engine, "s1");
  CHECK(ss.source_playing == be::StationSource::Aes67);
  CHECK_FALSE(ss.on_backup);
  CHECK(ss.source_reason.empty());
  CHECK(ss.icecast_input.state == be::IcecastInputStatus::State::Off);
  CHECK(ss.icecast_peak_db[0] == -120.0f);
  const auto layout = engine.meter_layout();
  REQUIRE(layout.groups.size() == 1);
  REQUIRE(layout.groups[0].meters.size() == 1);
  CHECK(layout.groups[0].meters[0].key == "s0i0");
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  // as before: the input's tone at the output delay, bit for bit
  const uint64_t end = media_now(engine) - 4800;
  for (uint64_t t = end - 1000; t < end; ++t) {
    REQUIRE(out.at(t, 0) == tone_aes(t - kSrcD, 0));
    REQUIRE(out.at(t, 1) == tone_aes(t - kSrcD, 1));
  }
}

TEST_CASE("encoder engine: the Icecast input's gain and delay change live, a new login restarts only the input") {
  const std::string group = "239.69.190.7";
  constexpr uint16_t kInPort = 15296;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.primary = be::StationSource::Icecast;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  // -6 dB: the same connection, a ramp (the tone goes from 0.25 to 0.125)
  const uint64_t gain_pos = media_now(engine);
  cfg.stations[0].icecast_input.gain_db = -6;
  engine.apply_config(ready(cfg));
  wait_media(engine, 48000);
  // 0.5 s delay: the delay line fades out, jumps and fades in; still the same connection
  cfg.stations[0].icecast_input.delay_s = 0.5;
  engine.apply_config(ready(cfg));
  wait_media(engine, 48000);
  CHECK(server.connections() == 1);
  CHECK(status_of(engine, "s1").icecast_input.reconnects == 0);
  // a new login is another input: a new connection, the old one faded out, the new one plays after its first second
  cfg.stations[0].icecast_input.user = "inny";
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return server.connections() == 2; }, 10000));
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  // the longer delay inserts 0.5 s of silence, the new input is silent until it holds a second
  CHECK(runs_of(map) == "I.I.I");
  CHECK(max_step(rec) < kStepBound);
  // the level after the gain change
  const size_t w = size_t(gain_pos - from) / kWin + 30;  // 0.3 s after the edit (the delay edit is a second later)
  REQUIRE(w + 1 < rec.size() / kWin);
  CHECK(tones_in(rec, w).a1200 == doctest::Approx(0.125).epsilon(0.05));
  CHECK(status_of(engine, "s1").icecast_input.reconnects == 0);  // a new object: its own count
}

TEST_CASE("encoder engine: failover with Icecast as the main source: the stream stops, AES67 plays, the stream returns") {
  const std::string group = "239.69.190.8";
  constexpr uint16_t kInPort = 15297;
  IceRetry retry(300);
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st = source_station(group, kInPort, server.url());
  st.source.primary = be::StationSource::Icecast;
  st.source.failover = true;
  st.source.silence_s = 2;
  st.source.return_s = 2;
  cfg.stations = {st};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  bp::sleep_ns(3'000'000'000);  // both sources fine: the main one (Icecast) plays, nothing flaps
  CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
  CHECK_FALSE(status_of(engine, "s1").on_backup);

  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  server.refuse(true);  // the Icecast server goes away
  server.drop();
  const int64_t lost = bp::monotonic_ns();
  REQUIRE(wait_for([&] { return status_of(engine, "s1").on_backup; }, 15000));
  const double switched_s = double(bp::monotonic_ns() - lost) / 1e9;
  MESSAGE("failover " << switched_s << " s after the stream was cut");
  CHECK(switched_s < 8.0);
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
  CHECK(status_of(engine, "s1").source_reason == "brak strumienia Icecast");
  CHECK(logged("źródło stacji zmienione na AES67 (przyczyna: brak strumienia Icecast)"));
  wait_media(engine, 2 * 48000);
  // the server is back: Icecast fills its second, is ok for return_s, and takes over again
  server.refuse(false);
  REQUIRE(wait_for([&] { return !status_of(engine, "s1").on_backup; }, 30000));
  CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
  CHECK(status_of(engine, "s1").source_reason == "powrót do głównego źródła");
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map);
  // Icecast, the quiet until the failover is decided (the stream's loss fades out), AES67, Icecast
  CHECK(runs_of(map) == "I.AI");
  CHECK(max_step(rec) < kStepBound);
}

TEST_CASE("encoder engine: the main source switched back inside the 5 ms crossfade: no click, nothing repeated") {
  const std::string group = "239.69.190.9";
  constexpr uint16_t kInPort = 15298;
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {source_station(group, kInPort, server.url())};
  be::EncoderConfig to_ice = cfg;
  to_ice.stations[0].source.primary = be::StationSource::Icecast;
  cfg = ready(cfg);
  to_ice = ready(to_ice);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  out.start_recording(media_now(engine));
  wait_media(engine, 48000);
  // 60 changes back to back, 0 to 6 ms apart (a ramp is 5 ms): many of them reverse a ramp half way
  for (int i = 0; i < 60; ++i) {
    engine.apply_config(i % 2 == 0 ? to_ice : cfg);
    bp::sleep_ns(int64_t((i * 5) % 7) * 1'000'000);
  }
  engine.apply_config(cfg);  // an even count of changes ends on AES67 (the last one makes it sure)
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = heard_map(rec);
  MESSAGE("heard: " << map.substr(0, 80));
  CHECK(map.back() == 'A');
  CHECK(map.find_first_not_of('A') != std::string::npos);  // the changes were heard (the Icecast tone, mixed in)
  CHECK(max_step(rec) < kStepBound);
  CHECK(aes67_of(engine, "s1").gaps == 0);
  // the AES67 tone after the changes is the input bit for bit at the output delay: nothing repeated or skipped
  CHECK(aes_windows_exact(rec, from, map) > 40);
}

// ---- processing per station source (spec §6; Stereo Tool is the fake: output = input x gain) ----

#ifdef BAM_FAKE_STEREOTOOL_PATH

namespace {

constexpr int kStLatency = 512;  // the fake's latency in frames; the worker's delay is this + 240
// The AES67 output's delay with the worker on the signal path: the plain delay, one more margin
// block, and the worker's delay (as in "a station with processing ... AES67 output").
constexpr uint64_t kProcD = kSrcD + 480 + kStLatency + 240;

be::StationConfig processed_station(const std::string& group, uint16_t port, const std::string& url, bool aes67, bool icecast) {
  be::StationConfig st = source_station(group, port, url);
  st.processing = processing("Gain.sts");
  st.processing.sources.aes67 = aes67;  // the derived flag: any input selected
  st.processing.sources.icecast = icecast;
  for (auto& in : st.inputs) in.processing = aes67;
  return st;
}

// What a window of the AES67 output holds: the tone of a source, unprocessed (lower case, about
// 0.25 of full scale) or processed (upper case, +6 dB: about 0.5), '.' quiet, 'x' in between.
char level_char(const Tones& t) {
  auto near = [](double v, double want) { return std::fabs(v - want) < 0.05; };
  if (t.a500 < 0.02 && t.a1200 < 0.02) return '.';
  if (t.a1200 < 0.02) return near(t.a500, 0.25) ? 'a' : near(t.a500, 0.5) ? 'A' : 'x';
  if (t.a500 < 0.02) return near(t.a1200, 0.25) ? 'i' : near(t.a1200, 0.5) ? 'I' : 'x';
  return 'x';
}
std::string level_map(const Frames& rec) {
  std::string m;
  for (size_t w = 0; w < rec.size() / kWin; ++w) m += level_char(tones_in(rec, w));
  return m;
}

// The windows of `map` that are AES67 `kind` ('A' processed, 'a' unprocessed) with the same on
// both sides carry the input (times 2 when processed) bit for bit at the output delay of that
// path: nothing repeated, nothing skipped. Returns the windows checked.
std::vector<size_t> aes_windows_exact_as(const Frames& rec, uint64_t from, const std::string& map, char kind) {
  std::vector<size_t> checked;
  const int64_t gain = kind == 'A' ? 2 : 1;
  const uint64_t delay = kind == 'A' ? kProcD : kSrcD;
  for (size_t w = 1; w + 1 < map.size(); ++w) {
    if (map[w - 1] != kind || map[w] != kind || map[w + 1] != kind) continue;
    for (size_t i = 0; i < kWin; ++i)
      for (int ch = 0; ch < 2; ++ch) {
        const uint64_t t = from + w * kWin + i;
        if (int64_t(rec[w * kWin + i][ch]) != gain * int64_t(tone_aes(t - delay, ch))) {
          // which delay (mod the tone's period) the window has instead, for the message
          int found = -1;
          for (int d = 0; d < 96 && found < 0; ++d) {
            bool all = true;
            for (size_t k = 0; k < kWin && all; ++k)
              all = int64_t(rec[w * kWin + k][0]) == gain * int64_t(tone_aes(from + w * kWin + k - delay + uint64_t(d), 0));
            if (all) found = d;
          }
          FAIL("window " << w << " of " << map.size() << " (" << kind << "): not the input at the output delay; the tone is "
                         << found << " frames (mod 96) later than it should be");
        }
      }
    checked.push_back(w);
  }
  return checked;
}

// The sources heard, in order, with the quiet and the mixed windows left out: "AiA".
std::string sounds_of(const std::string& map) {
  std::string r;
  for (size_t i = 0; i < map.size();) {
    size_t j = i;
    while (j < map.size() && map[j] == map[i]) ++j;
    // a fade out that straddles a window reads as the tone at half level: runs under 3 windows do not count
    if (map[i] != 'x' && map[i] != '.' && j - i >= 3 && (r.empty() || r.back() != map[i])) r += map[i];
    i = j;
  }
  return r;
}

size_t longest_run_of(const std::string& map, char c) {
  size_t run = 0, longest = 0;
  for (char m : map) {
    run = m == c ? run + 1 : 0;
    longest = std::max(longest, run);
  }
  return longest;
}

// What the processing-per-source tests share: the fake Stereo Tool with a fixed-gain preset, the
// Icecast tone server (1200 Hz), the AES67 input (500 Hz, or `sig`) and a recording receiver of
// the station's AES67 output.
// A test process on a developer machine is not alone: a second terminal or another tool may run
// bam_tests at the same time. The AES67 addresses of these tests are fixed, and a receiver on the
// one RTP port hears every process that sends to its group (the station's default output address
// is the same in every process): a foreign stream in the recording is heard as clicks and pauses
// in the middle of a steady stretch. The rig therefore takes its input group and its output
// address from the process id (about 3000 combinations), and runs of the same test side by side
// stay apart.
std::string group_of_process(const std::string& group, int third_octet_offset) {
  const uint32_t pid = bp::current_pid();
  const std::string last = group.substr(group.rfind('.') + 1);
  return "239." + std::to_string(100 + pid % 100) + "." + std::to_string(191 + third_octet_offset + (pid / 100) % 30 * 2) + "." + last;
}

struct SourceProcessingRig {
  UseFake use;
  StDir dir;
  ToneServer server;
  be::EncoderConfig cfg;
  be::EncoderEngine engine;
  std::unique_ptr<AesSender> in;
  std::unique_ptr<AesReceiver> out;

  SourceProcessingRig(const std::string& tag, const std::string& group, uint16_t port, bool aes67, bool icecast,
                      double gain = 2.0, int32_t (*sig)(uint64_t, int) = tone_aes,
                      const std::function<void(be::StationConfig&)>& tweak = {})
      : dir(tag), engine(aes67_options(st_options(dir))) {
    cfg = be::default_encoder_config();
    cfg.interface_ip = kLoopback;
    be::StationConfig st = processed_station(group_of_process(group, 0), port, server.url(), aes67, icecast);
    st.aes67_output.address = group_of_process(group, 1);  // not the slot's default: see group_of_process
    if (tweak) tweak(st);
    cfg.stations = {st};
    cfg = ready(cfg);
    REQUIRE(engine.put_preset("Gain.sts", fake_preset(gain, kStLatency)).ok());
    std::string err;
    REQUIRE_MESSAGE(engine.start(cfg, &err), err);
    in = std::make_unique<AesSender>(engine, group_of_process(group, 0), port, sig);
    REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
    REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
    out = std::make_unique<AesReceiver>(engine, aes67_of(engine, "s1").address, 24000, 26400);
    REQUIRE(wait_for([&] { return out->packets() > 500; }, 10000));
  }
  void set_main(be::StationSource src) {
    cfg.stations[0].source.primary = src;
    engine.apply_config(ready(cfg));
    CHECK(playing_source(engine, "s1", src));
  }
  void set_sources(bool aes67, bool icecast) {
    cfg.stations[0].processing.sources.aes67 = aes67;
    cfg.stations[0].processing.sources.icecast = icecast;
    for (auto& in : cfg.stations[0].inputs) in.processing = aes67;
    engine.apply_config(ready(cfg));
  }
  be::ProcessingStatus proc() const { return processing_of(engine, "s1"); }
  bool bypassed_for_source() const {
    const auto p = proc();
    return p.state == be::ProcessingState::Bypass && p.reason_code == be::ProcessingReason::SourceBypassed;
  }
  bool running() const { return proc().state == be::ProcessingState::Running; }
  // What the encoder side and the recording receiver counted, for a failure message: a click or a
  // pause in the recording is told apart as the encoder's (AES67 gaps, skipped frames, Icecast
  // under/overflows, a worker that lost frames) or the harness' (receiver under/overruns, RTP jumps).
  std::string counters() const {
    const auto st = status_of(engine, "s1");
    const auto rx = out->rx->stats();
    std::ostringstream o;
    o << "encoder: aes67 gaps " << st.aes67.gaps << ", skipped_frames " << st.skipped_frames << ", ice underruns "
      << st.icecast_input.buffer.underruns << ", ice overflows " << st.icecast_input.buffer.overflows << ", ice fill "
      << st.icecast_input.buffer.fill_ms << " ms, worker " << be::processing_state_name(st.processing.state)
      << " queue_dropped " << st.processing.queue_dropped_frames << "; receiver: underruns " << rx.underruns
      << ", overruns " << rx.overruns << ", seq_errors " << rx.seq_errors << ", jitter " << rx.jitter_ms << " ms";
    return o.str();
  }
};

// The processing worker and its Stereo Tool thread are ordinary (not real-time) threads: on a machine
// that is busy with other work they can answer tens of ms late (measured here up to 25 ms), and the
// AES67 output, which has little slack after the worker, then counts a gap (Aes67Status::gaps) and
// the recording has a short silence or a click in the middle of a steady stretch. That is the
// machine, not the source switches under test (the same 1.3 design; the tests below are long on the
// worker, 11 s and more). A run in which the encoder counted gaps while it recorded is therefore
// run again, up to three times; the checks run on the first undisturbed run, or on the third one.
// A real fault of the switches shows in every run and still fails.
constexpr int kTriesWhenDisturbed = 3;
bool disturbed(const SourceProcessingRig& rig, uint64_t gaps_at_start) {
  return aes67_of(rig.engine, "s1").gaps != gaps_at_start;
}

}  // namespace

TEST_CASE("encoder engine: processing on AES67 only: AES67 is processed, Icecast passes as it is, one worker throughout") {
  SourceProcessingRig rig("src_aes", "239.69.191.1", 15300, true, false);
  auto& engine = rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  wait_media(engine, 48000);  // the AES67 output's delay settles once the worker's latency is known
  rig.out->start_recording(media_now(engine));
  wait_media(engine, 48000);
  rig.set_main(be::StationSource::Icecast);
  CHECK(wait_for([&] { return rig.bypassed_for_source(); }, 2000));
  CHECK(rig.proc().reason.find("źródło bez processingu") == 0);
  CHECK(rig.proc().enabled);  // still configured
  CHECK(std::string(be::processing_reason_name(rig.proc().reason_code)) == "source_bypassed");  // what the panel gets
  wait_media(engine, 3 * 48000 / 2);
  rig.set_main(be::StationSource::Aes67);
  CHECK(wait_for([&] { return rig.running(); }, 2000));
  wait_media(engine, 3 * 48000 / 2);
  rig.set_main(be::StationSource::Icecast);
  wait_media(engine, 48000);
  rig.set_main(be::StationSource::Aes67);
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = rig.out->stop_recording(&from);
  REQUIRE(rec.size() > 5 * 48000);
  const std::string map = level_map(rec);
  MESSAGE("heard: " << map);
  CHECK(sounds_of(map) == "AiAiA");  // AES67 +6 dB, Icecast as it is, and back
  CHECK(longest_run_of(map, 'x') <= 3);
  CHECK(longest_run_of(map, '.') <= 6);  // the AES67 output pauses by the change of its delay (about 41 ms), as at "processing on/off"
  CHECK(rig.out->rx->stats().overruns == 0);
  CHECK(max_step(rec) < kStepBound);
  // the processed AES67 stretches are the input x2 bit for bit at the output delay, before and after
  const auto exact = aes_windows_exact_as(rec, from, map, 'A');
  CHECK(exact.size() > 60);
  REQUIRE_FALSE(exact.empty());
  CHECK(exact.front() < map.find('i'));
  CHECK(exact.back() > map.rfind('i'));
  // the same Stereo Tool instance the whole time: no rebuild when the source changes
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("live") == 1);
  CHECK(logged("źródło Icecast bez processingu"));
  CHECK(logged("źródło AES67 przetwarzane"));
}

TEST_CASE("encoder engine: processing on Icecast only: Icecast is processed, AES67 passes as it is, one worker throughout") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    SourceProcessingRig rig("src_ice", "239.69.191.2", 15301, false, true);
    auto& engine = rig.engine;
    // Stereo Tool is built and waits: the station plays AES67, which is not processed
    CHECK(wait_for([&] { return rig.bypassed_for_source(); }, 5000));
    CHECK(fake().value("created") == 1);
    rig.set_main(be::StationSource::Icecast);
    REQUIRE(wait_for([&] { return rig.running(); }, 15000));  // the worker's first licence check, on Icecast audio
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    rig.out->start_recording(media_now(engine));
    wait_media(engine, 3 * 48000 / 2);
    rig.set_main(be::StationSource::Aes67);
    CHECK(wait_for([&] { return rig.bypassed_for_source(); }, 2000));
    wait_media(engine, 3 * 48000 / 2);
    rig.set_main(be::StationSource::Icecast);
    CHECK(wait_for([&] { return rig.running(); }, 2000));
    wait_media(engine, 3 * 48000 / 2);
    rig.set_main(be::StationSource::Aes67);
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 5 * 48000);
    const std::string map = level_map(rec);
    MESSAGE("heard: " << map);
    MESSAGE(rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(rig, gaps_at_start)) continue;  // see kTriesWhenDisturbed
    CHECK(sounds_of(map) == "IaIa");  // the reverse of the AES67-only case
    CHECK(longest_run_of(map, 'x') <= 3);
    CHECK(longest_run_of(map, '.') <= 6);
    CHECK(rig.out->rx->stats().overruns == 0);
    CHECK(max_step(rec) < kStepBound * 2);  // the processed Icecast tone is twice as steep
    CHECK(aes_windows_exact_as(rec, from, map, 'a').size() > 40);  // AES67 unprocessed: bit for bit at the plain delay
    CHECK(fake().value("created") == 1);
    CHECK(fake().value("live") == 1);
    break;
  }
}

TEST_CASE("encoder engine: processing on both sources: every playing source is processed, no change of path at a switch") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    SourceProcessingRig rig("src_both", "239.69.191.3", 15302, true, true);
    auto& engine = rig.engine;
    REQUIRE(processing_running(engine, "s1"));
    wait_media(engine, 48000);
    const size_t left_before = log_lines_with("bez processingu (Stereo Tool czeka)");
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    rig.out->start_recording(media_now(engine));
    wait_media(engine, 48000);
    rig.set_main(be::StationSource::Icecast);
    wait_media(engine, 3 * 48000 / 2);
    CHECK(rig.running());
    rig.set_main(be::StationSource::Aes67);
    wait_media(engine, 3 * 48000 / 2);
    CHECK(rig.running());
    rig.set_main(be::StationSource::Icecast);
    wait_media(engine, 48000);
    rig.set_main(be::StationSource::Aes67);
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 5 * 48000);
    const std::string map = level_map(rec);
    MESSAGE("heard: " << map);
    MESSAGE(rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(rig, gaps_at_start)) continue;  // see kTriesWhenDisturbed
    CHECK(runs_of(map) == "AIAIA");
    CHECK(map.find('.') == std::string::npos);  // no pause: the path and the output delay stay
    CHECK(longest_run_of(map, 'x') <= 2);  // the 5 ms crossfade only: no fade out of the worker
    CHECK(rig.out->rx->stats().overruns == 0);
    CHECK(max_step(rec) < kStepBound * 2);
    CHECK(aes_windows_exact_as(rec, from, map, 'A').size() > 60);
    CHECK(fake().value("created") == 1);
    CHECK(log_lines_with("bez processingu (Stereo Tool czeka)") == left_before);  // the worker was never left
    break;
  }
}

TEST_CASE("encoder engine: failover to Icecast takes the station out of processing, the way back takes it in") {
  SourceProcessingRig rig("src_fail", "239.69.191.4", 15303, true, false, 2.0, tone_aes, [](be::StationConfig& st) {
    st.source.failover = true;
    st.source.silence_s = 2;
    st.source.return_s = 2;
  });
  auto& engine = rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  bp::sleep_ns(3'000'000'000);
  CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
  rig.out->start_recording(media_now(engine));
  wait_media(engine, 48000);
  rig.in->paused = true;  // the studio fails
  REQUIRE(wait_for([&] { return status_of(engine, "s1").on_backup; }, 15000));
  CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
  CHECK(wait_for([&] { return rig.bypassed_for_source(); }, 2000));
  wait_media(engine, 2 * 48000);
  rig.in->paused = false;  // the studio is back; the main source returns after return_s
  REQUIRE(wait_for([&] { return !status_of(engine, "s1").on_backup; }, 15000));
  CHECK(wait_for([&] { return rig.running(); }, 2000));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = rig.out->stop_recording(&from);
  const std::string map = level_map(rec);
  MESSAGE("heard: " << map);
  CHECK(sounds_of(map) == "AiA");  // processed AES67, (the quiet of the failover), Icecast as it is, processed AES67
  CHECK(rig.out->rx->stats().overruns == 0);
  CHECK(max_step(rec) < kStepBound);
  if (max_step(rec) >= kStepBound) {
    size_t at = 0;
    double worst = 0;
    for (size_t i = 1; i < rec.size(); ++i) {
      const double d = std::fabs(double(rec[i][0]) - double(rec[i - 1][0])) / kFull;
      if (d > worst) worst = d, at = i;
    }
    MESSAGE("largest step " << worst << " at frame " << at << " (window " << at / kWin << " of " << map.size() << ")");
  }
  CHECK(aes_windows_exact_as(rec, from, map, 'A').size() > 40);
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("live") == 1);
}

TEST_CASE("encoder engine: a file from before 1.4 (processing.enabled only) still processes AES67") {
  UseFake use;
  StDir dir("src_migr");
  const std::string group = "239.69.191.5";
  constexpr uint16_t kInPort = 15304;
  be::EncoderConfig built = be::default_encoder_config();
  built.interface_ip = kLoopback;
  be::StationConfig st = aes67_station(group, kInPort);
  st.processing = processing("Gain.sts");
  built.stations = {st};
  built = ready(built);
  // as a 1.3 file: no "sources" in the processing object
  auto j = nlohmann::json::parse(be::config_to_json(built));
  REQUIRE(j["stations"][0]["processing"].contains("sources"));
  j["stations"][0]["processing"].erase("sources");
  std::string err;
  auto old = be::config_from_json(j.dump(), &err);
  REQUIRE_MESSAGE(old, err);
  REQUIRE(old->stations[0].processing.enabled);
  CHECK(old->stations[0].processing.sources.aes67);
  CHECK_FALSE(old->stations[0].processing.sources.icecast);
  be::EncoderConfig cfg = ready(*old);
  be::EncoderEngine engine(aes67_options(st_options(dir)));
  REQUIRE(engine.put_preset("Gain.sts", fake_preset(2.0, kStLatency)).ok());
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(processing_running(engine, "s1"));
  CHECK(processing_of(engine, "s1").reason_code == be::ProcessingReason::None);
  REQUIRE(wait_for([&] { return aes67_of(engine, "s1").state == be::Aes67State::Sending; }, 5000));
  AesReceiver out(engine, aes67_of(engine, "s1").address, 24000, 26400);
  REQUIRE(wait_for([&] { return out.packets() > 500; }, 10000));
  wait_media(engine, 48000);  // the delay settles once the worker's latency is known
  out.start_recording(media_now(engine));
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = out.stop_recording(&from);
  const std::string map = level_map(rec);
  CHECK(runs_of(map) == "A");
  CHECK(aes_windows_exact_as(rec, from, map, 'A').size() > 40);
}

TEST_CASE("encoder engine: sources changed live: the worker is kept while a source is selected and goes when none is") {
  SourceProcessingRig rig("src_live", "239.69.191.6", 15305, true, false);
  auto& engine = rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  wait_media(engine, 48000);
  rig.out->start_recording(media_now(engine));
  wait_media(engine, 3 * 48000 / 2);
  rig.set_sources(false, true);  // AES67 plays and is no longer processed: the worker stays, unfed
  CHECK(rig.bypassed_for_source());
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("live") == 1);
  wait_media(engine, 3 * 48000 / 2);
  rig.set_sources(false, false);  // nothing to process: the worker goes
  CHECK(wait_for([&] { return fake().value("live") == 0; }, 5000));
  CHECK(rig.proc().state == be::ProcessingState::Bypass);  // configured, but it processes nothing, and says another thing
  CHECK(rig.proc().reason_code == be::ProcessingReason::NoSource);
  CHECK(std::string(be::processing_reason_name(rig.proc().reason_code)) == "no_source");
  CHECK(rig.proc().reason.find("nie wybrano żadnego źródła") != std::string::npos);
  CHECK(rig.proc().enabled);
  wait_media(engine, 3 * 48000 / 2);
  const uint64_t new_worker_at = media_now(engine);
  rig.set_sources(true, false);  // a new worker, unprocessed until Stereo Tool is ready
  REQUIRE(processing_running(engine, "s1"));
  CHECK(fake().value("created") == 2);
  wait_media(engine, 2 * 48000);
  uint64_t from = 0;
  const Frames rec = rig.out->stop_recording(&from);
  const std::string map = level_map(rec);
  MESSAGE("heard: " << map);
  CHECK(sounds_of(map) == "AaA");
  CHECK(longest_run_of(map, 'x') <= 4);
  CHECK(rig.out->rx->stats().overruns == 0);
  CHECK(max_step(rec) < kStepBound);
  // the unprocessed AES67 is the input bit for bit at the plain delay, with the worker unfed and after it went;
  // the new worker starts with no delay, then grows it: that stretch is not at either delay
  REQUIRE(new_worker_at > from);
  const size_t until = size_t((new_worker_at - from) / kWin);
  CHECK(aes_windows_exact_as(rec, from, map.substr(0, until), 'a').size() > 100);
  CHECK(aes_windows_exact_as(rec, from, map, 'A').size() > 40);
}

TEST_CASE("encoder engine: processing in and out at a source switch never repeats or skips AES67 audio") {
  // the AES67 input is noise (every frame is told apart); the preset halves it: a frame of the
  // output is the input at its position, or half of it (a frame in a ramp is neither)
  FakeIcecast ice;
  SourceProcessingRig rig("src_rep", "239.69.191.7", 15306, true, false, 0.5, sig_a, [&](be::StationConfig& st) {
    st.streams = {stream("str1", be::Codec::Flac, 0, 48000, ice.port(), "/r.ogg")};
  });
  auto& engine = rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  wait_media(engine, 48000);
  const uint64_t gaps_before = aes67_of(engine, "s1").gaps;
  rig.out->start_recording(media_now(engine));
  wait_media(engine, 48000);
  std::vector<uint64_t> back_at;  // the media time the station went back to AES67
  for (int i = 0; i < 3; ++i) {
    rig.set_main(be::StationSource::Icecast);
    wait_media(engine, 24000);
    rig.set_main(be::StationSource::Aes67);
    back_at.push_back(media_now(engine));
    wait_media(engine, 48000);
  }
  uint64_t from = 0;
  const Frames rec = rig.out->stop_recording(&from);
  REQUIRE(rec.size() > 4 * 48000);  // about 5.5 s of recording, less the receiver's lag
  CHECK(rig.out->rx->stats().overruns == 0);
  constexpr uint64_t kAmbiguous = UINT64_MAX;
  using Where = std::unordered_map<uint64_t, uint64_t>;
  auto add = [](Where& where, uint64_t k, uint64_t p) {
    auto [it, fresh] = where.emplace(k, p);
    if (!fresh) it->second = kAmbiguous;
  };
  // Walks the frames in order: each one that is the input (or half of it) at some position `src`
  // must not repeat one nor go back. `key_at(n)` identifies frame n (0: nothing to match: the
  // Icecast tone, which is the same on both sides, where the noise's sides differ);
  // `on_timeline(n, src)` says whether the frame is where it should be; the first position after
  // each long run of other signal (the Icecast tone) is kept.
  struct Walk {
    size_t matched = 0, repeated = 0, backwards = 0, off_timeline = 0;
    std::vector<uint64_t> first_after_gap;
  };
  auto walk = [&](size_t frames, const Where& where, const std::function<uint64_t(size_t)>& key_at,
                  const std::function<bool(size_t, uint64_t)>& on_timeline) {
    Walk w;
    std::unordered_set<uint64_t> seen;
    uint64_t last = 0;
    size_t other = 0;
    for (size_t n = 0; n < frames; ++n) {
      const uint64_t k = key_at(n);
      const auto it = k ? where.find(k) : where.end();
      if (it == where.end() || it->second == kAmbiguous) {  // the Icecast tone, silence and ramps match nothing
        ++other;
        continue;
      }
      const uint64_t src = it->second;
      if (w.matched > 0 && other >= 6000) w.first_after_gap.push_back(src);
      other = 0;
      if (on_timeline && !on_timeline(n, src)) ++w.off_timeline;
      if (!seen.insert(src).second) ++w.repeated;
      if (w.matched > 0 && src <= last) ++w.backwards;
      last = src;
      ++w.matched;
    }
    return w;
  };

  // the AES67 output: 24 bit, a frame tells its position
  auto key24 = [](int32_t l, int32_t r) { return l == r ? uint64_t(0) : uint64_t(uint32_t(l)) << 32 | uint32_t(r) | 1; };
  Where aes;
  aes.reserve(2 * (rec.size() + 48000));
  for (uint64_t p = from - 48000; p < from + rec.size(); ++p) {
    add(aes, key24(sig_a(p, 0), sig_a(p, 1)), p);
    add(aes, key24(l24(sig_a(p, 0) / 2), l24(sig_a(p, 1) / 2)), p);
  }
  const Walk a = walk(rec.size(), aes, [&](size_t n) { return key24(rec[n][0], rec[n][1]); },
                      [&](size_t n, uint64_t src) { return from + n - src == kProcD; });  // the input at the output's delay
  MESSAGE("AES67 output: matched " << a.matched << " of " << rec.size() << ", repeated " << a.repeated << ", backwards "
                                   << a.backwards << ", off the timeline " << a.off_timeline);
  CHECK(a.matched > 3 * 48000);  // the AES67 stretches (about 4 s of the 6 s)
  CHECK(a.repeated == 0);
  CHECK(a.backwards == 0);
  CHECK(a.off_timeline == 0);
  // the pause at each enter and leave is a delay change the output expects: no counted gap
  MESSAGE("AES67 gaps through six switches: " << aes67_of(engine, "s1").gaps - gaps_before);
  CHECK(aes67_of(engine, "s1").gaps == gaps_before);

  // the stream (FLAC, 16 bit; two frames in a row tell a position): no timeline of its own, but
  // after each stretch of Icecast the AES67 audio goes on from where the input is now, not from
  // where it was when processing left (what the worker still held then must not come out late)
  auto conn = ice.latest("/r.ogg");
  REQUIRE(conn);
  const Decoded dec = decode_conn(ice, *conn);
  const size_t dframes = dec.samples.size() / 2;
  REQUIRE(dframes > 4 * 48000);
  auto key16 = [](int32_t l0, int32_t r0, int32_t l1, int32_t r1) {
    return l0 == r0 ? uint64_t(0)
                    : uint64_t(uint16_t(l0)) << 48 | uint64_t(uint16_t(r0)) << 32 | uint64_t(uint16_t(l1)) << 16 | uint16_t(r1) | 1;
  };
  Where str;
  str.reserve(2 * (rec.size() + 48000 * 20));
  auto q = [](uint64_t p, int ch, float g) { return pcm16(to_float(sig_a(p, ch)) * g); };
  for (uint64_t p = from - 20 * 48000; p < from + rec.size() + 48000 * 2; ++p)
    for (float g : {1.0f, 0.5f}) add(str, key16(q(p, 0, g), q(p, 1, g), q(p + 1, 0, g), q(p + 1, 1, g)), p);
  const Walk st = walk(dframes - 1, str, [&](size_t n) {
    return key16(dec.samples[n * 2], dec.samples[n * 2 + 1], dec.samples[n * 2 + 2], dec.samples[n * 2 + 3]);
  }, {});
  MESSAGE("stream: matched " << st.matched << " of " << dframes << ", repeated " << st.repeated << ", backwards " << st.backwards
                             << ", stretches after the tone " << st.first_after_gap.size());
  CHECK(st.matched > 3 * 48000);
  CHECK(st.repeated == 0);
  CHECK(st.backwards == 0);
  REQUIRE(st.first_after_gap.size() >= back_at.size());
  for (size_t k = 0; k < back_at.size(); ++k) CHECK_MESSAGE(st.first_after_gap[k] + 4800 >= back_at[k], "stretch " << k);
  CHECK(fake().value("created") == 1);
}

// ---- processing per input (1.6): the station mixes two buses, one Stereo Tool ----
//
// Two AES67 inputs play at once: input 1 (tone_aes, 500 Hz, 0.25) and input 2 (1 kHz, 0.125). The fake
// Stereo Tool doubles what it gets. The AES67 output then carries, bit for bit, the sum of what each
// input is made into, at the output delay of the path it is on.

namespace {

// 1 kHz, period 48 frames: a packet of the sender starts at a zero crossing, so a link that stops cuts a
// tone that is already at zero. Its bins are apart from 500 Hz and 1200 Hz in a window of 480 frames.
int32_t tone_aes2(uint64_t t, int) {
  return l24(int32_t(std::lround(0.125 * 2147483647.0 * std::sin(kPi2 * double(t % 48) / 48.0))));
}

// The AES67 output at media time t: `g1` times input 1 plus `g2` times input 2, `delay` frames late.
struct Mix {
  int g1, g2;
  uint64_t delay;
};
int64_t mix_at(const Mix& m, uint64_t t, int ch) {
  return m.g1 * int64_t(tone_aes(t - m.delay, ch)) + m.g2 * int64_t(tone_aes2(t - m.delay, ch));
}

const Mix kF1{2, 1, kProcD};  // input 1 processed (x2), input 2 beside it
const Mix kF2{1, 2, kProcD};  // the other way round
const Mix kF3{1, 1, kProcD};  // both unprocessed (the worker in the bypass), on the worker's delay
const Mix kF0{1, 1, kSrcD};   // both unprocessed, the station feeding the output itself
const Mix kFA{2, 2, kProcD};  // both processed

// For each frame of the recording (media time `from` + index), the bits of the mixes it equals.
std::vector<uint8_t> classify(const Frames& rec, uint64_t from, const std::vector<Mix>& mixes) {
  std::vector<uint8_t> c(rec.size(), 0);
  for (size_t n = 0; n < rec.size(); ++n)
    for (size_t k = 0; k < mixes.size(); ++k)
      if (int64_t(rec[n][0]) == mix_at(mixes[k], from + n, 0) && int64_t(rec[n][1]) == mix_at(mixes[k], from + n, 1))
        c[n] |= uint8_t(1u << k);
  return c;
}

// The recording as a story: 'a' a stretch of the first mix, 'b' of the second, skipping the first `skip`
// frames. A stretch counts once 200 frames in a row fit it (a frame that fits both goes with either; a
// frame of one mix that is equal to the other by chance is not a stretch). Frames that fit neither are
// counted, and the longest run of them kept (a crossfade is 240 of them; a pause is a few thousand).
struct Story {
  std::string text;
  size_t neither = 0, longest_neither = 0;
};
Story tell(const std::vector<uint8_t>& c, size_t skip) {
  constexpr size_t kStretch = 200;
  Story s;
  size_t run = 0, held = 0;
  char current = 0, candidate = 0;
  for (size_t n = skip; n < c.size(); ++n) {
    const uint8_t bits = c[n];
    if (bits == 0) {
      ++s.neither;
      s.longest_neither = std::max(s.longest_neither, ++run);
      held = 0;
      continue;
    }
    run = 0;
    if (bits == 3) {
      ++held;
    } else {
      const char kind = bits == 1 ? 'a' : 'b';
      held = kind == candidate ? held + 1 : 1;
      candidate = kind;
    }
    if (held >= kStretch && candidate != current) {
      s.text += candidate;
      current = candidate;
    }
  }
  return s;
}

// The processing rig with a second AES67 input (`in2`, tone_aes2, selected or not), the senders running.
struct TwoInputRig {
  SourceProcessingRig rig;
  std::unique_ptr<AesSender> in2;
  TwoInputRig(const std::string& tag, const std::string& group, uint16_t port, bool a1, bool a2, bool icecast,
              const std::function<void(be::StationConfig&)>& tweak = {})
      : rig(tag, group, port, a1, icecast, 2.0, tone_aes, [&](be::StationConfig& st) {
          be::InputConfig b;
          b.name = "Wejście 2";
          b.sdp = make_sdp("Wejście 2", group_of_process(group, 4), uint16_t(port + 20));
          b.latency_us = 20000;
          b.processing = a2;
          st.inputs.push_back(b);
          st.processing.sources.aes67 = a1 || a2;
          if (tweak) tweak(st);
        }) {
    in2 = std::make_unique<AesSender>(rig.engine, group_of_process(group, 4), uint16_t(port + 20), tone_aes2);
  }
  // The selection of the processing, applied live (the derived flag as the config code derives it).
  void select(bool a1, bool a2, bool icecast) {
    auto& st = rig.cfg.stations[0];
    st.inputs[0].processing = a1;
    st.inputs[1].processing = a2;
    st.processing.sources.aes67 = a1 || a2;
    st.processing.sources.icecast = icecast;
    rig.engine.apply_config(ready(rig.cfg));
  }
  // Lets the worker's delay settle, then records.
  void record_from_steady() {
    REQUIRE(processing_running(rig.engine, "s1"));
    wait_media(rig.engine, 48000);
    rig.out->start_recording(media_now(rig.engine));
  }
};

}  // namespace

TEST_CASE("encoder engine: processing per input: AES 1 processed, AES 2 beside it unprocessed: 2*A1 + A2 bit for bit") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    FakeIcecast ice;
    TwoInputRig t("pi_two", "239.69.191.8", 15310, true, false, false, [&](be::StationConfig& st) {
      st.streams = {stream("str1", be::Codec::Flac, 0, 48000, ice.port(), "/p.ogg")};
    });
    auto& engine = t.rig.engine;
    REQUIRE(processing_running(engine, "s1"));
    CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"Wejście"});
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.record_from_steady();
    wait_media(engine, 3 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 2 * 48000);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;  // see kTriesWhenDisturbed
    // the AES67 output, from the first sample of the recording on: every frame is 2*A1 + A2 at the worker's delay
    const auto c = classify(rec, from, {kF1});
    size_t wrong = 0;
    for (uint8_t b : c) wrong += b == 0;
    CHECK_MESSAGE(wrong == 0, "frames that are not 2*A1 + A2: " << wrong << " of " << rec.size());
    CHECK(max_step(rec) < kStepBound);
    CHECK(t.rig.out->rx->stats().overruns == 0);
    // the stream (FLAC, 16 bit): the same mix, a stretch of the last second found where the inputs are in time
    auto conn = ice.latest("/p.ogg");
    REQUIRE(conn);
    const Decoded dec = decode_conn(ice, *conn);
    const size_t dframes = dec.samples.size() / 2;
    REQUIRE(dframes > 3 * 48000);
    const SampleFn expected = [](uint64_t p, int ch) {
      return pcm16(to_float(tone_aes(p, ch)) * 2.0f + to_float(tone_aes2(p, ch)));
    };
    CHECK(find_start(dec, dframes - 48000, 4800, expected, from - 10 * 48000, media_now(engine)).has_value());
    CHECK(fake().value("created") == 1);
    break;
  }
}

TEST_CASE("encoder engine: processing per input: all inputs selected is the 1.5 output, 2*(A1 + A2), bit for bit") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    TwoInputRig t("pi_all", "239.69.191.9", 15311, true, true, false);
    auto& engine = t.rig.engine;
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.record_from_steady();
    wait_media(engine, 3 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 2 * 48000);
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;
    CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"Wejście", "Wejście 2"});
    const auto c = classify(rec, from, {kFA});
    size_t wrong = 0;
    for (uint8_t b : c) wrong += b == 0;
    CHECK_MESSAGE(wrong == 0, "frames that are not 2*(A1 + A2): " << wrong << " of " << rec.size());
    break;
  }
}

TEST_CASE("encoder engine: processing per input: an input moved between the buses live: no click, nothing repeated or skipped") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    FakeIcecast ice;
    TwoInputRig t("pi_move", "239.69.191.10", 15312, true, false, false, [&](be::StationConfig& st) {
      st.streams = {stream("str1", be::Codec::Flac, 0, 48000, ice.port(), "/m.ogg")};
    });
    auto& engine = t.rig.engine;
    REQUIRE(processing_running(engine, "s1"));
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    const auto stream_before = status_of(engine, "s1").streams.at(0).started_ns;
    const auto station_before = status_of(engine, "s1").started_ns;
    t.record_from_steady();
    wait_media(engine, 2 * 48000);
    t.select(false, true, false);  // input 1 leaves Stereo Tool, input 2 goes in
    wait_media(engine, 2 * 48000);
    t.select(true, false, false);  // and back
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 5 * 48000);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;
    const auto c = classify(rec, from, {kF1, kF2});
    const Story s = tell(c, 24000);
    MESSAGE("story: " << s.text << ", frames in neither mix " << s.neither << ", longest " << s.longest_neither);
    CHECK(s.text == "aba");
    // each change of bus is a crossfade of 240 frames, in which the two inputs trade places
    CHECK(s.longest_neither <= be::kRampFrames + 4);
    CHECK(s.neither <= 2 * (be::kRampFrames + 4));
    CHECK(max_step(rec) < kStepBound);
    CHECK(t.rig.out->rx->stats().overruns == 0);
    // no restart of anything: the same Stereo Tool, the same station, the same stream
    CHECK(fake().value("created") == 1);
    CHECK(fake().value("live") == 1);
    CHECK(status_of(engine, "s1").started_ns == station_before);
    CHECK(status_of(engine, "s1").streams.at(0).started_ns == stream_before);
    CHECK(processing_of(engine, "s1").state == be::ProcessingState::Running);
    CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"Wejście"});
    break;
  }
}

TEST_CASE("encoder engine: processing per input: the bypass of a mixed selection plays A1 + A2 on the same delay, never silence") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    TwoInputRig t("pi_byp", "239.69.191.11", 15313, true, false, false);
    auto& engine = t.rig.engine;
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.record_from_steady();
    wait_media(engine, 2 * 48000);
    fake().set("process_throws", 1);  // Stereo Tool fails: the worker goes to the bypass
    REQUIRE(wait_for([&] { return processing_of(engine, "s1").state == be::ProcessingState::Bypass; }, 5000));
    wait_media(engine, 2 * 48000);
    fake().set("process_throws", 0);
    std::string err;
    REQUIRE_MESSAGE(engine.restart_processing("s1", &err), err);  // and back into processing
    REQUIRE(processing_running(engine, "s1"));
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 5 * 48000);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;
    const auto c = classify(rec, from, {kF1, kF3});
    const Story s = tell(c, 24000);
    MESSAGE("story: " << s.text << ", frames in neither mix " << s.neither << ", longest " << s.longest_neither);
    CHECK(s.text == "aba");  // 2*A1 + A2, then A1 + A2, then 2*A1 + A2 again
    // the worker's crossfades touch the wet part only: A2 plays on, and nothing steps beyond the ramp
    CHECK(s.longest_neither <= be::kRampFrames + 4);
    CHECK(s.neither <= 2 * (be::kRampFrames + 4));
    CHECK(max_step(rec) < kStepBound);
    // never silence: every 10 ms has a signal
    size_t quiet = 0;
    for (size_t w = 0; w + 1 < rec.size() / kWin; ++w) {
      const Tones tn = tones_in(rec, w);
      quiet += tn.a500 < 0.1;
    }
    CHECK(quiet == 0);
    CHECK(t.rig.out->rx->stats().overruns == 0);
    CHECK(fake().value("created") == 2);  // the failed instance was built anew by the restart
    CHECK(fake().value("live") == 1);
    break;
  }
}

TEST_CASE("encoder engine: processing per input: deselecting the last selected input takes the station out of processing, selecting it brings it back") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    TwoInputRig t("pi_route", "239.69.191.12", 15314, true, false, true);  // Icecast selected too: the worker stays when AES67 leaves
    auto& engine = t.rig.engine;
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.record_from_steady();
    wait_media(engine, 2 * 48000);
    t.select(false, false, true);  // no AES input is selected any more: AES67 plays, and is not processed
    CHECK(wait_for([&] { return t.rig.bypassed_for_source(); }, 2000));
    CHECK(t.rig.proc().reason.find("źródło bez processingu") == 0);
    CHECK(fake().value("live") == 1);
    wait_media(engine, 2 * 48000);
    t.select(true, false, true);
    CHECK(wait_for([&] { return t.rig.running(); }, 2000));
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 5 * 48000);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;
    const auto c = classify(rec, from, {kF1, kF0});
    const Story s = tell(c, 24000);
    MESSAGE("story: " << s.text << ", frames in neither mix " << s.neither << ", longest " << s.longest_neither);
    CHECK(s.text == "aba");  // processed, the station's own path (A1 + A2 at the plain delay), processed
    CHECK(s.longest_neither <= 4000);  // the output's delay changes twice (a pause of about 40 ms each)
    CHECK(max_step(rec) < kStepBound);
    CHECK(t.rig.out->rx->stats().overruns == 0);
    CHECK(fake().value("created") == 1);
    CHECK(logged("źródło AES67 przetwarzane"));
    break;
  }
}

TEST_CASE("encoder engine: processing per input: deselecting everything stops Stereo Tool, selecting again starts a new instance; disabling a selected input never restarts it") {
  TwoInputRig t("pi_stop", "239.69.191.16", 15318, true, false, false);  // AES 1 selected, no Icecast selection
  auto& engine = t.rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  CHECK(fake().value("created") == 1);
  const long long loads = fake().value("load_calls");  // one preset load per instance (a licence check is no sign: it runs on the fed audio)
  // disabling and enabling the selected input: the worker is kept (unfed while it is off), no restart
  t.rig.cfg.stations[0].inputs[0].enabled = false;
  engine.apply_config(ready(t.rig.cfg));
  CHECK(wait_for([&] { return t.rig.bypassed_for_source(); }, 2000));
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("live") == 1);
  t.rig.cfg.stations[0].inputs[0].enabled = true;
  engine.apply_config(ready(t.rig.cfg));
  CHECK(wait_for([&] { return t.rig.running(); }, 2000));
  CHECK(fake().value("created") == 1);
  CHECK(fake().value("load_calls") == loads);
  // nothing selected any more (no AES input, no Icecast): Stereo Tool stops, the status says so
  t.select(false, false, false);
  CHECK(wait_for([&] { return fake().value("live") == 0; }, 3000));
  CHECK(t.rig.proc().reason_code == be::ProcessingReason::NoSource);
  CHECK(logged("wyłączony"));
  // selected again: a new instance (its preset is loaded, its licence is checked on its first audio)
  t.select(true, false, false);
  CHECK(wait_for([&] { return t.rig.running(); }, 10000));
  CHECK(fake().value("created") == 2);
  CHECK(fake().value("load_calls") == loads + 1);
}

TEST_CASE("encoder engine: processing per input: the route follows the inputs' flags, never ProcessingSources::aes67") {
  TwoInputRig t("pi_flags", "239.69.191.15", 15317, true, false, true);  // Icecast selected too: the worker stays
  auto& engine = t.rig.engine;
  REQUIRE(processing_running(engine, "s1"));
  // the derived flag is stale and says "processed", but no input is: AES67 plays unprocessed
  auto& st = t.rig.cfg.stations[0];
  st.inputs[0].processing = false;
  st.inputs[1].processing = false;
  // (not ready(): it would take "aes67 and no input selected" for a 1.5 file and select every input)
  be::EncoderConfig c = t.rig.cfg;
  be::normalize_config(c);  // derives the flag from the inputs ...
  CHECK_FALSE(c.stations[0].processing.sources.aes67);
  c.stations[0].processing.sources.aes67 = true;  // ... so it is set after, to disagree with them
  engine.apply_config(c);
  CHECK(wait_for([&] { return t.rig.bypassed_for_source(); }, 2000));
  // the other way round: the flag says "nothing" but AES 1 is selected: AES67 is processed
  st.inputs[0].processing = true;
  c = t.rig.cfg;
  be::normalize_config(c);
  CHECK(c.stations[0].processing.sources.aes67);
  c.stations[0].processing.sources.aes67 = false;
  engine.apply_config(c);
  CHECK(wait_for([&] { return t.rig.running(); }, 2000));
  CHECK(fake().value("created") == 1);  // one worker throughout
}

TEST_CASE("encoder engine: processing per input: Icecast and AES 1 selected, a failover and back: each source's part on its bus") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    TwoInputRig t("pi_fail", "239.69.191.13", 15315, true, false, true, [](be::StationConfig& st) {
      st.source.failover = true;
      st.source.silence_s = 2;
      st.source.return_s = 2;
    });
    auto& engine = t.rig.engine;
    REQUIRE(processing_running(engine, "s1"));
    bp::sleep_ns(3'000'000'000);
    CHECK(playing_source(engine, "s1", be::StationSource::Aes67));
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.rig.out->start_recording(media_now(engine));
    wait_media(engine, 48000);
    t.rig.in->paused = true;  // the studio fails: both of its inputs
    t.in2->paused = true;
    REQUIRE(wait_for([&] { return status_of(engine, "s1").on_backup; }, 15000));
    CHECK(playing_source(engine, "s1", be::StationSource::Icecast));
    // Icecast is selected: the station stays in processing (the worker is fed, with Icecast on the wet bus)
    CHECK(t.rig.running());
    CHECK(processing_of(engine, "s1").processed_inputs == std::vector<std::string>{"Wejście", "Icecast"});
    wait_media(engine, 2 * 48000);
    t.rig.in->paused = false;
    t.in2->paused = false;
    REQUIRE(wait_for([&] { return !status_of(engine, "s1").on_backup; }, 15000));
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    const std::string map = level_map(rec);
    MESSAGE("heard: " << map);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;  // see kTriesWhenDisturbed
    CHECK(sounds_of(map) == "AIA");  // 2*A1 (+ A2), the processed Icecast tone (twice its level), 2*A1 (+ A2)
    CHECK(max_step(rec) < kStepBound * 2);
    if (max_step(rec) >= kStepBound * 2) {
      size_t at = 0;
      double worst = 0;
      for (size_t i = 1; i < rec.size(); ++i) {
        const double d = std::fabs(double(rec[i][0]) - double(rec[i - 1][0])) / kFull;
        if (d > worst) worst = d, at = i;
      }
      MESSAGE("largest step " << worst << " at frame " << at << " (window " << at / kWin << " of " << map.size() << ")");
    }
    CHECK(t.rig.out->rx->stats().overruns == 0);
    // the AES67 stretches: input 1 on the wet bus, input 2 on the dry one, bit for bit
    const auto c = classify(rec, from, {kF1});
    size_t checked = 0, wrong = 0;
    for (size_t w = 1; w + 1 < map.size(); ++w) {
      if (map[w - 1] != 'A' || map[w] != 'A' || map[w + 1] != 'A') continue;
      for (size_t i = 0; i < kWin; ++i) {
        ++checked;
        wrong += c[w * kWin + i] == 0;
      }
    }
    CHECK(checked > 40 * kWin);
    CHECK_MESSAGE(wrong == 0, "frames that are not 2*A1 + A2: " << wrong);
    CHECK(fake().value("created") == 1);
    CHECK(fake().value("live") == 1);
    break;
  }
}

TEST_CASE("encoder engine: processing per input: AES 1 processed, AES 2 and Icecast not: a source switch keeps A2 and the order") {
  for (int attempt = 1; attempt <= kTriesWhenDisturbed; ++attempt) {
    TwoInputRig t("pi_src", "239.69.191.14", 15316, true, false, false);
    auto& engine = t.rig.engine;
    const uint64_t gaps_at_start = aes67_of(engine, "s1").gaps;
    t.record_from_steady();
    wait_media(engine, 48000);
    t.rig.set_main(be::StationSource::Icecast);  // Icecast is not selected: the worker waits
    CHECK(wait_for([&] { return t.rig.bypassed_for_source(); }, 2000));
    wait_media(engine, 3 * 48000 / 2);
    t.rig.set_main(be::StationSource::Aes67);
    CHECK(wait_for([&] { return t.rig.running(); }, 2000));
    wait_media(engine, 2 * 48000);
    uint64_t from = 0;
    const Frames rec = t.rig.out->stop_recording(&from);
    REQUIRE(rec.size() > 3 * 48000);
    const std::string map = level_map(rec);
    MESSAGE("heard: " << map);
    MESSAGE(t.rig.counters());
    if (attempt < kTriesWhenDisturbed && disturbed(t.rig, gaps_at_start)) continue;
    CHECK(sounds_of(map) == "AiA");  // processed, Icecast as it is, processed
    CHECK(max_step(rec) < kStepBound);
    const auto c = classify(rec, from, {kF1});
    size_t checked = 0, wrong = 0;
    for (size_t w = 1; w + 1 < map.size(); ++w) {
      if (map[w - 1] != 'A' || map[w] != 'A' || map[w + 1] != 'A') continue;
      for (size_t i = 0; i < kWin; ++i) {
        ++checked;
        wrong += c[w * kWin + i] == 0;
      }
    }
    CHECK(checked > 40 * kWin);
    CHECK_MESSAGE(wrong == 0, "frames that are not 2*A1 + A2: " << wrong);
    CHECK(fake().value("created") == 1);
    break;
  }
}

#endif  // BAM_FAKE_STEREOTOOL_PATH

TEST_CASE("encoder engine: a repeating warning is logged first, then at most every 10 minutes, and its end once") {
  constexpr int64_t kEvery = 600'000'000'000LL;
  constexpr int64_t kSecond = 1'000'000'000LL;
  bam::encoder::detail::RepeatedWarning w;
  CHECK_FALSE(w.recovered());  // nothing was logged: no end to report
  CHECK(w.due(0, kEvery));      // the first one
  int64_t logged = 1;
  // a hang of 25 minutes, tried again every 1.5 s
  for (int64_t t = 1500 * 1'000'000LL; t < 25 * 60 * kSecond; t += 1500 * 1'000'000LL)
    if (w.due(t, kEvery)) ++logged;
  CHECK(logged == 3);  // at 0, 10 and 20 minutes
  CHECK(w.recovered());
  CHECK_FALSE(w.recovered());  // once
  CHECK(w.due(26 * 60 * kSecond, kEvery));  // a new fault is logged at once
  w.reset();
  CHECK_FALSE(w.recovered());  // gone by itself: no recovery line
}

// ---- the Icecast network card (1.5): a changed icecast_interface_ip reconnects the streams and
// the Icecast input, AES67 stays as it is ----

TEST_CASE("encoder engine: a changed Icecast network card reconnects the streams, AES67 is untouched") {
  be::testing::set_icecast_retry_schedule_ms({100});
  struct Restore {
    ~Restore() { be::testing::set_icecast_retry_schedule_ms({}); }
  } restore;
  FakeIcecast server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  be::StationConfig st;
  st.id = "s1";
  st.name = "Radio Karta";
  be::InputConfig in;
  in.sdp = make_sdp("Szum", "239.69.221.3", 15223);
  in.latency_us = 20000;
  st.inputs = {in};
  st.streams = {stream("str1", be::Codec::Flac, 0, 48000, server.port(), "/k.ogg")};
  cfg.stations = {st};
  cfg = ready(cfg);

  be::EncoderEngine engine(no_ptp());
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender sender(engine, "239.69.221.3", 15223, sig_a);
  auto stream_status = [&] { return engine.status().stations[0].streams[0]; };
  auto streaming = [&] { return stream_status().icecast.state == be::IcecastState::Streaming && stream_status().icecast.bytes_sent > 0; };
  REQUIRE(wait_for(streaming, 10000));
  const auto c1 = server.latest("/k.ogg");
  REQUIRE(c1);
  const be::EncoderStatus before = engine.status();

  // another card (this computer's own loopback address): the stream goes over a new connection
  cfg.icecast_interface_ip = kLoopback;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] {
    const auto c = server.latest("/k.ogg");
    return c && c->id != c1->id && streaming();
  }, 10000));
  CHECK_FALSE(c1->open.load());
  CHECK(stream_status().started_ns != before.stations[0].streams[0].started_ns);
  // AES67 side: the station and its input are the same ones
  const be::EncoderStatus after = engine.status();
  CHECK(after.stations[0].started_ns == before.stations[0].started_ns);
  CHECK(after.stations[0].inputs[0].receiver_id == before.stations[0].inputs[0].receiver_id);

  // the same card again: nothing restarts
  const auto c2 = server.latest("/k.ogg");
  const int64_t started = stream_status().started_ns;
  engine.apply_config(ready(cfg));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(server.latest("/k.ogg")->id == c2->id);
  CHECK(stream_status().started_ns == started);

  // a card that is not there: the Polish error, and it keeps trying
  cfg.icecast_interface_ip = "192.0.2.1";
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return stream_status().icecast.error == "karta sieciowa Icecast niedostępna (adres 192.0.2.1)"; }, 10000));
  REQUIRE(wait_for([&] { return stream_status().icecast.reconnects >= 2; }, 10000));
  CHECK(stream_status().icecast.error.find("hackme") == std::string::npos);
  CHECK(engine.status().stations[0].inputs[0].receiver_id == before.stations[0].inputs[0].receiver_id);

  // back to automatic: it streams again
  cfg.icecast_interface_ip.clear();
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return streaming() && stream_status().icecast.error.empty(); }, 10000));
}

TEST_CASE("encoder engine: a changed Icecast network card reconnects the Icecast input, AES67 is untouched") {
  const std::string group = "239.69.190.9";
  constexpr uint16_t kInPort = 15298;
  IceRetry retry(100);
  ToneServer server;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.stations = {source_station(group, kInPort, server.url())};
  cfg = ready(cfg);
  be::EncoderEngine engine(aes67_options(no_ptp()));
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  AesSender in(engine, group, kInPort, tone_aes);
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
  const auto before = status_of(engine, "s1");
  const int connections = server.connections();

  cfg.icecast_interface_ip = kLoopback;
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return server.connections() > connections && ice_playing(engine, "s1"); }, 20000));
  const auto after = status_of(engine, "s1");
  CHECK(after.started_ns == before.started_ns);
  CHECK(after.inputs[0].receiver_id == before.inputs[0].receiver_id);

  // not on this computer: the input's error and retries
  cfg.icecast_interface_ip = "192.0.2.1";
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] {
    const auto s = status_of(engine, "s1").icecast_input;
    return s.state == be::IcecastInputStatus::State::Error && s.error == "karta sieciowa Icecast niedostępna (adres 192.0.2.1)" &&
           s.reconnects >= 2;
  }, 10000));
  CHECK(status_of(engine, "s1").inputs[0].receiver_id == before.inputs[0].receiver_id);

  // automatic again
  cfg.icecast_interface_ip.clear();
  engine.apply_config(ready(cfg));
  REQUIRE(wait_for([&] { return ice_playing(engine, "s1"); }, 20000));
}

#endif  // BAM_WITH_CODECS
