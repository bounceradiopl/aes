// SPDX-License-Identifier: GPL-3.0-or-later
// Internal pieces of the Bounce Encoder engine (engine.hpp): inputs, the PTP slave, stations and
// stream workers. Everything here is built on an API thread and handed to the audio threads
// whole; see engine.hpp for the thread layout.
#pragma once
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "bam/clock.hpp"
#include "bam/encoder/config.hpp"
#include "bam/encoder/dsp.hpp"
#include "bam/encoder/engine.hpp"
#include "bam/encoder/icecast.hpp"
#include "bam/platform/udp.hpp"
#include "bam/ptp_slave.hpp"
#include "bam/rx_stream.hpp"
#include "bam/timeline.hpp"
#include "icecast_input.hpp"

namespace bam::encoder::detail {

// Linear level (1.0 = full scale) -> dBFS, floored at -120.
float level_db(float linear);

class Aes67Output;  // aes67_output.hpp

// A warning that repeats while a fault lasts (a Stereo Tool that hangs is tried again every
// second): the first occurrence is logged, the next ones at most once per `every_ns`, and the end
// of the fault once (recovered() is true only if something was logged). The in-memory log keeps
// 500 lines, so a long fault must not fill it. One thread only.
class RepeatedWarning {
 public:
  bool due(int64_t now_ns, int64_t every_ns) {
    if (open_ && now_ns - last_ns_ < every_ns) return false;
    open_ = true;
    last_ns_ = now_ns;
    return true;
  }
  bool recovered() {
    const bool was = open_;
    open_ = false;
    return was;
  }
  void reset() { open_ = false; }  // the fault went away by itself: nothing to report

 private:
  bool open_ = false;
  int64_t last_ns_ = 0;
};

// ---- inputs (inputs.cpp) ----

// One received AES67 input: its socket (joined to the SDP group, with the source filter when
// the SDP has one), the RxStream and the ring pair it writes on the media clock. Immutable after
// make_input_rx() except for the RxStream state, which only the network thread touches, and
// latency_frames, which a latency edit changes in place (engine side, with the RxStream's own
// copy set through RxStream::set_latency_frames).
struct InputRx {
  InputRx();
  ~InputRx();
  InputRx(const InputRx&) = delete;
  InputRx& operator=(const InputRx&) = delete;
  const uint64_t id;  // unique per receiver built (status: receiver_id)
  std::string key;  // SDP | interface: the input's identity (another key is another input)
  std::string name;
  std::string group;
  std::string source;  // sender address from a=source-filter, may be empty
  uint16_t port = 0;
  uint32_t latency_frames = 0;  // engine (API/housekeeping) side, under the engine lock; RxStream has its own
  std::string error;  // Polish; set when the SDP or the socket failed (then stream is null)
  bool retryable = false;    // the socket failed (not the SDP): worth another make_input_rx()
  int64_t attempted_ns = 0;  // when the socket was tried
  platform::UdpSocket socket;
  std::array<std::vector<int32_t>, 2> samples;
  std::array<std::vector<uint32_t>, 2> tags;
  std::array<ChannelRing, 2> rings;
  std::unique_ptr<RxStream> stream;
};

std::string input_key(const InputConfig& in, const std::string& iface);
// Parses the SDP, allocates the rings, opens the socket on the SDP port and joins the group.
std::shared_ptr<InputRx> make_input_rx(const InputConfig& in, const std::string& iface);

using RxSet = std::vector<std::shared_ptr<InputRx>>;

// The IPv4 address of the default network card (platform::default_interface_ip(), or the test
// hook); empty when none is up.
std::string default_interface_ip();

// Opens an AoIP receive socket (inputs, PTP, SAP) on the AoIP card: the card's address goes to
// platform::UdpSocket::open (Windows binds to it, POSIX ignores it; an empty address is 0.0.0.0).
// One place for all three callers, so a test can see what each of them passes (testing::last_card_open).
std::optional<platform::UdpSocket> open_card_socket(uint16_t port, std::string* error, const std::string& card_ip);

// EncoderConfig::aoip_bind_card, set by the engine on every apply: false makes open_card_socket
// pass "" (the 1.6 wildcard bind) whatever card the callers name.
void set_bind_card(bool on);

// Whether `ip` is an IPv4 address of one of this computer's cards (loopback included); the test
// hook replaces the interface list.
bool address_present(const std::string& ip);

// A delay line counted by testing::live_delay_lines().
std::shared_ptr<DelayLine> make_delay_line();
// How long a receiver whose socket failed waits before the next attempt (5 s).
int64_t input_retry_ns();

namespace testing {
int live_input_receivers();  // InputRx objects alive (sockets open or not)
int live_delay_lines();      // delay lines alive (23 MB each)
void fail_next_input_opens(int n);  // the next n socket opens fail (0 = off)
void set_input_retry_ms(int ms);    // retry interval for failed sockets (0 = the default 5 s)
int input_receivers_freed_on_rx_thread();  // InputRx objects destroyed on the network thread
// Replaces platform::default_interface_ip() for the automatic interface (empty = the real one).
void set_default_interface_hook(std::function<std::string()> hook);
// While on, open_card_socket remembers the card address of its last call per port (on = false forgets all).
void record_card_opens(bool on);
// The address the last open_card_socket call for `port` was given ("" is 0.0.0.0), or nullopt when
// there was none (a caller that skips open_card_socket shows as nullopt).
std::optional<std::string> last_card_open(uint16_t port);
// How many times open_card_socket was called for `port` since record_card_opens(true).
int card_open_count(uint16_t port);
// Replaces the interface list address_present() reads (empty = the real one).
void set_address_present_hook(std::function<bool(const std::string&)> hook);
}  // namespace testing

// The network thread: receives every input of the current set (re-read every pass), dispatching
// a datagram only to the input whose group (and source, when filtered) it was sent to.
class RxThread {
 public:
  explicit RxThread(const ClockSource& clock);
  ~RxThread();  // stop()
  // Returns the set it replaces. The network thread may still be using that set: the caller
  // keeps it until it holds the only reference, so its sockets and rings are never released on
  // the network thread.
  std::shared_ptr<const RxSet> set_inputs(std::shared_ptr<const RxSet> inputs);
  void stop();

 private:
  void run();
  std::shared_ptr<const RxSet> snapshot() const;

  const ClockSource& clock_;
  mutable std::mutex m_;
  std::shared_ptr<const RxSet> inputs_;
  std::atomic<bool> running_{true};
  std::thread thread_;
};

// ---- PTP (ptp_client.cpp) ----

// The PTP dataset of a configuration: role and announce priorities, like BounceAES Master's.
PtpLocal ptp_local_from(const EncoderConfig& cfg);

// PTP on the configured domain and interface; steers `clock` once it follows a master. In the
// default role (slave) it transmits nothing but Delay_Req. In role auto or preferred it takes part
// in the best master clock algorithm and, when this computer's dataset is the best, becomes the
// master (Announce, Sync, Follow_Up, Delay_Resp), exactly like BounceAES Master's PTP worker.
// Without a master the clock is left as it is (free-running on the local clock).
class PtpClient {
 public:
  PtpClient(ClockSource& clock, int domain, std::string iface, PtpLocal local = {});
  ~PtpClient();  // stop()
  void stop();
  // Role and priorities change live (the PTP thread picks them up within ~10 ms); no restart.
  void set_local(const PtpLocal& local);
  PtpStatus status() const;
  std::string error() const;
  int domain() const { return domain_; }
  const std::string& iface() const { return iface_; }

 private:
  void run();
  ClockSource& clock_;
  const int domain_;
  const std::string iface_;
  ClockIdentity self_;
  mutable std::mutex m_;
  PtpStatus status_;
  std::string error_;
  PtpLocal local_;                    // under m_
  std::atomic<uint64_t> local_version_{0};
  std::atomic<bool> running_{true};
  std::thread thread_;
};

// ---- stream workers (stream_worker.cpp) ----

// The bounded handover from a station thread to one stream worker: interleaved float stereo
// frames, at most `capacity` of them; a push that does not fit drops the oldest frames and
// counts them. Both sides hold the lock only to copy.
// With positions (the processing worker): each push says the mix position of its first frame,
// and a pop never spans a jump in it and says the position of its first frame. A push without
// one follows on from the last.
class AudioQueue {
 public:
  // `paired`: the processing worker's queue, 4 floats per frame (the wet pair, then the dry pair of a
  // frame, fed by push_pair); false: a stereo queue, 2 floats per frame.
  explicit AudioQueue(size_t capacity_frames, bool paired = false);
  void push(const float* stereo, size_t frames) { put(stereo, frames, false, 0); }
  void push(const float* stereo, size_t frames, uint64_t pos) { put(stereo, frames, true, pos); }
  // Only for a paired queue (asserted): the wet pair and the dry pair of each frame go in together,
  // in one step (`dry` null: silent), so the two never part.
  void push_pair(const float* wet, const float* dry, size_t frames, uint64_t pos) {
    assert(paired_);
    put(wet, frames, true, pos, dry);
  }
  // Waits up to wait_ms for frames, then takes up to max_frames; 0 when none (or woken).
  size_t pop(float* out, size_t max_frames, int wait_ms, uint64_t* pos = nullptr);
  void wake();  // makes a waiting pop() return
  size_t size_frames() const;  // frames waiting now
  uint64_t dropped_frames() const { return dropped_.load(std::memory_order_relaxed); }
  size_t capacity_frames() const { return capacity_; }

 private:
  // From frame number `index` on (frames numbered as they entered the ring, dropped ones too),
  // the positions go on from `pos`.
  struct Jump {
    uint64_t index = 0, pos = 0;
  };
  static constexpr size_t kJumps = 32;  // more waiting drops the frames before the oldest
  void put(const float* stereo, size_t frames, bool has_pos, uint64_t pos, const float* dry = nullptr);
  void drop_oldest(size_t frames);  // under m_
  void advance(size_t frames);      // under m_: the head moved on

  mutable std::mutex m_;
  std::condition_variable cv_;
  std::vector<float> ring_;
  const size_t capacity_;
  const bool paired_;    // wet and dry pair per frame
  const size_t stride_;  // floats per frame: 4 paired, else 2
  size_t head_ = 0;  // oldest frame
  size_t size_ = 0;
  bool woken_ = false;
  std::atomic<uint64_t> dropped_{0};
  uint64_t head_index_ = 0;  // the oldest frame's number
  uint64_t head_pos_ = 0;    // and its position
  uint64_t tail_pos_ = 0;    // the position a push that follows on starts at
  std::array<Jump, kJumps> jumps_{};  // after the head, oldest first
  size_t jump_first_ = 0, jumps_n_ = 0;
};

std::string stream_key(const StreamConfig& s, const std::string& station_name, const std::string& local_ip = {});
// Icecast queue limit: about 5 s of the stream, at least 64 KB (ruling E6).
size_t icecast_queue_limit(const StreamConfig& s);

// One enabled stream: its queue from the station, the thread running gain + resampling and the
// encoder, and the Icecast client. Built (and its encoder opened) on the calling thread.
class StreamWorker {
 public:
  static constexpr size_t kQueueFrames = size_t(kStationRate) * 5;  // 5 s
  // local_ip: the Icecast network card (EncoderConfig::icecast_interface_ip; empty = automatic).
  StreamWorker(const StreamConfig& cfg, const std::string& station_name, const std::string& local_ip = {});
  ~StreamWorker();  // stop()
  StreamWorker(const StreamWorker&) = delete;
  StreamWorker& operator=(const StreamWorker&) = delete;

  const std::string& key() const { return key_; }
  const StreamConfig& config() const { return cfg_; }
  // False when the encoder could not be made or opened (status() says why): nothing runs, and
  // the station does not feed it.
  bool active() const { return active_; }
  // Station thread: hands over a block of the mix (never waits on the encoder or the network).
  void push(const float* stereo, size_t frames) { queue_.push(stereo, frames); }
  // Any thread: the new gain is applied by the worker thread (ramped).
  void set_gain_db(double db);
  double gain_db() const { return gain_db_.load(); }  // the gain set last
  void stop();
  StreamStatus status() const;

 private:
  void run();
  bool reopen();  // worker thread: (re)opens the encoder; false with the error recorded
  void set_error(std::string e);

  StreamConfig cfg_;  // as built (gain updated through set_gain_db)
  const std::string key_;
  const int64_t started_ns_;
  AudioQueue queue_;
  std::unique_ptr<AudioEncoder> encoder_;
  std::unique_ptr<StreamConditioner> conditioner_;
  std::unique_ptr<IcecastClient> client_;
  std::atomic<bool> restart_{false};  // set on the client thread (on_reconnect)
  std::atomic<double> gain_db_;
  std::atomic<uint64_t> conditioner_dropped_{0};
  std::array<std::atomic<float>, 2> peak_{};
  mutable std::mutex error_m_;
  std::string error_;
  bool active_ = false;  // set once by the constructor
  std::atomic<bool> running_{true};
  std::thread thread_;
};

// ---- Stereo Tool processing (processing_worker.cpp) ----

// The reason of a station held by the crash-loop guard (ProcessingReason::PreviousCrash).
inline constexpr const char* kPreviousCrashReason =
    "awaria przy poprzednim uruchomieniu — processing wyłączony, uruchom ponownie ręcznie (Uruchom ponownie processing)";

// The reason of a station whose playing source is not processed (ProcessingReason::SourceBypassed).
inline constexpr const char* kSourceBypassedReason =
    "źródło bez processingu — grające źródło stacji nie jest wybrane do processingu (Stereo Tool czeka)";
// Processing is configured but no source is selected: there is no Stereo Tool at all (ProcessingReason::NoSource).
inline constexpr const char* kNoSourceReason =
    "processing skonfigurowany, ale nie wybrano żadnego źródła — sygnał stacji idzie bez processingu";

// What a ProcessingWorker runs with, fixed for its lifetime.
struct ProcessingSettings {
  std::string license_key;  // the effective key (the station's, else the default); a secret: never logged
  std::string preset_path;  // the .sts to load; empty: Stereo Tool's own defaults
  std::string home_dir;     // the instance's home folder; empty: the library's default
  int web_port = 0;         // the instance's web interface (127.0.0.1 only); 0: off
  std::string station_name;  // for the log ("Processing stacji „…”"); empty: the station id
  std::string setup_error;  // Polish: why processing cannot be set up at all (nothing is created)
  // The streams the output goes to from the first block on (set_streams() replaces them later):
  // a worker never hands a block to no stream list.
  std::vector<std::shared_ptr<StreamWorker>> streams;
  // Instances to wait for before this one is created (other workers' instance_gone(), being
  // stopped): the ones on the same web interface port, which is one socket, and the station's own
  // old one (the same home folder, also without a web port). Waited for at most the
  // stop timeout + 1 s (an instance stuck in the library keeps its port: then it is refused,
  // logged); meanwhile the streams get the unprocessed mix, as during any setup.
  std::vector<std::shared_ptr<const std::atomic<bool>>> wait_for_gone;
  // Tests: sees every block handed to the streams, with the mix position of its first frame, on
  // the output thread (must not allocate).
  std::function<void(const float* stereo, size_t frames, uint64_t pos)> output_tap;
  // Tests: called on the Stereo Tool thread after each block it processed.
  std::function<void()> st_block_tap;
};

namespace testing {
// How long stop() waits for the Stereo Tool thread before leaving it (0: the default 5 s).
void set_processing_stop_timeout_ms(int ms);
// The engine's automatic retries after "too slow" (ruling S1): the waits before retry 1, 2, 3 and
// every later one, and how long processing must run to start the count again (empty / 0: the
// defaults 30 s, 2, 5, 10 min and 10 min).
void set_processing_retry_ms(std::vector<int> waits_ms, int reset_ms);
// Runs in apply_config right after a processing worker was built, before the station gets its
// plan (e.g. as long as a slow log line); empty: none.
void set_processing_built_hook(std::function<void()> hook);
// How long a preset save is waited for (0: the default 10 s).
void set_save_preset_timeout_ms(int ms);
}  // namespace testing

// How long a preset save is waited for (EncoderEngine::save_processing_preset): 10 s.
int save_preset_timeout_ms();

// The last kSlots values one thread wrote, numbered 1, 2, ... (their seq), read by any thread
// without a lock and without blocking the writer (ProcessingWorker's events).
class EventRing {
 public:
  static constexpr size_t kSlots = 32;
  void push(uint64_t value);  // the one writer thread only
  // Appends (seq, value) of every event after `since` that is still intact, oldest first, and
  // returns the seq to pass next time. An event the writer overwrote meanwhile (more than
  // kSlots - 1 newer ones) is left out: the caller sees the gap in seq. `between` (tests) runs
  // after the slots were read, before they are checked.
  uint64_t read(uint64_t since, std::vector<std::pair<uint64_t, uint64_t>>* out,
                const std::function<void()>& between = {}) const;

 private:
  std::array<std::atomic<uint64_t>, kSlots> slots_{};
  std::atomic<uint64_t> seq_{0};
};

// A change of a worker's state or reason (ProcessingWorker::events_since), for the engine's log.
struct ProcessingEvent {
  uint64_t seq = 0;  // 1, 2, ... per worker
  ProcessingState state = ProcessingState::Off;
  ProcessingReason reason_code = ProcessingReason::None;
  std::string reason;  // Polish, as in ProcessingStatus (empty when running)
};

// Stereo Tool between a station and its streams (spec §3), one per station with processing.
//
// Threads: the station thread only copies its mix into the bounded queue (push). The output
// thread takes it in blocks of 10 ms, keeps the unprocessed signal in a ring (the bypass), hands
// each block to the Stereo Tool thread and waits for it, then crossfades processed and
// unprocessed and hands the result to the streams and the AES67 output. Output frame j is made
// of input frame j and carries the mix position input frame j was pushed with. The Stereo Tool
// thread owns the instance: it creates it, loads the preset, measures the latency and processes
// the blocks. Neither audio thread allocates per block, and no lock is held across a Stereo Tool
// call; the output thread never waits on Stereo Tool for more than kMaxBehindNs, so a stuck or
// slow Stereo Tool ends in the bypass, not in silence.
//
// Processing per input (1.6): the station hands over two stereo blocks per tick, the wet one (the
// selected inputs) and the dry one (the others), at the same positions; they travel in one queue.
// The output is `Stereo Tool(wet) + dry`: every ring is indexed by input frame, so the dry signal
// is delayed by exactly the delay of the processed wet signal. In every state (bypass, crossfade
// to or from processing) the output is the wet path (processed, unprocessed or the crossfade of
// both) plus the dry signal on that same delay: only the wet part is ever crossfaded, and the
// output is never silent. Without a dry block (null: the all-selected station) nothing is added,
// and the output is the one of 1.5 bit for bit.
//
// Timing: both paths are delayed by the same delay_frames() = Stereo Tool latency + kRampFrames
// (the margin lets every switch away from Stereo Tool crossfade over kRampFrames, even when the
// failed block itself never came back). The delay is 0 until the latency is known and never
// shrinks; when it grows the output pauses for the difference (the streams get the audio later,
// nothing is skipped or inserted). Every switch processed <-> unprocessed is a kRampFrames
// crossfade of the two, aligned.
// For the engine: that pause happens once, when Stereo Tool becomes ready (about 90 ms with the
// real library: 4096 + 240 frames): for that long the streams get nothing at all, then the audio
// goes on where it stopped; no silence is inserted. A restart pauses again only if the latency
// grew. Audio pushed before Stereo Tool is ready comes out unprocessed with no delay.
//
// Bypass (spec §3): until Stereo Tool is ready and its licence was found valid for the settings
// (checked after kLicenceFirstCheckFrames of processed audio, then every kLicenceCheckFrames);
// for good on a licence found invalid or a Stereo Tool failure; and when Stereo Tool cannot keep
// up ("kolejka > 200 ms"): a call out for longer than kMaxBehindNs (stuck), a backlog of more
// than kMaxBehindNs of audio that has not shrunk over kBehindWindowNs (slower than real time; the
// window is long enough for a Stereo Tool at 95 % CPU to show its drain above the 10 ms jitter of
// the queue), or a backlog of kMaxBacklogFrames that has not shrunk over kCapWindowNs (the queue
// would overflow soon). A burst after a station stall that Stereo Tool drains never trips it.
// restart() leaves the bypass. Every change of state or reason is an event (events_since) the
// engine logs; an event keeps the failure text of its moment.
class ProcessingWorker {
 public:
  static constexpr size_t kQueueFrames = size_t(kStationRate) * 2;  // 2 s from the station
  static constexpr size_t kBlockFrames = 480;                       // 10 ms per Stereo Tool call
  static constexpr uint32_t kMaxLatencyFrames = kStationRate / 2;   // a longer latency is refused
  static constexpr int64_t kMaxBehindNs = 200'000'000;
  static constexpr size_t kBehindFrames = size_t(kStationRate) / 5;          // kMaxBehindNs of audio
  static constexpr int64_t kBehindWindowNs = 500'000'000;
  static constexpr size_t kMaxBacklogFrames = size_t(kStationRate) * 3 / 2;  // 1.5 s: bypass before the queue drops
  // A backlog over kMaxBacklogFrames that has not shrunk over this long bypasses (Stereo Tool
  // drains 10 ms more than the queue's jitter in it below about 90 % CPU).
  static constexpr int64_t kCapWindowNs = 100'000'000;
  static constexpr uint64_t kLicenceFirstCheckFrames = kStationRate / 2;
  // Re-checked every 250 ms of audio (cheap in the fake; Task 7 measures the real library's cost).
  static constexpr uint64_t kLicenceCheckFrames = kStationRate / 4;
  static constexpr size_t kEventSlots = EventRing::kSlots;  // events kept for events_since()

  // Starts both threads; the instance is built on the Stereo Tool thread (meanwhile, and on any
  // failure, the streams get the unprocessed mix).
  ProcessingWorker(const ProcessingSettings& s, std::string station_id);
  ~ProcessingWorker();  // stop()
  ProcessingWorker(const ProcessingWorker&) = delete;
  ProcessingWorker& operator=(const ProcessingWorker&) = delete;

  // Station thread: hands over a block of the mix (copies only, never waits on Stereo Tool);
  // `pos` is the mix position of its first frame. `wet` goes through Stereo Tool; `dry` (null:
  // silent, the case of a station whose selected inputs are all its inputs) is the rest of the mix at
  // the same positions: it is delayed by the same delay as the processed signal and added to it,
  // frame for frame, and Stereo Tool never touches it (1.6, processing per input).
  void push(const float* wet, const float* dry, size_t frames, uint64_t pos);
  void push(const float* wet, size_t frames, uint64_t pos) { push(wet, nullptr, frames, pos); }
  // Any thread: the streams the output goes to, taken by the output thread at its next block;
  // lists it let go of are released here (on the caller's thread), or by stop().
  void set_streams(std::vector<std::shared_ptr<StreamWorker>> streams);
  // Any thread: the station's AES67 output (null: none), taken like the streams. This worker is
  // its one writer from then until it faded out (or stopped): a switch away from the worker goes
  // through fade_out()/faded_out() before the station writes the output itself.
  // `base_frames` (kNoAes67Base: the caller sets the output's delay) is what the output's delay is
  // above this worker's own delay_frames(): the output thread sets base + delay_frames() itself,
  // when it takes the output and at every growth of the delay, before it emits under the new one.
  static constexpr uint32_t kNoAes67Base = UINT32_MAX;
  void set_aes67(std::shared_ptr<Aes67Output> out, uint32_t base_frames = kNoAes67Base);
  // Any thread: leaves the bypass and tries again (a failed or missing instance is built anew,
  // a working one is kept with its settings). After a crash nothing is created until the
  // service restarts; while Stereo Tool is stuck in a call, the restart waits for it to return.
  void restart();
  // Any thread: loads another preset into the running instance (a restart that loads it first:
  // crossfade to the unprocessed signal, the preset, the latency, the licence check, crossfade
  // back). A missing or failed instance is built with it.
  void set_preset(std::string sts_path);
  // Any thread: the station's name in the worker's own log lines (after a rename).
  void set_station_name(std::string name);
  // Any thread (not the audio threads): saves the instance's current settings to `sts_path` on the
  // Stereo Tool thread, between two blocks, and waits up to timeout_ms for it. Meanwhile the
  // output waits too; a save longer than kMaxBehindNs bypasses (reason Saving, never "too slow")
  // until it is over, then processing goes on by itself (a new session on the same instance, no
  // restart). false with a Polish *error; *busy is set when another save was under way.
  bool save_preset(const std::string& sts_path, int timeout_ms, std::string* error, bool* busy = nullptr);
  // Any thread: fades the output out over kRampFrames of the next frames emitted, then hands
  // nothing more to the streams nor the AES67 output (faded_out()). For a switch away from this
  // worker: the station's new path fades in once faded_out() (the engine waits for it, bounded).
  void fade_out() { fade_wanted_.store(true, std::memory_order_relaxed); }
  // Not while a resume() is pending: the output thread clears its flag when it handles the resume
  // (up to ~20 ms later), and until then the worker may still deliver, so "faded out" must not be true.
  bool faded_out() const {
    return faded_out_.load(std::memory_order_acquire) && !resume_.load(std::memory_order_acquire);
  }
  // Any thread: undoes fade_out() (a fade under way turns back, a faded-out worker comes back), for
  // a station whose playing source enters its processing again, or a fade out that did not finish.
  // The instance stays; what Stereo Tool still holds from before is not used: the output goes on
  // at the next input frame, unprocessed, and crossfades into processing like a new session (the
  // licence is not checked again). The station's streams and AES67 output are set, and the station
  // pushes again, after this call. resume_pending() is true until the output thread did it (within
  // its 20 ms look at the flags, or at the first block that arrives, whichever is first).
  void resume() {
    fade_wanted_.store(false, std::memory_order_relaxed);
    resume_.store(true, std::memory_order_release);
  }
  bool resume_pending() const { return resume_.load(std::memory_order_acquire); }
  ProcessingStatus status() const;
  // Any thread: whether the station output is on the meter wall. Only then does the output thread
  // look at the samples it delivers (spec §5: no extra work for a station without the meter).
  void set_meter_wanted(bool wanted) { meter_wanted_.store(wanted, std::memory_order_relaxed); }
  bool meter_wanted() const { return meter_wanted_.load(std::memory_order_relaxed); }
  // Any thread: the highest sample (linear, per side) of the last two 50 ms windows the streams got;
  // nullopt unless the meter is wanted and a window was published within 200 ms (a worker that is
  // not delivering: the caller reads the station's mix instead).
  std::optional<std::array<float, 2>> output_meter() const;
  // Any thread: the state changes after event `since` (0: all kept), oldest first; returns the
  // seq to pass next time. Only the last kEventSlots - 1 are kept: the caller sees the gap in seq.
  uint64_t events_since(uint64_t since, std::vector<ProcessingEvent>* out) const;
  uint32_t delay_frames() const { return delay_.load(std::memory_order_relaxed); }
  // The web interface port it was built with (ProcessingSettings::web_port).
  int configured_web_port() const;
  // Stereo Tool's web interface password of every instance this worker builds (random, fixed for
  // the worker's lifetime; account "Admin"). A secret: never logged, never in the status.
  const std::string& web_password() const;
  // Its Stereo Tool thread holds an instance right now (a worker in the bypass for want of a
  // library, a preset or after a failure holds none).
  bool has_instance() const;
  // Set once its Stereo Tool thread has let go of the instance for good (after stop(); never when
  // that thread is stuck in the library): ProcessingSettings::wait_for_gone of a later worker.
  std::shared_ptr<const std::atomic<bool>> instance_gone() const;
  // Stops both threads; waits for the Stereo Tool thread at most the stop timeout (a call stuck
  // in the library leaves that thread behind, logged). Idempotent.
  void stop();
  // Before stop() when the process ends next (ruling S7): the Stereo Tool thread lets go of its
  // instance without deleting it (StereoToolInstance::leave_to_process_exit), so the stop does not
  // wait for stereoTool_Delete. instance_gone() is then never set (the instance keeps its port).
  void keep_instance_at_stop();

  struct Core;  // shared with the Stereo Tool thread, which may outlive the worker (stop())

 private:
  enum class Mode { Dry, Probation, Processed };
  using Reason = ProcessingReason;
  enum class Pending { None, Setup, Job };
  void run();
  void take_outputs();
  void sync_aes67_delay();  // output thread: the AES67 output's delay = base + delay_frames()
  void resume_output();     // output thread: resume()
  void begin_restart();
  void resume_session();
  bool preset_pending() const;
  bool take_result(bool wait);    // a finished Stereo Tool command, handled; false when none
  void wait_job();
  void go_dry(Reason why, ProcessingState state);
  void set_state(ProcessingState state, Reason why);  // output thread (and constructor / stop())
  std::string reason_text(Reason why, uint64_t failure_id) const;
  bool falling_behind(int64_t now);
  void emit();
  void deliver(const float* stereo, size_t frames, uint64_t pos);

  const std::string station_id_;
  AudioQueue in_;
  std::shared_ptr<Core> core_;
  std::function<void(const float*, size_t, uint64_t)> output_tap_;
  PeakMeter out_meter_{kStationRate / 20};  // written by deliver() (the output thread) while wanted
  std::atomic<bool> meter_wanted_{false};

  std::mutex streams_m_;
  std::shared_ptr<const std::vector<std::shared_ptr<StreamWorker>>> pending_streams_;
  std::shared_ptr<Aes67Output> pending_aes67_;
  bool aes67_pending_ = false;  // pending_aes67_ is set (null removes the output)
  // At most one list and one AES67 output the output thread let go of since the last
  // set_streams()/set_aes67() (it takes one pending of each at a time); released by those or stop().
  std::vector<std::shared_ptr<const void>> graveyard_;
  std::atomic<bool> has_pending_outputs_{false};

  // output thread only
  std::shared_ptr<const std::vector<std::shared_ptr<StreamWorker>>> streams_;
  std::shared_ptr<Aes67Output> aes67_;
  // wet_/dry_/proc_: rings indexed by input frame: the wet signal as it came in (the bypass), the dry
  // signal, and the wet signal after Stereo Tool. quad_: a block from the queue, wet pair then dry pair
  // per frame; block_: its wet half, the block handed to Stereo Tool.
  std::vector<float> block_, quad_, wet_, dry_, proc_, out_;
  std::vector<uint64_t> at_;   // ring indexed by input frame: its mix position
  int64_t written_ = 0;        // input frames in dry_ so far (the next input frame's index)
  int64_t emitted_ = 0;        // the next input frame to emit
  int64_t proc_end_ = 0;       // proc_ holds processed frames [session_start_, proc_end_)
  int64_t session_start_ = 0;  // first input frame of the current Stereo Tool session
  uint32_t session_latency_ = 0;
  int64_t job_start_ = 0;      // input frame of the block at the Stereo Tool thread
  size_t job_frames_ = 0;
  Mode mode_ = Mode::Dry;
  bool licence_ok_ = false;    // the current session's licence check passed
  Pending pending_ = Pending::None;
  bool restart_wanted_ = false;
  bool reload_wanted_ = false;  // a new preset (set_preset) waits for a restart to load it
  bool resume_after_save_ = false;  // in the bypass for a save: back into processing once it is over
  GainRamp fade_{1.0};          // fade_out(): the output level
  bool fading_ = false;
  bool fade_up_ = false;  // resume() turned a fade out back: fading_ ends when the level is 1 again
  bool faded_ = false;
  int64_t job_posted_ns_ = 0;  // when the block at the Stereo Tool thread was handed over
  int64_t window_ns_ = 0;      // start of the backlog window (0: backlog under kBehindFrames)
  size_t window_backlog_ = 0;  // the backlog at window_ns_
  int64_t cap_ns_ = 0;         // when the backlog was last looked at above kMaxBacklogFrames (0: below)
  size_t cap_backlog_ = 0;     // the backlog then
  GainRamp mix_{0.0};          // share of the processed signal
  uint64_t failure_id_ = 0;    // the failure text of the last failed Stereo Tool command (Core)

  std::atomic<uint32_t> delay_{0};
  uint32_t pending_aes67_base_ = kNoAes67Base;  // under streams_m_
  uint32_t aes67_base_ = kNoAes67Base;          // the output thread's
  // state << 56 | reason << 48 | failure id: read together; the failure id names the text the
  // state was set with (Core keeps the last few), so a later failure does not change it
  std::atomic<uint64_t> status_{0};
  EventRing events_;  // status_ values
  std::atomic<bool> restart_{false};
  std::atomic<bool> preset_change_{false};
  std::atomic<bool> fade_wanted_{false};
  std::atomic<bool> faded_out_{false};
  std::atomic<bool> resume_{false};
  std::atomic<bool> running_{true};
  std::atomic<bool> stopped_{false};
  std::thread out_thread_;
  std::thread st_thread_;
};

// ---- stations (station.cpp) ----

// What a station thread runs: replaced as a whole by apply_config, never changed in place.
struct StationPlan {
  struct Input {
    std::shared_ptr<InputRx> rx;
    std::shared_ptr<DelayLine> delay;  // kept across plans while the input stays enabled
    double gain = 1.0;                 // linear
    double delay_s = 0;
    // InputConfig::processing: the input goes to the wet bus (Stereo Tool) while the plan has a
    // processing worker; every other input to the dry bus. Without a worker it makes no difference.
    bool processing = false;
  };
  // The enabled inputs in any order; an input's identity is its delay line (see Station).
  std::array<std::shared_ptr<const Input>, kStationInputs> inputs;
  // The station's Icecast input (spec §6): pulled every block while it is in the plan, whether or
  // not it is the playing source. Its identity is `input`; gain and delay change in place.
  struct Icecast {
    std::shared_ptr<IcecastInput> input;
    std::shared_ptr<DelayLine> delay;  // its own, 23 MB, kept while the same input stays
    double gain = 1.0;                 // linear
    double delay_s = 0;
    bool processing = false;           // ProcessingSources::icecast: wet bus, as Input::processing
  };
  std::shared_ptr<const Icecast> icecast;  // null: no Icecast input
  // Where the mix goes: the processing worker when there is one (it feeds the streams), else
  // straight to the streams (the 1.0 path, bit for bit). With a worker the station hands it two
  // buses (Station): the wet one (the inputs with `processing`, and the Icecast input when it has
  // it) and the dry one (the rest).
  std::shared_ptr<ProcessingWorker> processing;
  std::vector<std::shared_ptr<StreamWorker>> streams;
  // The station's AES67 output, null: none (the 1.1 path). Written here only without processing
  // (else by the worker, ProcessingWorker::set_aes67).
  std::shared_ptr<Aes67Output> aes67;
  uint32_t latency_frames = 0;  // the station reads every input this far behind "now"
  // A value other than the last plan's fades the station's output in over kRampFrames: the
  // engine's switch away from a processing worker that faded out (ProcessingWorker::fade_out).
  uint64_t fade_in = 0;
};

// The station thread: every 10 ms reads each input ring up to "now - latency", feeds the delay
// lines, mixes and hands the mix to every stream worker (or to the processing worker).
//
// With an Icecast input in the plan (Bounce Encoder 1.4) it also pulls that input every block,
// whichever source plays (the input stays drained and fresh for a failover), and the signal it
// hands on is a 5 ms crossfade of "the AES67 mix" and "the Icecast signal" that follows the source
// the engine set (set_source): two complementary ramps, so a switch makes no step and repeats and
// skips nothing. The Icecast signal has its own delay line, gain ramp and meter (before the gain,
// like an AES67 input). Its path runs 5 ms (kRampFrames) behind the pull, so that a signal that
// ends suddenly (a lost connection) is faded out from its last 5 ms instead of cut. A station
// without an Icecast input runs exactly as before.
class Station {
 public:
  static constexpr int64_t kTickNs = 10'000'000;
  static constexpr uint32_t kPassFrames = DelayLine::kHeadroomFrames;  // 0.5 s per write/read pass
  static constexpr uint64_t kMaxCatchUpFrames = kStationRate;          // a longer backlog is skipped

  // `source`: the source that plays from the first block on (no crossfade from the other).
  Station(const ClockSource& clock, std::shared_ptr<const StationPlan> plan,
          StationSource source = StationSource::Aes67);
  ~Station();  // stop()
  // Hands a new plan to the thread (taken at its next tick); objects the thread let go of
  // since the last call are released here, on the caller's thread.
  void publish(std::shared_ptr<const StationPlan> plan);
  // Releases, on the caller's thread, what the station thread let go of (e.g. an old input's
  // socket, still joined to its group) without waiting for the next publish().
  void collect();
  void stop();
  int64_t started_ns() const { return started_ns_; }
  // The peaks of the input with this delay line (its identity), if the station plays it now.
  std::optional<std::array<float, 2>> input_peak(const DelayLine* input) const;
  std::array<float, 2> mix_peak() const;
  // The meter wall's 50 ms windows (the highest sample of the last two windows; reading resets nothing).
  std::optional<std::array<float, 2>> input_meter(const DelayLine* input) const;
  std::array<float, 2> mix_meter() const;
  uint64_t skipped_frames() const { return skipped_.load(std::memory_order_relaxed); }

  // Any thread: the source that plays; the thread crossfades to it over kRampFrames at its next block.
  void set_source(StationSource source) { source_target_.store(int(source), std::memory_order_relaxed); }
  // Whether the Icecast input had a signal in the last block (pull() returned true).
  bool icecast_signal() const { return ice_signal_.load(std::memory_order_relaxed); }
  // The Icecast input's peaks, like input_peak()/input_meter() (before its gain); zero without one.
  std::array<float, 2> icecast_peak() const;
  std::array<float, 2> icecast_meter() const;
  // For the failover: the highest sample of every AES67 input (before its gain) and of the Icecast
  // signal since the last call (linear); clears them.
  struct SourcePeaks {
    float aes67 = 0, icecast = 0;
  };
  SourcePeaks take_source_peaks();

 private:
  struct Active {  // station thread only
    std::shared_ptr<const StationPlan::Input> input;
    double gain = -1;
    double delay_s = -1;
    bool leaving = false;
    bool wet = true;  // on the wet bus (the dry bus gets what is not)
  };
  void run();
  void take_plan();
  void place_joins();  // gives plan inputs not playing yet a free slot (fade in)
  void apply_settings(int slot, const StationPlan::Input& w, bool routed);
  void retire(std::shared_ptr<const void> p);
  void process(uint64_t from, size_t frames);
  void publish_meters();
  // The Icecast input and the source crossfade (station thread)
  struct IceActive {
    std::shared_ptr<const StationPlan::Icecast> plan;
    double gain = -1;
    double delay_s = -1;
    bool leaving = false;  // gone from the plan: fading out, then released
  };
  void take_icecast(const StationPlan& next);
  void place_icecast_join();
  void apply_icecast_settings(const StationPlan::Icecast& w);
  bool source_stage_idle() const;
  const float* pull_icecast(size_t frames);  // the signal for the crossfade, gain applied
  // `dry`: the dry bus block, null while it is silent. Returns the bus it ended up in (dry_mix_, or
  // null when it is still silent).
  float* mix_source(size_t frames, bool have_dry);
  void note_mix_peaks(const float* wet, const float* dry, size_t frames);

  const ClockSource& clock_;
  const int64_t started_ns_;

  std::mutex plan_m_;
  std::shared_ptr<const StationPlan> pending_;
  std::vector<std::shared_ptr<const void>> graveyard_;  // released by publish()/stop(), not here
  std::atomic<bool> has_pending_{false};

  // station thread only
  std::shared_ptr<const StationPlan> plan_;
  std::array<Active, kStationInputs> active_;
  // The AES67 inputs on two buses: mixer_ has the wet ones (all of them while the station feeds the
  // streams itself), dry_mixer_ the others. Each input's gain ramp in one mixer goes down while the
  // one in the other goes up (set_gain 0 / gain), so a change of bus is a pair of complementary
  // ramps over kRampFrames. dry_mixer_ runs only while some input is heard in it.
  StationMixer mixer_, dry_mixer_;
  std::array<std::vector<int32_t>, 2> pcm_;                 // kPassFrames per side
  std::array<std::vector<float>, kStationInputs> in_;      // kPassFrames stereo per input
  std::vector<float> mix_;                                  // kPassFrames stereo: the wet bus
  std::vector<float> dry_mix_;                              // kPassFrames stereo: the dry bus
  GainRamp out_{1.0};       // the output level (StationPlan::fade_in); 1 except while fading in
  uint64_t fade_in_ = 0;    // the plan value it last faded in for
  uint64_t pos_ = 0;  // next timeline sample to mix
  bool positioned_ = false;
  uint64_t step_generation_ = 0;
  uint64_t frames_since_peaks_ = 0;

  // Icecast input and source crossfade (station thread unless atomic)
  std::atomic<int> source_target_;  // StationSource, set by the engine
  IceActive ice_;
  GainRamp src_aes_{1.0}, src_ice_{0.0};  // the crossfade pair
  GainRamp ice_edge_{0.0};  // 1 while the Icecast input has a signal: the fade of its edges
  GainRamp ice_gain_{0.0};  // the input's gain (0 while leaving)
  GainRamp ice_wet_{1.0};   // the share of the Icecast signal on the wet bus (the rest goes to the dry bus)
  std::vector<float> ice_work_;  // kRampFrames + kPassFrames stereo: the held tail, then a pull
  std::array<float, size_t(kRampFrames) * 2> ice_tail_{};  // the last kRampFrames of the pull before
  std::array<float, 2> ice_acc_{};     // the 50 ms window's peaks (before gain)
  std::array<float, 2> mix_acc_{};     // the final mix's peaks, while the stage is not idle
  bool mix_acc_used_ = false;
  std::atomic<bool> ice_signal_{false};

  uint32_t meter_windows_ = 0;  // 50 ms windows folded into the status accumulators
  std::array<float, kStationInputs * 2> status_input_{};  // station thread only
  std::array<float, 2> status_mix_{};
  // the meter wall's windows: the highest sample of the last two 50 ms windows (every window reaches
  // a reader that is late by one); prev_* are the station thread's own copies of the older window
  std::array<std::atomic<float>, kStationInputs * 2> input_meter_{};
  std::array<std::atomic<float>, 2> mix_meter_{};
  std::array<float, kStationInputs * 2> prev_input_{};
  std::array<float, 2> prev_mix_{};
  std::array<std::atomic<float>, kStationInputs * 2> input_peak_{};  // the last ~100 ms (status)
  std::array<std::atomic<const DelayLine*>, kStationInputs> owner_{};  // whose peaks a slot holds
  std::array<std::atomic<float>, 2> mix_peak_{};
  std::array<float, 2> status_ice_{}, prev_ice_{};  // station thread only
  std::array<std::atomic<float>, 2> ice_meter_{}, ice_peak_{};
  std::atomic<float> obs_aes67_{0.0f}, obs_icecast_{0.0f};  // peaks since take_source_peaks()
  std::atomic<uint64_t> skipped_{0};
  std::atomic<bool> running_{true};
  std::thread thread_;
};

}  // namespace bam::encoder::detail
