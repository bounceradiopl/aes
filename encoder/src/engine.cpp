// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder engine: owns the network thread, the PTP slave, the stations and their stream
// workers, and rebuilds only what a new configuration changes (see engine.hpp).
#include "bam/encoder/engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "aes67_output.hpp"
#include "aes67_sap.hpp"
#include "aes67_sender.hpp"
#include "bam/auth.hpp"  // random_hex: the RTP SSRC of an AES67 output
#include "bam/config.hpp"  // ptime_us_to_frames
#include "bam/constants.hpp"  // kRtpPort
#include "bam/encoder/version.hpp"  // encoder_user_agent: the Icecast input's requests
#include "bam/gain.hpp"
#include "bam/log.hpp"
#include "bam/platform/time.hpp"
#include "bam/platform/udp.hpp"
#include "bam/sdp.hpp"
#include "engine_internal.hpp"
#include "source_selector.hpp"

namespace bam::encoder {

using detail::Aes67Output;
using detail::Aes67Sap;
using detail::Aes67Sender;
using detail::InputRx;
using detail::ProcessingEvent;
using detail::ProcessingSettings;
using detail::ProcessingWorker;
using detail::PtpClient;
using detail::RxThread;
using detail::Station;
using detail::StationPlan;
using detail::StreamWorker;

namespace {

constexpr int64_t kTaiOffsetNs = 37LL * 1'000'000'000;  // PTP timescale is TAI
constexpr uint32_t kDefaultLatencyFrames = 240;         // a station without inputs: 5 ms
constexpr int64_t kHousekeepingNs = 100'000'000;        // housekeeping thread period
// A removed input keeps receiving this long, so the station can fade it out on real audio.
constexpr int64_t kLingerNs = 500'000'000;
constexpr int64_t kInterfaceCheckNs = 2'000'000'000;  // the automatic interface, looked up again
constexpr int64_t kCardPresentCheckNs = 1'000'000'000;  // the AoIP card's address looked for in the interface list
// The AES67 output's delay D (mix position -> RTP timestamp, spec §3) = the station's receive
// latency + these two + the processing delay.
constexpr uint32_t kAes67TickFrames = 480;    // the station's 10 ms tick
constexpr uint32_t kAes67MarginFrames = 480;  // 10 ms
// The failover's AES67 "signal": a packet within this long (the spec's "no packets for 2 s" starts
// from the last packet; RxStream::has_signal's own second would add to it).
constexpr int64_t kFailoverPacketWindowNs = 250'000'000;

uint32_t random_ssrc() { return static_cast<uint32_t>(std::stoul(random_hex(4), nullptr, 16)); }

// "1 ms", "1,333 ms"
std::string ptime_text(uint32_t us) {
  std::string s = std::to_string(us / 1000);
  if (us % 1000) {
    char buf[8];
    std::snprintf(buf, sizeof buf, ",%03u", unsigned(us % 1000));
    s += buf;
  }
  return s + " ms";
}

// Stops the workers side by side: each IcecastClient::stop() may take a few hundred ms, a
// processing worker up to its Stereo Tool stop timeout (5 s) when Stereo Tool hangs.
template <typename Worker>
void stop_workers(std::vector<std::shared_ptr<Worker>> workers) {
  if (workers.empty()) return;
  if (workers.size() == 1) {
    workers[0]->stop();
    return;
  }
  std::vector<std::thread> threads;
  threads.reserve(workers.size());
  for (auto& w : workers) threads.emplace_back([w] { w->stop(); });
  for (auto& t : threads) t.join();
}

// ---- processing ----

constexpr int64_t kFadeOutWaitNs = 500'000'000;  // an old processing worker's 5 ms fade out, at most
constexpr int64_t kRouteRetryNs = 1'000'000'000;   // a fade out that did not finish: tried again after this
constexpr int64_t kRouteWarnEveryNs = 600'000'000'000LL;  // a fade out that keeps failing is logged this often at most
constexpr int64_t kRoutePollNs = 10'000'000;       // housekeeping looks this often while a fade out is under way
// Ruling S1: a Stereo Tool that fell behind is retried after these waits (the last one repeats),
// and the count starts again after kRetryResetNs of processing.
constexpr std::array<int64_t, 4> kRetryWaitsNs = {30'000'000'000LL, 120'000'000'000LL, 300'000'000'000LL, 600'000'000'000LL};
constexpr int64_t kRetryResetNs = 600'000'000'000LL;
std::mutex g_retry_m;
std::vector<int64_t> g_retry_waits_ns;  // tests (empty: kRetryWaitsNs)
int64_t g_retry_reset_ns = 0;           // tests (0: kRetryResetNs)
std::function<void()> g_built_hook;     // tests, under g_retry_m

int64_t retry_wait_ns(int retries) {
  std::lock_guard lock(g_retry_m);
  const auto& waits = g_retry_waits_ns;
  if (!waits.empty()) return waits[std::min<size_t>(size_t(retries), waits.size() - 1)];
  return kRetryWaitsNs[std::min<size_t>(size_t(retries), kRetryWaitsNs.size() - 1)];
}

int64_t retry_reset_ns() {
  std::lock_guard lock(g_retry_m);
  return g_retry_reset_ns > 0 ? g_retry_reset_ns : kRetryResetNs;
}

// "30 s", "2 min"
std::string wait_text(int64_t ns) {
  const int64_t s = (ns + 999'999'999) / 1'000'000'000;
  if (s >= 60 && s % 60 == 0) return std::to_string(s / 60) + " min";
  if (ns < 1'000'000'000) return std::to_string(ns / 1'000'000) + " ms";
  return std::to_string(s) + " s";
}

std::string ms_text(double ms) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.0f", ms);
  return buf;
}

// "Processing stacji „Radio X”: " (never the key: the reasons come without it)
std::string processing_who(const std::string& station_name) { return "Processing stacji „" + station_name + "”: "; }

void log_event(const std::string& who, const ProcessingEvent& e, uint32_t delay_frames) {
  using R = ProcessingReason;
  switch (e.state) {
    case ProcessingState::Running:
      log_info(who + "Stereo Tool przetwarza sygnał (opóźnienie " + ms_text(delay_frames * 1000.0 / kStationRate) + " ms)");
      break;
    case ProcessingState::Bypass:
      if (e.reason_code == R::Starting || e.reason_code == R::LicenceCheck || e.reason_code == R::RestartWaits ||
          e.reason_code == R::Saving)
        log_info(who + e.reason);
      else
        log_warning(who + e.reason);
      break;
    case ProcessingState::Error:
      if (e.reason_code == R::Crash)
        log_error(who + e.reason);
      else
        log_warning(who + "błąd: " + e.reason + " (sygnał bez processingu)");
      break;
    case ProcessingState::Off: break;  // the engine logs why it stopped
  }
}

}  // namespace

namespace detail::testing {
void set_processing_retry_ms(std::vector<int> waits_ms, int reset_ms) {
  std::lock_guard lock(g_retry_m);
  g_retry_waits_ns.clear();
  for (int ms : waits_ms) g_retry_waits_ns.push_back(int64_t(ms) * 1'000'000);
  g_retry_reset_ns = int64_t(reset_ms) * 1'000'000;
}
void set_processing_built_hook(std::function<void()> hook) {
  std::lock_guard lock(g_retry_m);
  g_built_hook = std::move(hook);
}
}  // namespace detail::testing

// One enabled input of a station. Its identity is its key (SDP | interface): the receiver and
// the delay line live as long as an input with that key stays in the station, at whatever
// position, through gain, delay and latency edits; another key is another input (the old one
// fades out, the new one fades in with an empty delay line).
struct InputEntry {
  std::string key;
  InputConfig cfg;
  std::shared_ptr<InputRx> rx;
  std::shared_ptr<DelayLine> delay;
  std::shared_ptr<const StationPlan::Input> plan_input;
};

// The playing source `source` has an input selected for the processing (1.6 spec, "Routing"): the
// Icecast input for Icecast, at least one enabled AES input with InputConfig::processing for AES67.
// Whether the worker EXISTS is processing_runs() (ruling 1.6-R7): a flagged input that is disabled
// keeps it up, unfed. ProcessingSources::aes67 is only what the config code derives from those
// flags for a 1.5 reader: never used here.
static bool source_processed(const StationConfig& sc, StationSource source) {
  if (source == StationSource::Icecast) return sc.processing.sources.icecast;
  return aes67_processing_routable(sc);  // config.hpp
}

// The Stereo Tool processing of a running station (none: worker null).
struct ProcessingRuntime {
  std::shared_ptr<ProcessingWorker> worker;
  // The station's mix goes through the worker (plan->processing). False while the playing source is
  // not one of the processing's sources: the worker stays up, unfed and faded out, and the station
  // feeds the streams and the AES67 output itself. Only the engine thread changes it (set_route).
  bool routed = false;
  int64_t route_retry_ns = 0;  // a route change that did not finish is tried again after this
  // A fade out of the worker was asked for by route_housekeeping(): the worker still has the signal
  // (routed) until faded_out(); the switch is given up at this time (0: none under way).
  int64_t leaving_until_ns = 0;
  detail::RepeatedWarning route_warning;  // "did not fade out": logged at most every kRouteWarnEveryNs
  std::string key;          // as built (a secret: compared, never logged)
  int web_port = 0;         // as built
  std::string preset;       // the configured name it runs with
  std::string preset_path;  // the file it was given last
  uint64_t events = 0;      // events_since() position (housekeeping logs them)
  // automatic retries after "too slow" (ruling S1)
  int retries = 0;
  int64_t retry_at_ns = 0;  // the next one (0: none due)
  bool retrying = false;    // the last retry's outcome is still to be logged
  int64_t running_since_ns = 0;
};

// The running part of one enabled station.
struct StationRuntime {
  StationConfig cfg;
  std::vector<std::shared_ptr<InputEntry>> inputs;  // per configured input; null when disabled
  std::map<std::string, std::shared_ptr<StreamWorker>> streams;  // by stream id
  std::unique_ptr<Station> station;
  ProcessingRuntime proc;
  uint64_t fade_in = 0;  // StationPlan::fade_in: counts the switches away from a processing worker
  uint32_t latency_frames = 0;  // the last plan's
  // The AES67 output (null: switched off), rebuilt only for another packet time.
  std::shared_ptr<Aes67Output> aes67;
  uint32_t aes67_ptime_us = 0;  // as built
  std::string aes67_address;    // as last given to the sender
  uint32_t aes67_ssrc = random_ssrc();  // one per station runtime: edits keep the RTP identity
  std::string aes67_conflict;  // another announcer of the address (housekeeping), else empty
  // The Icecast input (null: not enabled), rebuilt for another address, login or password; its own
  // delay line, kept with it. `ice_plan` is what the station plan carries (gain and delay in it).
  std::shared_ptr<IcecastInput> ice;
  std::shared_ptr<DelayLine> ice_delay;
  std::string ice_url, ice_user, ice_password;  // as built (the password is a secret: compared, never logged)
  std::string ice_local_ip;                     // the Icecast network card it was built with
  std::shared_ptr<const StationPlan::Icecast> ice_plan;
  // The failover (housekeeping, spec §6); the station thread crossfades to selector.playing().
  SourceSelector selector;
  std::string source_reason;  // of the last change of the playing source
};

struct EncoderEngine::Impl {
  EncoderEngineOptions opts;
  std::mutex lifecycle;  // serializes start() and stop()
  mutable std::mutex m;  // everything below; held by every public method and the housekeeper
  EncoderConfig config;
  bool running = false;
  std::string iface;
  int64_t started_ns = 0;
  ClockSource clock;
  std::unique_ptr<PtpClient> ptp;
  std::unique_ptr<RxThread> rx;
  std::map<std::string, std::unique_ptr<StationRuntime>> stations;  // enabled stations by id
  std::vector<std::pair<std::shared_ptr<InputRx>, int64_t>> lingering;  // removed inputs, since when
  // Receive sets the network thread may still use: released here (with the sockets and rings
  // only they still hold) once the engine has the only reference, never on the network thread.
  std::vector<std::shared_ptr<const detail::RxSet>> retired_rx_sets;
  int64_t iface_checked_ns = 0;  // the automatic interface was last looked up (housekeeping)
  // The AoIP card's address (iface) is looked for in the interface list about every second: when it
  // goes away and returns (a cable, a switch reboot, a driver reset) the sockets bound to it are
  // opened again (check_card). card_epoch goes into every input's key and, with rebuild_card_sockets,
  // makes the next apply() rebuild the inputs, PTP and SAP sockets whatever else is unchanged.
  int64_t card_checked_ns = 0;
  bool card_present = true;
  bool bind_card = true;  // aoip_bind_card of the configuration last applied
  int card_epoch = 0;
  bool rebuild_card_sockets = false;
  // AES67 outputs: one sender while any station has one
  std::unique_ptr<Aes67Sender> aes67_sender;
  std::unique_ptr<Aes67Sap> aes67_sap;  // while any output is announced
  int64_t aes67_iface_tried_ns = 0;  // the last retry of a failed multicast interface
  bool ptp_ever_locked = false;  // since start(): the outputs may send (spec §4)
  bool ptp_holdover = false;     // locked once, not now

  std::atomic<bool> route_pending{false};  // a worker's fade out is under way: housekeeping ticks faster
  std::mutex hk_m;
  std::condition_variable hk_cv;
  bool hk_stop = false;
  std::thread housekeeper;

  PresetStore store;

  // crash-loop guard (EncoderEngineOptions::crash_marker_path)
  std::set<std::string> held;      // stations whose processing waits for a restart by hand
  bool marker_processing = false;  // the marker says processing=1

  explicit Impl(EncoderEngineOptions o) : opts(o), store(o.stereotool_dir, o.protect_stereotool_dir) { set_free_run(); }

  void set_free_run() {
    MediaClock free_run;
    free_run.set_mapping(platform::monotonic_ns(), platform::realtime_ns() + kTaiOffsetNs + opts.free_run_offset_ns, 1.0);
    clock.set(free_run, false);
  }

  // The meter wall's layout (spec §5): computed from the configuration alone; the version grows
  // only when something a viewer sees changes (m held).
  uint64_t meter_version = 0;
  MeterLayout meter_cache;
  void update_meter_layout(const EncoderConfig& next);

  void apply(const EncoderConfig& next);
  void update_inputs(StationRuntime& rt, const StationConfig& sc);
  void update_icecast(StationRuntime& rt, const StationConfig& sc, const std::string& local_ip);
  // Icecast inputs the engine let go of: ~IcecastInput joins its thread (up to ~0.2 s), so the last
  // reference is dropped here, outside the engine lock (drain_ice), once the station let go of its plan.
  std::vector<std::shared_ptr<IcecastInput>> ice_retired;  // under m
  void retire_ice(std::shared_ptr<IcecastInput> ice) {
    if (ice) ice_retired.push_back(std::move(ice));
  }
  void drain_ice();  // m not held
  void source_housekeeping(StationRuntime& rt, int64_t now);
  std::atomic<bool> saving{false};  // a preset save is under way (one at a time in the service)

  struct ProcessingWanted {  // what next.stations[index] asks for
    bool want = false;
    std::string key, path;
    int port = 0;
  };
  ProcessingWanted processing_wanted(const EncoderConfig& next, size_t index) const;
  static bool replaces(const ProcessingRuntime& p, const ProcessingWanted& w);
  void fade_out_leaving_workers(const EncoderConfig& next);
  bool set_route(StationRuntime& rt, bool route);
  void route_housekeeping(StationRuntime& rt, int64_t now);
  void update_processing(StationRuntime& rt, const EncoderConfig& next, size_t index,
                         std::vector<std::shared_ptr<ProcessingWorker>>& finished);
  std::vector<std::shared_ptr<const std::atomic<bool>>> port_holders(int port, const StationRuntime& rt,
                                                                     const std::vector<std::shared_ptr<ProcessingWorker>>& finished) const;
  void processing_housekeeping(StationRuntime& rt, int64_t now);
  void publish(StationRuntime& rt);
  void update_aes67(StationRuntime& rt);
  void update_aes67_sender();
  void aes67_housekeeping();
  void update_aes67_sap();
  std::string build_aes67_sdp(const StationConfig& st) const;
  bool aes67_allowed() const { return ptp_ever_locked || !opts.aes67_require_ptp; }
  // The media clock is good: locked to a master, or this computer is the master (role auto or preferred).
  bool ptp_clock_ok() const {
    if (!ptp) return false;
    const PtpState st = ptp->status().state;
    return st == PtpState::Locked || st == PtpState::Master;
  }
  static uint32_t aes67_base(const StationRuntime& rt);  // the delay without the worker's own
  static uint32_t aes67_delay(const StationRuntime& rt);
  Aes67Status aes67_status(const StationConfig& sc, const StationRuntime* rt) const;
  void update_rx_set();
  void release_rx_sets();
  void check_interface(int64_t now);
  void check_card(int64_t now);
  void housekeeping_loop();
  void housekeeping();
  void shutdown();
  StationStatus station_status(const StationConfig& sc) const;
  void write_marker(bool processing);
  void hold_after_unclean_end(const EncoderConfig& cfg);
  void release_changed_holds(const EncoderConfig& next);
  void release_hold(const std::string& station_id, const std::string& why);
};

// ---- the crash-loop guard ----

namespace {

std::filesystem::path marker_fs_path(const std::string& utf8) {
  return std::filesystem::path(reinterpret_cast<const char8_t*>(utf8.c_str()));
}

}  // namespace

// "processing=0" / "processing=1" (processing has run in this run of the service), replacing the
// file whole (a half-written marker would read as no processing).
void EncoderEngine::Impl::write_marker(bool processing) {
  marker_processing = processing;
  if (opts.crash_marker_path.empty()) return;
  const auto path = marker_fs_path(opts.crash_marker_path);
  auto tmp = path;
  tmp += ".tmp";
  std::error_code ec;
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << (processing ? "processing=1\n" : "processing=0\n");
    if (!out.flush()) ec = std::make_error_code(std::errc::io_error);
  }
  if (!ec) std::filesystem::rename(tmp, path, ec);
  if (ec) log_warning("Bounce Encoder: nie można zapisać znacznika pracy usługi " + opts.crash_marker_path + ": " + ec.message());
}

// At start(): a marker left by a previous run that did not stop cleanly, with processing, holds
// every enabled station with processing; then this run's marker ("processing=0").
void EncoderEngine::Impl::hold_after_unclean_end(const EncoderConfig& cfg) {
  held.clear();
  if (opts.crash_marker_path.empty()) return;
  std::ifstream in(marker_fs_path(opts.crash_marker_path), std::ios::binary);
  if (in) {
    const std::string previous((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    if (previous.find("processing=1") != std::string::npos) {
      std::string names;
      for (const StationConfig& sc : cfg.stations) {
        if (!sc.enabled || !processing_runs(sc)) continue;
        held.insert(sc.id);
        names += (names.empty() ? "„" : ", „") + sc.name + "”";
      }
      log_warning("Bounce Encoder: poprzednie uruchomienie usługi nie zakończyło się poprawnie, a działał processing Stereo Tool" +
                  (names.empty() ? std::string(" (żadna stacja nie ma teraz processingu)")
                                 : " — processing stacji " + names +
                                       " wyłączony do ręcznego uruchomienia („Uruchom ponownie processing” albo zapis stacji w panelu); "
                                       "stacje nadają sygnał bez processingu"));
    } else {
      log_info("Bounce Encoder: poprzednie uruchomienie usługi nie zakończyło się poprawnie (processing Stereo Tool nie działał)");
    }
  }
  write_marker(false);
}

// apply_config(): a held station whose processing settings change (another preset, key or port,
// switched off) is held no more; with processing on it gets its worker in this apply.
void EncoderEngine::Impl::release_changed_holds(const EncoderConfig& next) {
  for (auto it = held.begin(); it != held.end();) {
    const std::string id = *it;
    size_t now = next.stations.size(), before = config.stations.size();
    for (size_t i = 0; i < next.stations.size(); ++i)
      if (next.stations[i].id == id) now = i;
    for (size_t i = 0; i < config.stations.size(); ++i)
      if (config.stations[i].id == id) before = i;
    bool keep = now < next.stations.size() && before < config.stations.size() && next.stations[now].enabled;
    if (keep) {
      const ProcessingWanted a = processing_wanted(next, now), b = processing_wanted(config, before);
      keep = a.want && a.want == b.want && a.key == b.key && a.port == b.port && a.path == b.path &&
             same_preset_name(next.stations[now].processing.preset, config.stations[before].processing.preset);
    }
    if (keep) {
      ++it;
      continue;
    }
    if (now < next.stations.size() && processing_runs(next.stations[now]) && next.stations[now].enabled)
      log_info(processing_who(next.stations[now].name) + "zmiana ustawień processingu: processing wraca po awarii przy poprzednim uruchomieniu");
    it = held.erase(it);
  }
}

// restart_processing() / release_processing_hold(): the held station gets its worker now.
void EncoderEngine::Impl::release_hold(const std::string& station_id, const std::string& why) {
  held.erase(station_id);
  auto it = stations.find(station_id);
  if (!running || it == stations.end()) return;
  for (size_t index = 0; index < config.stations.size(); ++index) {
    if (config.stations[index].id != station_id) continue;
    log_info(processing_who(config.stations[index].name) + why);
    std::vector<std::shared_ptr<ProcessingWorker>> finished;
    update_processing(*it->second, config, index, finished);
    publish(*it->second);
    stop_workers(std::move(finished));
    return;
  }
}

// The workers of the current runtime that `next` does not keep exactly as they are.
static bool keeps_worker(const EncoderConfig& next, const std::string& station_id, const StreamWorker& w) {
  for (const StationConfig& sc : next.stations) {
    if (sc.id != station_id) continue;
    if (!sc.enabled) return false;
    for (const StreamConfig& s : sc.streams)
      if (s.id == w.config().id) return s.enabled && detail::stream_key(s, sc.name, next.icecast_interface_ip) == w.key();
    return false;
  }
  return false;
}

void EncoderEngine::Impl::update_inputs(StationRuntime& rt, const StationConfig& sc) {
  const int64_t now = platform::monotonic_ns();
  std::vector<std::shared_ptr<InputEntry>> old = std::move(rt.inputs);
  rt.inputs.assign(sc.inputs.size(), nullptr);
  for (size_t i = 0; i < sc.inputs.size(); ++i) {
    const InputConfig& in = sc.inputs[i];
    if (!in.enabled) continue;
    const std::string key = detail::input_key(in, iface) + (card_epoch ? "#" + std::to_string(card_epoch) : std::string());
    // the same input by key: at the same position first, else wherever it was
    std::shared_ptr<InputEntry>* found = nullptr;
    if (i < old.size() && old[i] && old[i]->key == key) found = &old[i];
    for (size_t j = 0; j < old.size() && !found; ++j)
      if (old[j] && old[j]->key == key) found = &old[j];
    std::shared_ptr<InputEntry> e;
    if (found) {
      e = std::move(*found);
    } else {
      // a new input: socket, rings and its own 23 MB delay line, built here (not on the station thread)
      e = std::make_shared<InputEntry>();
      e->key = key;
      e->rx = detail::make_input_rx(in, iface);
      e->delay = detail::make_delay_line();
      if (!e->rx->error.empty())
        log_warning("Stacja \"" + sc.name + "\", wejście " + std::to_string(i + 1) + ": odbiór nieaktywny: " + e->rx->error);
    }
    if (found && e->cfg.latency_us != in.latency_us) {
      // in place: the socket, the ring and the delay history stay (the station reads all its
      // inputs at the largest latency, so the timeline it mixes stays continuous)
      e->rx->latency_frames = ptime_us_to_frames(in.latency_us);
      if (e->rx->stream) e->rx->stream->set_latency_frames(e->rx->latency_frames);
    }
    e->cfg = in;
    const double gain = db_to_gain(in.gain_db);
    const auto& pi = e->plan_input;
    if (!pi || pi->rx != e->rx || pi->gain != gain || pi->delay_s != in.delay_s || pi->processing != in.processing)
      e->plan_input =
          std::make_shared<const StationPlan::Input>(StationPlan::Input{e->rx, e->delay, gain, in.delay_s, in.processing});
    rt.inputs[i] = std::move(e);
  }
  // inputs no longer there: the station fades them out; they keep receiving meanwhile
  for (auto& e : old)
    if (e) lingering.emplace_back(e->rx, now);
}

static const char* source_label(StationSource s) { return s == StationSource::Icecast ? "Icecast" : "AES67"; }

// The station's Icecast input from sc.icecast_input (rt.cfg): built when switched on, rebuilt (with
// a new delay line) for another address, login, password or Icecast network card, dropped when switched off. Gain and
// delay only change the plan. The selector gets the source settings; a switch of the main source
// (or failover switched off) puts the main source on air at once, the station crossfades.
void EncoderEngine::Impl::update_icecast(StationRuntime& rt, const StationConfig& sc, const std::string& local_ip) {
  const IcecastInputConfig& ic = sc.icecast_input;
  if (!ic.enabled) {
    retire_ice(std::move(rt.ice));
    rt.ice_delay.reset();
    rt.ice_plan.reset();
    rt.ice_url.clear();
    rt.ice_user.clear();
    rt.ice_password.clear();
    rt.ice_local_ip.clear();
  } else {
    if (!rt.ice || rt.ice_url != ic.url || rt.ice_user != ic.user || rt.ice_password != ic.password || rt.ice_local_ip != local_ip) {
      retire_ice(std::move(rt.ice));  // the old one stops outside the lock, once the station let go of it
      rt.ice = std::make_shared<IcecastInput>(ic, encoder_user_agent(), local_ip);
      rt.ice_local_ip = local_ip;
      rt.ice_delay = detail::make_delay_line();
      rt.ice_url = ic.url;
      rt.ice_user = ic.user;
      rt.ice_password = ic.password;
      rt.ice_plan.reset();
    }
    const double gain = db_to_gain(ic.gain_db);
    const bool selected = sc.processing.sources.icecast;
    if (!rt.ice_plan || rt.ice_plan->gain != gain || rt.ice_plan->delay_s != ic.delay_s || rt.ice_plan->processing != selected)
      rt.ice_plan =
          std::make_shared<const StationPlan::Icecast>(StationPlan::Icecast{rt.ice, rt.ice_delay, gain, ic.delay_s, selected});
  }
  SourceConfig source = sc.source;
  if (!ic.enabled) {  // validate_config refuses these without the input; never play a source that is not there
    source.primary = StationSource::Aes67;
    source.failover = false;
  }
  const StationSource before = rt.selector.playing();
  rt.selector.set_config(source);
  if (rt.station && rt.selector.playing() != before) {
    rt.source_reason = "zmiana ustawień";
    log_info("Stacja \"" + sc.name + "\": źródło stacji zmienione na " + source_label(rt.selector.playing()) +
             " (przyczyna: " + rt.source_reason + ")");
  }
}

void EncoderEngine::Impl::drain_ice() {
  std::vector<std::shared_ptr<IcecastInput>> dead;
  {
    std::lock_guard lock(m);
    for (auto it = ice_retired.begin(); it != ice_retired.end();) {
      if (it->use_count() == 1) {  // the station let go of it: nobody else can take a reference
        dead.push_back(std::move(*it));
        it = ice_retired.erase(it);
      } else {
        ++it;
      }
    }
  }
  dead.clear();  // the inputs' threads are joined here, without the lock
}

// Every kHousekeepingNs for a station with an Icecast input: one observation per source for the
// selector (spec §6) and the station's new source, logged with its reason.
void EncoderEngine::Impl::source_housekeeping(StationRuntime& rt, int64_t now) {
  if (!rt.ice) return;
  const Station::SourcePeaks peaks = rt.station->take_source_peaks();
  SourceSelector::Observation aes67, icecast;
  for (const auto& e : rt.inputs)
    if (e && e->rx->stream && e->rx->stream->has_signal(now, kFailoverPacketWindowNs)) aes67.signal = true;
  aes67.peak_dbfs = detail::level_db(peaks.aes67);
  icecast.signal = rt.station->icecast_signal();
  icecast.peak_dbfs = detail::level_db(peaks.icecast);
  const StationSource before = rt.selector.playing();
  std::string reason;
  const StationSource after = rt.selector.update(aes67, icecast, double(now) / 1e9, &reason);
  if (after == before) return;
  rt.station->set_source(after);
  rt.source_reason = reason;
  const std::string text = "Stacja \"" + rt.cfg.name + "\": źródło stacji zmienione na " + source_label(after) +
                           " (przyczyna: " + reason + ")";
  if (rt.selector.on_backup())
    log_warning(text);
  else
    log_info(text);
}

// What processing the station gets from `next` (it is next.stations[index]): a worker is built
// when processing is switched on, kept through preset changes (the preset is loaded into it), and
// replaced when the key or the web port change. A worker that goes (switched off, replaced) fades
// its output out first; the station then fades its own output in (StationPlan::fade_in), so the
// jump back by the worker's delay is two 5 ms ramps, like a delay change. Its stop is left to the
// caller (`finished`), after the new plan is out.
// The station's streams that run (an inactive one is never fed).
static std::vector<std::shared_ptr<StreamWorker>> active_streams(const StationRuntime& rt) {
  std::vector<std::shared_ptr<StreamWorker>> streams;
  for (const StreamConfig& s : rt.cfg.streams) {
    auto it = rt.streams.find(s.id);
    if (it != rt.streams.end() && it->second->active()) streams.push_back(it->second);
  }
  return streams;
}

EncoderEngine::Impl::ProcessingWanted EncoderEngine::Impl::processing_wanted(const EncoderConfig& next, size_t index) const {
  const StationConfig& sc = next.stations[index];
  ProcessingWanted w;
  w.want = processing_runs(sc);
  if (w.want) {
    w.key = effective_stereotool_key(next, sc);
    // the station's own slot (ruling S3: never renumbered, so other stations' edits never move
    // it); validate_config keeps base … base + kMaxStations - 1 clear of the panel port. A
    // configuration that was not normalized has none yet: then no web interface (port 0), never
    // a port another station may get as its slot.
    const int slot = sc.processing.web_port_slot;
    w.port = slot >= 0 && slot < kMaxStations ? next.stereotool_web_port_base + slot : 0;
    // a preset not there (yet): Stereo Tool cannot load it, the station runs unprocessed and says so
    w.path = store.path_of(sc.processing.preset);
  }
  return w;
}

// The worker goes: processing switched off, or another key or web port (a new instance).
bool EncoderEngine::Impl::replaces(const ProcessingRuntime& p, const ProcessingWanted& w) {
  return p.worker && (!w.want || w.key != p.key || w.port != p.web_port);
}

void EncoderEngine::Impl::update_processing(StationRuntime& rt, const EncoderConfig& next, size_t index,
                                            std::vector<std::shared_ptr<ProcessingWorker>>& finished) {
  const StationConfig& sc = next.stations[index];
  ProcessingRuntime& p = rt.proc;
  const std::string who = processing_who(sc.name);
  const ProcessingWanted w = processing_wanted(next, index);
  const bool want = w.want;
  const std::string& key = w.key;
  const std::string& path = w.path;
  const int port = w.port;
  std::shared_ptr<const std::atomic<bool>> old_instance;  // a replaced worker's: the same home folder
  if (replaces(p, w)) {
    const bool was_routed = p.routed;
    // a worker the station sends nothing has faded out already (and never would: it emits when a block comes)
    if (was_routed) p.worker->fade_out();  // apply() asked for it already and waited for every station at once
    if (was_routed && rt.aes67) rt.aes67->expect_hole();
    if (was_routed && !p.worker->faded_out()) {
      // its output thread must be done before the station's new path hands anything to the streams
      log_warning(who + "wyjście processingu nie wyciszyło się w " + wait_text(kFadeOutWaitNs) + ", zatrzymane");
      p.worker->stop();
    }
    log_info(who + (want ? "nowa instancja Stereo Tool (zmiana klucza licencji albo portu interfejsu WWW)" : "wyłączony"));
    old_instance = p.worker->instance_gone();
    finished.push_back(std::move(p.worker));
    p = ProcessingRuntime{};
    if (was_routed) ++rt.fade_in;
  }
  if (!want) return;
  if (held.count(sc.id)) return;  // the crash-loop guard: no worker until a restart by hand (station_status says so)
  if (p.worker) p.worker->set_station_name(sc.name);  // a renamed station keeps its worker
  if (!p.worker) {
    if (!marker_processing) write_marker(true);  // before Stereo Tool is touched in this run
    ProcessingSettings s;
    s.license_key = key;
    s.preset_path = path;
    s.web_port = port;
    s.station_name = sc.name;
    s.streams = active_streams(rt);  // from its first block on, however long the rest takes
    if (port > 0) s.wait_for_gone = port_holders(port, rt, finished);
    // the station's home folder (station-<id>) is one instance's: the old one goes first, also
    // when there is no web port to wait for
    if (old_instance) s.wait_for_gone.push_back(old_instance);
    if (path.empty()) s.setup_error = "brak folderu presetów Stereo Tool";  // never Stereo Tool's defaults on air
    std::string err;
    s.home_dir = store.station_home(sc.id, &err);
    if (s.home_dir.empty() && !store.root().empty()) log_warning(who + err + " (Stereo Tool użyje swojego folderu)");
    p.worker = std::make_shared<ProcessingWorker>(s, sc.id);
    std::function<void()> hook;
    {
      std::lock_guard lock(g_retry_m);
      hook = g_built_hook;
    }
    if (hook) hook();
    p.key = key;
    p.web_port = port;
    p.preset = sc.processing.preset;
    p.preset_path = path;
    // a new worker is fed from its first block: seamless (its Stereo Tool is not ready yet, the
    // signal passes unprocessed and no delay); one for a source that is not processed waits unfed
    p.routed = source_processed(sc, rt.selector.playing());
    log_info(who + "włączony, preset „" + sc.processing.preset + "”, interfejs WWW Stereo Tool: http://127.0.0.1:" +
             std::to_string(port) + "/ (tylko na tym komputerze)");
  } else if (path != p.preset_path || !same_preset_name(p.preset, sc.processing.preset)) {
    p.worker->set_preset(path);
    p.preset = sc.processing.preset;
    p.preset_path = path;
    log_info(who + "nowy preset „" + sc.processing.preset + "”");
  }
  set_route(rt, source_processed(sc, rt.selector.playing()));
}

// The station's mix goes through the worker (true) or past it (false): the playing source entered
// or left the processing's sources. The worker stays up. Out of processing: the worker fades out
// over 5 ms and the station fades its own output in (the two ramps of a worker switched off);
// into processing: the worker takes the signal up again on its next block, unprocessed first and
// crossfading into processing (ProcessingWorker::resume), like a worker just built. This is the
// apply_config path, which waits (at most kFadeOutWaitNs) for the fade out; route_housekeeping()
// does the same in two ticks, without waiting. false: a fade out that did not finish (a Stereo
// Tool call that holds the output thread): the worker keeps the signal, housekeeping tries again.
// The caller publishes the plan.
bool EncoderEngine::Impl::set_route(StationRuntime& rt, bool route) {
  ProcessingRuntime& p = rt.proc;
  if (!p.worker) return true;
  if (p.routed == route) {
    if (route && p.leaving_until_ns != 0) {  // a fade out under way turns back
      p.route_warning.reset();
      p.worker->resume();
      p.leaving_until_ns = 0;
    }
    return true;
  }
  const std::string who = processing_who(rt.cfg.name);
  const std::string source = source_label(rt.selector.playing());
  if (route) {
    p.worker->resume();
    p.routed = true;
    p.route_warning.reset();
    log_info(who + "źródło " + source + " przetwarzane");
    return true;
  }
  p.worker->fade_out();
  if (rt.aes67) rt.aes67->expect_hole();
  const int64_t until = platform::monotonic_ns() + kFadeOutWaitNs;
  while (!p.worker->faded_out() && platform::monotonic_ns() < until) platform::sleep_ns(1'000'000);
  p.leaving_until_ns = 0;
  if (!p.worker->faded_out()) {
    p.worker->resume();  // keeps the signal: no fade out half done, no second writer
    p.route_retry_ns = platform::monotonic_ns() + kRouteRetryNs;
    if (p.route_warning.due(platform::monotonic_ns(), kRouteWarnEveryNs))
      log_warning(who + "wyjście processingu nie wyciszyło się w " + wait_text(kFadeOutWaitNs) + ", źródło " + source +
                  " zostaje w processingu do następnej próby (to ostrzeżenie wraca najwyżej co 10 minut)");
    return false;
  }
  p.routed = false;
  ++rt.fade_in;
  if (p.route_warning.recovered()) log_info(who + "wyjście processingu wyciszyło się");
  log_info(who + "źródło " + source + " bez processingu (Stereo Tool czeka)");
  return true;
}

// After a change of the playing source, in two ticks so that the housekeeping thread never sleeps
// under the engine lock: the first starts the worker's fade out (the station still sends it the
// signal, and housekeeping then ticks every kRoutePollNs), a later one switches the station's path
// once faded_out(), or turns the fade back and tries again after kRouteRetryNs when the worker did
// not fade out in kFadeOutWaitNs. Entering processing is one tick (the worker needs no waiting).
void EncoderEngine::Impl::route_housekeeping(StationRuntime& rt, int64_t now) {
  ProcessingRuntime& p = rt.proc;
  if (!p.worker) return;
  const bool route = source_processed(rt.cfg, rt.selector.playing());
  if (p.leaving_until_ns != 0) {
    if (route) {
      set_route(rt, true);  // back before it had faded out
    } else if (p.worker->faded_out()) {
      p.leaving_until_ns = 0;
      p.routed = false;
      ++rt.fade_in;
      if (p.route_warning.recovered()) log_info(processing_who(rt.cfg.name) + "wyjście processingu wyciszyło się");
      log_info(processing_who(rt.cfg.name) + "źródło " + source_label(rt.selector.playing()) +
               " bez processingu (Stereo Tool czeka)");
      publish(rt);
    } else if (now >= p.leaving_until_ns) {
      p.worker->resume();
      p.leaving_until_ns = 0;
      p.route_retry_ns = now + kRouteRetryNs;
      if (p.route_warning.due(now, kRouteWarnEveryNs))
        log_warning(processing_who(rt.cfg.name) + "wyjście processingu nie wyciszyło się w " + wait_text(kFadeOutWaitNs) +
                    ", źródło " + source_label(rt.selector.playing()) +
                    " zostaje w processingu do następnej próby (to ostrzeżenie wraca najwyżej co 10 minut)");
    }
    return;
  }
  if (p.routed == route) {
    p.route_warning.reset();  // the source went back to a processed one: the fault is moot
    return;
  }
  if (route) {
    set_route(rt, true);
    publish(rt);
  } else if (now >= p.route_retry_ns) {
    p.worker->fade_out();
    if (rt.aes67) rt.aes67->expect_hole();
    p.leaving_until_ns = now + kFadeOutWaitNs;
  }
}

// The old workers on web interface port `port` that a new worker of `rt` must let go first: the
// ones that go in this apply (`finished`, and the workers of stations not visited yet: removed,
// disabled, or replaced further on), stopped at its end. Ports are unique in a valid
// configuration, so no worker that stays holds `port`.
std::vector<std::shared_ptr<const std::atomic<bool>>> EncoderEngine::Impl::port_holders(
    int port, const StationRuntime& rt, const std::vector<std::shared_ptr<ProcessingWorker>>& finished) const {
  std::vector<std::shared_ptr<const std::atomic<bool>>> holders;
  for (const auto& w : finished)
    if (w->configured_web_port() == port) holders.push_back(w->instance_gone());
  for (const auto& [id, other] : stations)
    if (other.get() != &rt && other->proc.worker && other->proc.worker->configured_web_port() == port)
      holders.push_back(other->proc.worker->instance_gone());
  return holders;
}

// Every worker that goes in `next` starts its 5 ms fade out now, and they are waited for together
// (at most kFadeOutWaitNs in all, not per station).
void EncoderEngine::Impl::fade_out_leaving_workers(const EncoderConfig& next) {
  std::vector<ProcessingWorker*> leaving;
  for (size_t index = 0; index < next.stations.size(); ++index) {
    const StationConfig& sc = next.stations[index];
    auto it = stations.find(sc.id);
    if (!sc.enabled || it == stations.end() || !it->second->proc.routed ||
        !replaces(it->second->proc, processing_wanted(next, index)))
      continue;
    it->second->proc.worker->fade_out();
    if (it->second->aes67) it->second->aes67->expect_hole();  // the hole until publish() is no gap
    leaving.push_back(it->second->proc.worker.get());
  }
  const int64_t until = platform::monotonic_ns() + kFadeOutWaitNs;
  for (ProcessingWorker* w : leaving)
    while (!w->faded_out() && platform::monotonic_ns() < until) platform::sleep_ns(1'000'000);
}

void EncoderEngine::Impl::publish(StationRuntime& rt) {
  auto plan = std::make_shared<StationPlan>();
  uint32_t latency = 0;
  size_t n = 0;
  for (const auto& e : rt.inputs) {
    if (!e || n == plan->inputs.size()) continue;
    plan->inputs[n++] = e->plan_input;
    latency = std::max(latency, e->rx->latency_frames);
  }
  plan->icecast = rt.ice_plan;
  plan->latency_frames = latency ? latency : kDefaultLatencyFrames;
  rt.latency_frames = plan->latency_frames;
  std::vector<std::shared_ptr<StreamWorker>> streams = active_streams(rt);
  if (rt.proc.worker) rt.proc.worker->set_meter_wanted(rt.cfg.meter_output);  // measured only while on the meter wall
  if (rt.proc.routed) {
    // the worker feeds the streams and the AES67 output (taken at its next block, before the
    // station's first push); a worker that went has faded out before this (update_processing)
    rt.proc.worker->set_streams(std::move(streams));
    rt.proc.worker->set_aes67(rt.aes67, aes67_base(rt));
    plan->processing = rt.proc.worker;
  } else {
    if (rt.proc.worker) {  // up but not on the signal path: it holds no stream nor the AES67 output
      rt.proc.worker->set_streams({});
      rt.proc.worker->set_aes67(nullptr);
    }
    plan->streams = std::move(streams);
    plan->aes67 = rt.aes67;
  }
  plan->fade_in = rt.fade_in;
  if (rt.aes67) rt.aes67->set_delay(aes67_delay(rt));
  if (rt.station) {
    rt.station->publish(std::move(plan));
    rt.station->set_source(rt.selector.playing());
  } else {
    rt.station = std::make_unique<Station>(clock, std::move(plan), rt.selector.playing());
    log_info("Stacja \"" + rt.cfg.name + "\" uruchomiona");
  }
}

uint32_t EncoderEngine::Impl::aes67_base(const StationRuntime& rt) {
  // a station with processing gets one more block: the worker's output thread runs a block behind
  return rt.latency_frames + kAes67TickFrames + kAes67MarginFrames + (rt.proc.routed ? kAes67MarginFrames : 0);
}

uint32_t EncoderEngine::Impl::aes67_delay(const StationRuntime& rt) {
  return aes67_base(rt) + (rt.proc.routed ? rt.proc.worker->delay_frames() : 0);
}

// The station's AES67 output from rt.cfg: built when switched on, rebuilt for another packet time,
// dropped when switched off (publish() then hands the plan and the worker the new one, or none).
// A new address or name keeps it (the sender gets the address in update_aes67_sender()).
void EncoderEngine::Impl::update_aes67(StationRuntime& rt) {
  const Aes67OutputConfig& o = rt.cfg.aes67_output;
  const std::string who = "Stacja \"" + rt.cfg.name + "\": wyjście AES67 ";
  if (!o.enabled) {
    if (rt.aes67) log_info(who + "wyłączone");
    rt.aes67.reset();
    rt.aes67_ptime_us = 0;
    rt.aes67_address.clear();
    return;
  }
  const std::string address = aes67_address(rt.cfg);
  if (rt.aes67 && rt.aes67_ptime_us == o.ptime_us) {
    if (address != rt.aes67_address) log_info(who + "nadaje teraz na adres " + address);
    rt.aes67_address = address;
    return;
  }
  log_info(who + (rt.aes67 ? "nowy czas pakietu: " + ptime_text(o.ptime_us)
                           : "włączone: " + address + ":" + std::to_string(kRtpPort) + ", „" + aes67_name(rt.cfg) +
                                 "”, pakiet " + ptime_text(o.ptime_us)));
  rt.aes67 = std::make_shared<Aes67Output>(o.ptime_us, rt.aes67_ssrc);
  rt.aes67_ptime_us = o.ptime_us;
  rt.aes67_address = address;
}

// The sender gets every station's output; it runs only while there is one.
void EncoderEngine::Impl::update_aes67_sender() {
  Aes67Sender::Outputs outputs;
  for (const auto& [id, rt] : stations)
    if (rt->aes67) outputs.emplace_back(rt->aes67_address, rt->aes67);
  if (outputs.empty()) {
    aes67_sender.reset();
    return;
  }
  if (!aes67_sender) {
    aes67_sender = std::make_unique<Aes67Sender>(clock);
    aes67_sender->set_interface(iface);
    aes67_iface_tried_ns = platform::monotonic_ns();
    if (const std::string err = aes67_sender->error(); !err.empty()) log_warning("Wyjście AES67: " + err);
    if (!aes67_allowed())
      log_info(opts.enable_ptp ? "Wyjście AES67: czeka na zegar PTP (nie nadaje przed pierwszą synchronizacją)"
                               : "Wyjście AES67: PTP wyłączony — wyjście AES67 wymaga zegara PTP");
  }
  aes67_sender->set_allowed(aes67_allowed());
  aes67_sender->set_outputs(std::move(outputs));
}

// Every kHousekeepingNs: the outputs send from the first PTP lock on (or at once when the test
// option allows), and keep sending when the master is lost (holdover, logged).
void EncoderEngine::Impl::aes67_housekeeping() {
  const bool locked = ptp_clock_ok();
  if (locked && !ptp_ever_locked) {
    ptp_ever_locked = true;
    if (aes67_sender && opts.aes67_require_ptp)
      log_info(ptp->status().state == PtpState::Master ? "Wyjście AES67: ten komputer jest masterem PTP, wyjścia nadają"
                                                       : "Wyjście AES67: zegar PTP zsynchronizowany, wyjścia nadają");
  }
  if (aes67_sender) aes67_sender->set_allowed(aes67_allowed());
  // a card that was not up yet at start: tried again like the inputs
  if (aes67_sender && !aes67_sender->error().empty() && !iface.empty()) {
    const int64_t now = platform::monotonic_ns();
    if (now - aes67_iface_tried_ns >= detail::input_retry_ns()) {
      aes67_iface_tried_ns = now;
      aes67_sender->set_interface(iface);
      if (aes67_sender->error().empty()) log_info("Wyjście AES67: nadawanie przez kartę " + iface + " działa");
    }
  }
  update_aes67_sap();
  const bool holdover = ptp_ever_locked && !locked;
  if (holdover != ptp_holdover) {
    ptp_holdover = holdover;
    if (aes67_sender) {
      if (holdover)
        log_warning("Wyjście AES67: zegar podtrzymany (brak mastera PTP), wyjścia nadają dalej");
      else
        log_info("Wyjście AES67: zegar PTP znów podąża za masterem");
    }
  }
}

std::string EncoderEngine::Impl::build_aes67_sdp(const StationConfig& st) const {
  const Aes67OutputConfig& o = st.aes67_output;
  SdpStream s;
  s.session_name = aes67_name(st);
  s.origin_address = iface.empty() ? "0.0.0.0" : iface;
  s.multicast_address = aes67_address(st);
  s.ttl = kMulticastTtl;
  s.port = kRtpPort;
  s.payload_type = 98;
  s.encoding = Encoding::L24;
  s.sample_rate = 48000;
  s.channels = 2;
  s.frames_per_packet = ptime_us_to_frames(o.ptime_us);
  s.ptime_ms = s.frames_per_packet * 1000.0 / 48000;
  const PtpStatus ps = ptp ? ptp->status() : PtpStatus{};
  if (ps.has_master) {
    s.ptp_gmid = ps.grandmaster.to_string();
    s.ptp_domain = ps.domain;
  } else {
    s.ptp_domain = config.ptp_domain;
  }
  // "BEN\0" + slot; the version only changes with this output's own stream
  const uint16_t version =
      sap_hash(s.session_name + "|" + s.multicast_address + "|" + std::to_string(o.ptime_us) + "|" + s.ptp_gmid + "|" + s.origin_address);
  return generate_sdp(s, 0x42454E00u + static_cast<uint64_t>(st.processing.web_port_slot), version);
}

// Announced: the outputs that are switched on and allowed to send (not waiting for PTP, no
// socket error). The SAP thread exists only while there is one; also notes address conflicts.
void EncoderEngine::Impl::update_aes67_sap() {
  std::map<std::string, std::string> sdps;
  if (opts.enable_sap && aes67_sender && aes67_sender->error().empty() && aes67_allowed() && !iface.empty())
    for (const auto& [id, rt] : stations)
      if (rt->aes67) sdps[id] = build_aes67_sdp(rt->cfg);
  if (sdps.empty()) aes67_sap.reset();
  else {
    if (!aes67_sap) aes67_sap = std::make_unique<Aes67Sap>();
    aes67_sap->set_announcements(iface, std::move(sdps));
  }
  for (const auto& [id, rt] : stations) {
    const std::string c = aes67_sap && rt->aes67 ? aes67_sap->conflict(rt->aes67_address, iface) : std::string();
    if (c != rt->aes67_conflict && !c.empty())
      log_warning("Wyjście AES67 stacji „" + rt->cfg.name + "”: ten sam adres ogłasza " + c);
    rt->aes67_conflict = c;
  }
}

void EncoderEngine::Impl::update_rx_set() {
  auto set = std::make_shared<detail::RxSet>();
  for (const auto& [id, rt] : stations)
    for (const auto& e : rt->inputs)
      if (e) set->push_back(e->rx);
  for (const auto& [in, since] : lingering) set->push_back(in);
  if (rx) retired_rx_sets.push_back(rx->set_inputs(std::move(set)));
  release_rx_sets();
}

void EncoderEngine::Impl::release_rx_sets() {
  // use_count() == 1: the network thread no longer has it and cannot get it again (it only takes
  // the current set), so nothing can race this release
  std::erase_if(retired_rx_sets, [](const auto& set) { return !set || set.use_count() == 1; });
}

// The automatic interface (interface_ip ""), looked up again about every 2 s like BounceAES
// Master does: at boot the card may have no address yet (or an APIPA one) and the inputs and PTP
// would stay on the wrong one until the next save. A different card found re-applies the current
// configuration (PTP and inputs move to it; the streams keep running).
void EncoderEngine::Impl::check_interface(int64_t now) {
  if (!config.interface_ip.empty() || now - iface_checked_ns < kInterfaceCheckNs) return;
  iface_checked_ns = now;
  const std::string found = detail::default_interface_ip();
  if (found.empty() || found == iface) return;
  log_info("Bounce Encoder: zmiana karty sieciowej (automatycznie): " + (iface.empty() ? std::string("(brak)") : iface) + " -> " +
           found + "; wejścia i PTP przechodzą na nową kartę");
  const EncoderConfig current = config;
  apply(current);
}

// The AoIP card's address (the configured one, or the automatic one in use) is looked for in the
// interface list about every second. 1.7 binds the receive sockets to it (Windows), and a socket
// bound to an address that went away and returned may stay deaf: when it returns, the inputs, PTP
// and SAP sockets are opened again (the streams keep running). A card that is down at start is
// retried like the inputs already do (housekeeping); this is for the one that was up.
void EncoderEngine::Impl::check_card(int64_t now) {
  if (iface.empty()) {
    card_present = true;
    return;
  }
  if (now - card_checked_ns < kCardPresentCheckNs) return;
  card_checked_ns = now;
  const bool present = detail::address_present(iface);
  if (present == card_present) return;
  card_present = present;
  if (!present) {
    log_warning("Bounce Encoder: karta sieciowa " + iface + " zniknęła (kabel, przełącznik, sterownik?); strumienie działają dalej");
    return;
  }
  log_info("Bounce Encoder: karta sieciowa " + iface + " wróciła; wejścia, PTP i SAP otwierają gniazda od nowa");
  ++card_epoch;
  rebuild_card_sockets = true;
  const EncoderConfig current = config;
  apply(current);
}

void EncoderEngine::Impl::apply(const EncoderConfig& next) {
  const std::string next_iface = next.interface_ip.empty() ? detail::default_interface_ip() : next.interface_ip;
  if (next_iface.empty()) log_warning("Nie znaleziono aktywnej karty sieciowej IPv4");
  if (next_iface != iface) log_info("Bounce Encoder: karta sieciowa " + (next_iface.empty() ? std::string("(brak)") : next_iface));
  // aoip_bind_card (the 1.6 wildcard bind) changes how every card socket is opened: they are opened again
  if (next.aoip_bind_card != bind_card) {
    bind_card = next.aoip_bind_card;
    log_info(bind_card ? "Bounce Encoder: gniazda AoIP są wiązane z adresem karty sieciowej"
                       : "Bounce Encoder: gniazda AoIP są wiązane z adresem 0.0.0.0 (aoip_bind_card: false, jak w wersji 1.6)");
    ++card_epoch;
    rebuild_card_sockets = true;
  }
  if (next_iface != iface) card_present = true;  // looked for again from the next pass (check_card)
  detail::set_bind_card(bind_card);
  const bool rebuild = std::exchange(rebuild_card_sockets, false);
  if ((next_iface != iface || rebuild) && aes67_sender) {
    aes67_sender->set_interface(next_iface);
    aes67_iface_tried_ns = platform::monotonic_ns();
    if (const std::string err = aes67_sender->error(); !err.empty()) log_warning("Wyjście AES67: " + err);
  }
  iface = next_iface;
  if (rebuild) aes67_sap.reset();  // update_aes67_sap() opens its socket again
  if (opts.enable_ptp && (!ptp || rebuild || ptp->domain() != next.ptp_domain || ptp->iface() != iface)) {
    ptp.reset();
    ptp = std::make_unique<PtpClient>(clock, next.ptp_domain, iface, detail::ptp_local_from(next));
  } else if (ptp) {
    ptp->set_local(detail::ptp_local_from(next));  // role and priorities apply live (no-op when unchanged)
  }

  // Every stream that goes away or changes is stopped first, before any replacement connects:
  // Icecast refuses (403) a second source on a mountpoint whose old source is still connected.
  // Until its station takes the new plan, the mix still goes into the stopped worker's queue.
  {
    std::vector<std::shared_ptr<StreamWorker>> retired;
    for (auto& [id, rt] : stations) {
      for (auto it = rt->streams.begin(); it != rt->streams.end();) {
        if (keeps_worker(next, id, *it->second)) {
          ++it;
        } else {
          retired.push_back(it->second);
          it = rt->streams.erase(it);
        }
      }
    }
    stop_workers(std::move(retired));
  }

  fade_out_leaving_workers(next);
  std::map<std::string, std::unique_ptr<StationRuntime>> kept;
  std::vector<std::shared_ptr<ProcessingWorker>> finished;  // processing workers that go
  for (size_t index = 0; index < next.stations.size(); ++index) {
    const StationConfig& sc = next.stations[index];
    if (!sc.enabled) continue;
    std::unique_ptr<StationRuntime> rt;
    if (auto it = stations.find(sc.id); it != stations.end()) {
      rt = std::move(it->second);
      stations.erase(it);
    } else {
      rt = std::make_unique<StationRuntime>();
    }
    rt->cfg = sc;
    update_inputs(*rt, sc);
    update_icecast(*rt, sc, next.icecast_interface_ip);
    for (const StreamConfig& s : sc.streams) {
      if (!s.enabled) continue;
      if (auto it = rt->streams.find(s.id); it != rt->streams.end()) {
        if (it->second->gain_db() != s.gain_db) it->second->set_gain_db(s.gain_db);  // live, ramped
        continue;
      }
      auto w = std::make_shared<StreamWorker>(s, sc.name, next.icecast_interface_ip);
      if (w->active()) {
        log_info("Stacja \"" + sc.name + "\": strumień " + s.mount + " uruchomiony");
      } else {
        log_warning("Stacja \"" + sc.name + "\": strumień " + s.mount + " nieaktywny: " + w->status().encoder_error);
      }
      rt->streams[s.id] = std::move(w);
    }
    update_processing(*rt, next, index, finished);
    update_aes67(*rt);
    publish(*rt);
    kept[sc.id] = std::move(rt);
  }
  // stations removed or disabled (their streams were stopped above)
  for (auto& [id, rt] : stations) {
    rt->station->stop();
    rt->ice_plan.reset();
    retire_ice(std::move(rt->ice));
    if (rt->proc.worker) finished.push_back(std::move(rt->proc.worker));
    log_info("Stacja \"" + rt->cfg.name + "\" zatrzymana");
  }
  stations = std::move(kept);
  update_aes67_sender();
  update_rx_set();
  config = next;
  update_aes67_sap();
  // after the new plans: a station may still push into an old worker until its next tick (a copy
  // into a queue nobody reads); the worker itself goes once the station let go of the plan
  stop_workers(std::move(finished));
}

// Every kHousekeepingNs, off the audio threads: releases what the stations and the network
// thread let go of (old plans, faded-out inputs with their sockets and delay lines), lets removed
// inputs stop receiving once faded, retries inputs whose socket could not be opened or joined,
// and follows the automatic interface (check_interface).
void EncoderEngine::Impl::housekeeping_loop() {
  std::unique_lock hk(hk_m);
  while (!hk_stop) {
    hk_cv.wait_for(hk, std::chrono::nanoseconds(route_pending.load() ? kRoutePollNs : kHousekeepingNs));
    if (hk_stop) break;
    hk.unlock();
    {
      std::lock_guard lock(m);
      if (running) housekeeping();
    }
    drain_ice();
    hk.lock();
  }
}

void EncoderEngine::Impl::housekeeping() {
  const int64_t now = platform::monotonic_ns();
  bool rx_changed = false;
  const size_t before = lingering.size();
  std::erase_if(lingering, [&](const auto& l) { return now - l.second >= kLingerNs; });
  rx_changed = lingering.size() != before;

  for (auto& [id, rt] : stations) {
    bool replan = false;
    for (size_t i = 0; i < rt->inputs.size(); ++i) {
      auto& e = rt->inputs[i];
      if (!e || e->rx->stream || !e->rx->retryable || now - e->rx->attempted_ns < detail::input_retry_ns()) continue;
      auto fresh = detail::make_input_rx(e->cfg, iface);
      if (fresh->stream) log_info("Stacja \"" + rt->cfg.name + "\", wejście " + std::to_string(i + 1) + ": odbiór działa");
      e->rx = std::move(fresh);  // same input: keeps its delay line
      e->plan_input = std::make_shared<const StationPlan::Input>(
          StationPlan::Input{e->rx, e->delay, db_to_gain(e->cfg.gain_db), e->cfg.delay_s, e->cfg.processing});
      replan = true;
    }
    if (replan) {
      publish(*rt);
      rx_changed = true;
    }
    rt->station->collect();
    source_housekeeping(*rt, now);
    route_housekeeping(*rt, now);
    processing_housekeeping(*rt, now);
    // a station without a worker: D follows the input latency (the worker syncs its own D)
    if (rt->aes67 && !rt->proc.routed && rt->aes67->delay() != aes67_base(*rt)) rt->aes67->set_delay(aes67_base(*rt));
  }
  bool leaving = false;
  for (const auto& [id, rt] : stations) leaving |= rt->proc.leaving_until_ns != 0;
  route_pending.store(leaving);
  if (rx_changed) update_rx_set();
  release_rx_sets();
  aes67_housekeeping();
  check_interface(now);
  check_card(now);
}

// Logs the worker's state changes and runs the automatic retries of ruling S1: a Stereo Tool that
// fell behind ("too slow", also stuck in a call) is restarted after 30 s, then 2, 5 and 10
// minutes (and every 10 minutes after that); 10 minutes of processing start the count again. Every
// other bypass (licence, a failure, a crash) waits for a change or a manual restart.
void EncoderEngine::Impl::processing_housekeeping(StationRuntime& rt, int64_t now) {
  ProcessingRuntime& p = rt.proc;
  if (!p.worker) return;
  const std::string who = processing_who(rt.cfg.name);
  std::vector<ProcessingEvent> events;
  const uint64_t seq = p.worker->events_since(p.events, &events);
  const uint64_t first = events.empty() ? seq + 1 : events.front().seq;
  const bool gap = first > p.events + 1;
  if (gap) log_warning(who + "pominięto zmiany stanu processingu: " + std::to_string(first - p.events - 1));
  p.events = seq;
  auto schedule = [&] {
    const int64_t wait = retry_wait_ns(p.retries);
    p.retry_at_ns = now + wait;
    log_info(who + "automatyczna ponowna próba za " + wait_text(wait));
  };
  for (const ProcessingEvent& e : events) {
    log_event(who, e, p.worker->delay_frames());
    using R = ProcessingReason;
    if (e.state == ProcessingState::Running) {
      if (p.retrying) log_info(who + "ponowna próba udana: Stereo Tool znów przetwarza sygnał");
      p.retrying = false;
      p.retry_at_ns = 0;
      p.running_since_ns = now;
      continue;
    }
    p.running_since_ns = 0;
    if (e.reason_code == R::TooSlow) {
      if (p.retrying) log_warning(who + "ponowna próba nieudana: Stereo Tool znów nie nadąża");
      p.retrying = false;
      schedule();
    } else if (e.reason_code != R::Starting && e.reason_code != R::LicenceCheck && e.reason_code != R::RestartWaits &&
               e.reason_code != R::Saving) {  // these pass on their own
      if (p.retrying) log_warning(who + "ponowna próba nieudana: " + e.reason);
      p.retrying = false;
      p.retry_at_ns = 0;  // not retried automatically
    }
  }
  if (gap && !p.retrying && p.retry_at_ns == 0) {  // events lost: the state says what to do
    const ProcessingStatus st = p.worker->status();
    if (st.state == ProcessingState::Bypass && st.reason_code == ProcessingReason::TooSlow) schedule();
  }
  if (p.retries > 0 && p.running_since_ns != 0 && now - p.running_since_ns >= retry_reset_ns()) p.retries = 0;
  if (p.retry_at_ns != 0 && now >= p.retry_at_ns) {
    p.retry_at_ns = 0;
    p.retrying = true;
    ++p.retries;
    log_info(who + "automatyczna ponowna próba nr " + std::to_string(p.retries) + " (Stereo Tool nie nadążał)");
    p.worker->restart();
  }
}

void EncoderEngine::Impl::shutdown() {
  aes67_sap.reset();  // withdraws the announcements
  aes67_sender.reset();  // before the stations: nothing is sent from a station being torn down
  std::vector<std::shared_ptr<StreamWorker>> workers;
  std::vector<std::shared_ptr<ProcessingWorker>> processing;
  for (auto& [id, rt] : stations) {
    rt->station->stop();
    rt->ice_plan.reset();
    retire_ice(std::move(rt->ice));
    for (auto& [sid, w] : rt->streams) workers.push_back(w);
    if (rt->proc.worker) processing.push_back(rt->proc.worker);
  }
  if (opts.keep_stereotool_at_stop && !processing.empty()) {
    // ruling S7: the process ends next; deleting instance after instance would outlast the stop
    size_t instances = 0;  // workers in the bypass for want of a library or a preset hold none
    for (auto& w : processing) {
      w->keep_instance_at_stop();
      if (w->has_instance()) ++instances;
    }
    if (instances > 0)
      log_info("Processing: instancje Stereo Tool (" + std::to_string(instances) +
               ") nie są usuwane przy zatrzymaniu usługi; pamięć zwalnia zakończenie procesu");
  }
  // side by side: a Stereo Tool that hangs (e.g. in Delete after another instance crashed) holds
  // the stop for its timeout once, not once per station
  std::thread stop_processing([&] { stop_workers(std::move(processing)); });
  stop_workers(std::move(workers));
  stop_processing.join();
  stations.clear();
  lingering.clear();
  // the network thread lets go of its set first; the receivers are released after it ended
  if (rx) retired_rx_sets.push_back(rx->set_inputs(std::make_shared<detail::RxSet>()));
  rx.reset();
  retired_rx_sets.clear();
  ptp.reset();
}

EncoderEngine::EncoderEngine(EncoderEngineOptions opts) : impl_(std::make_unique<Impl>(opts)) {}

EncoderEngine::~EncoderEngine() { stop(); }

namespace {

// The meters the configuration selects: enabled stations with at least one, the inputs in
// configuration order, the Icecast input and then the output (pure: no runtime state).
MeterLayout compute_meter_layout(const EncoderConfig& config) {
  MeterLayout layout;
  layout.reference_dbfs = config.meter_reference_dbfs;
  for (size_t si = 0; si < config.stations.size(); ++si) {
    const StationConfig& sc = config.stations[si];
    if (!sc.enabled) continue;
    MeterGroup g;
    g.station = sc.name;
    for (size_t i = 0; i < sc.inputs.size(); ++i) {
      const InputConfig& in = sc.inputs[i];
      if (!in.meter) continue;
      g.meters.push_back({"s" + std::to_string(si) + "i" + std::to_string(i),
                          in.name.empty() ? "Wejście " + std::to_string(i + 1) : in.name, false});
    }
    if (sc.icecast_input.meter) g.meters.push_back({"s" + std::to_string(si) + "c", "Icecast", false});
    if (sc.meter_output) g.meters.push_back({"s" + std::to_string(si) + "o", "wyjście", true});
    if (!g.meters.empty()) layout.groups.push_back(std::move(g));
  }
  return layout;
}

bool same_layout(const MeterLayout& a, const MeterLayout& b) {  // everything but the version
  if (a.reference_dbfs != b.reference_dbfs || a.groups.size() != b.groups.size()) return false;
  for (size_t g = 0; g < a.groups.size(); ++g) {
    const MeterGroup& x = a.groups[g];
    const MeterGroup& y = b.groups[g];
    if (x.station != y.station || x.meters.size() != y.meters.size()) return false;
    for (size_t k = 0; k < x.meters.size(); ++k)
      if (x.meters[k].key != y.meters[k].key || x.meters[k].label != y.meters[k].label ||
          x.meters[k].output != y.meters[k].output)
        return false;
  }
  return true;
}

}  // namespace

void EncoderEngine::Impl::update_meter_layout(const EncoderConfig& next) {
  MeterLayout layout = compute_meter_layout(next);
  if (meter_version != 0 && same_layout(layout, meter_cache)) return;
  layout.version = ++meter_version;
  meter_cache = std::move(layout);
}

bool EncoderEngine::start(const EncoderConfig& config, std::string* error) {
  auto& m = *impl_;
  std::lock_guard life(m.lifecycle);
  std::lock_guard lock(m.m);
  if (m.running) {
    if (error) *error = "silnik enkodera już działa";
    return false;
  }
  platform::net_init();
  m.set_free_run();  // until PTP takes over
  m.started_ns = platform::monotonic_ns();
  if (!m.opts.stereotool_dir.empty()) {
    std::string dir_error;
    if (!m.store.prepare(&dir_error)) log_warning("Stereo Tool: " + dir_error);
  }
  m.iface.clear();
  m.iface_checked_ns = m.started_ns;
  m.ptp_ever_locked = false;
  m.ptp_holdover = false;
  m.rx = std::make_unique<RxThread>(m.clock);
  m.running = true;
  m.hold_after_unclean_end(config);
  m.apply(config);
  m.update_meter_layout(config);
  {
    std::lock_guard hk(m.hk_m);
    m.hk_stop = false;
  }
  m.housekeeper = std::thread([&m] { m.housekeeping_loop(); });
  log_info("Bounce Encoder: silnik uruchomiony, stacji: " + std::to_string(m.stations.size()));
  return true;
}

void EncoderEngine::stop() {
  auto& m = *impl_;
  std::lock_guard life(m.lifecycle);
  {
    std::lock_guard hk(m.hk_m);
    m.hk_stop = true;
  }
  m.hk_cv.notify_all();
  if (m.housekeeper.joinable()) m.housekeeper.join();  // before taking m: it takes m itself
  struct DrainAtExit {  // after the lock below is released
    EncoderEngine::Impl& impl;
    ~DrainAtExit() { impl.drain_ice(); }
  } drain{m};
  std::lock_guard lock(m.m);
  if (!m.running) return;
  m.running = false;
  // a stop that was asked for: the next start needs no guard. Removed before the slow part, so a
  // stop cut short (Windows ending the service at a reboot) does not hold processing next time
  if (!m.opts.crash_marker_path.empty()) {
    std::error_code ec;
    std::filesystem::remove(marker_fs_path(m.opts.crash_marker_path), ec);
    if (ec) log_warning("Bounce Encoder: nie można usunąć znacznika pracy usługi " + m.opts.crash_marker_path + ": " + ec.message());
  }
  m.shutdown();
  m.held.clear();
  log_info("Bounce Encoder: silnik zatrzymany");
}

void EncoderEngine::apply_config(const EncoderConfig& config) {
  auto& m = *impl_;
  struct DrainAtExit {  // after the lock below is released
    EncoderEngine::Impl& impl;
    ~DrainAtExit() { impl.drain_ice(); }
  } drain{m};
  std::lock_guard lock(m.m);
  std::vector<std::string> deleted;  // stations no longer configured at all (not just disabled)
  for (const StationConfig& o : m.config.stations)
    if (std::none_of(config.stations.begin(), config.stations.end(), [&](const StationConfig& s) { return s.id == o.id; }))
      deleted.push_back(o.id);
  if (!m.running) {
    m.config = config;
  } else {
    m.release_changed_holds(config);
    m.apply(config);  // stops the processing workers that go before it returns
  }
  m.update_meter_layout(config);
  // a deleted station's Stereo Tool home folder goes with it (ruling S4: no id is given again, so
  // nothing would ever use it)
  for (const std::string& id : deleted) {
    std::string err;
    if (!m.store.remove_station_home(id, &err)) log_warning("Stereo Tool: " + err);
  }
}

std::optional<std::string> EncoderEngine::aes67_sdp(const std::string& station_id, std::string* error) const {
  std::lock_guard lock(impl_->m);
  auto it = impl_->stations.find(station_id);
  if (it == impl_->stations.end() || !it->second->aes67) {
    if (error) *error = "wyjście AES67 stacji jest wyłączone";
    return std::nullopt;
  }
  return impl_->build_aes67_sdp(it->second->cfg);
}

EncoderConfig EncoderEngine::config() const {
  std::lock_guard lock(impl_->m);
  return impl_->config;
}

MediaClock EncoderEngine::media_clock() const { return impl_->clock.get(); }

StationStatus EncoderEngine::Impl::station_status(const StationConfig& sc) const {
  StationStatus st;
  st.id = sc.id;
  st.name = sc.name;
  st.enabled = sc.enabled;
  const StationRuntime* rt = nullptr;
  if (auto it = stations.find(sc.id); running && it != stations.end()) rt = it->second.get();
  st.running = rt != nullptr;
  if (rt) {
    st.started_ns = rt->station->started_ns();
    const auto mix = rt->station->mix_peak();
    for (int s = 0; s < 2; ++s) st.peak_db[s] = detail::level_db(mix[s]);
    st.skipped_frames = rt->station->skipped_frames();
  }
  const int64_t now = platform::monotonic_ns();
  for (size_t i = 0; i < sc.inputs.size(); ++i) {
    const InputConfig& in = sc.inputs[i];
    InputStatus is;
    is.index = int(i);
    is.enabled = in.enabled;
    is.name = in.name;
    is.latency_us = in.latency_us;
    is.gain_db = in.gain_db;
    is.delay_s = in.delay_s;
    const InputEntry* e = rt && i < rt->inputs.size() ? rt->inputs[i].get() : nullptr;
    if (e) {
      const InputRx& rx = *e->rx;
      if (is.name.empty()) is.name = rx.name;
      if (!rx.group.empty()) is.address = rx.group + ":" + std::to_string(rx.port);
      is.error = rx.error;
      is.receiver_id = rx.id;
      if (rx.stream) {
        is.rx = rx.stream->stats();
        is.signal = rx.stream->has_signal(now);
      }
      if (const auto peak = rt->station->input_peak(e->delay.get()))
        for (int s = 0; s < 2; ++s) is.peak_db[s] = detail::level_db((*peak)[s]);
    } else if (auto parsed = parse_sdp(in.sdp); parsed.stream) {
      if (is.name.empty()) is.name = parsed.stream->session_name;
      is.address = parsed.stream->multicast_address + ":" + std::to_string(parsed.stream->port);
    }
    st.inputs.push_back(std::move(is));
  }
  for (const StreamConfig& s : sc.streams) {
    if (rt) {
      if (auto it = rt->streams.find(s.id); it != rt->streams.end()) {
        st.streams.push_back(it->second->status());
        continue;
      }
    }
    StreamStatus ss;  // not running (disabled stream or station)
    ss.id = s.id;
    ss.enabled = s.enabled;
    ss.codec = s.codec;
    ss.bitrate_kbps = s.bitrate_kbps;
    ss.sample_rate = s.sample_rate;
    ss.host = s.host;
    ss.port = s.port;
    ss.mount = s.mount;
    ss.codec_available = codec_available(s.codec);
    ss.codec_library = codec_library_path(s.codec);
    st.streams.push_back(std::move(ss));
  }
  if (rt && !rt->proc.worker && processing_runs(sc) && held.count(sc.id)) {
    st.processing.state = ProcessingState::Error;  // the crash-loop guard: the streams get the unprocessed mix
    st.processing.reason_code = ProcessingReason::PreviousCrash;
    st.processing.reason = detail::kPreviousCrashReason;
  }
  if (rt && rt->proc.worker) {
    const ProcessingRuntime& p = rt->proc;
    st.processing = p.worker->status();
    st.processing.retries = p.retries;
    if (p.retry_at_ns != 0) st.processing.retry_in_s = std::max<int64_t>(0, (p.retry_at_ns - now + 999'999'999) / 1'000'000'000);
  }
  // configured, but nothing of the station's signal goes through Stereo Tool now (no source
  // selected, or the playing one is not): says so, unless Stereo Tool has an error to show
  if (rt && sc.processing.enabled && st.processing.state != ProcessingState::Error &&
      (!processing_runs(sc) || (rt->proc.worker && !rt->proc.routed))) {
    const bool none = !processing_runs(sc);
    st.processing.state = ProcessingState::Bypass;
    st.processing.reason_code = none ? ProcessingReason::NoSource : ProcessingReason::SourceBypassed;
    st.processing.reason = none ? detail::kNoSourceReason : detail::kSourceBypassedReason;
    st.processing.cpu_pct = 0;
    st.processing.latency_ms = 0;
  }
  st.processing.enabled = sc.processing.enabled;
  st.processing.preset = sc.processing.preset;
  // what goes through Stereo Tool when the playing source allows it: the selected AES inputs that run
  // (as the status names them), in order, then the Icecast input
  st.processing.processed_inputs.clear();
  if (sc.processing.enabled) {
    for (size_t i = 0; i < sc.inputs.size(); ++i)
      if (sc.inputs[i].enabled && sc.inputs[i].processing)
        st.processing.processed_inputs.push_back(st.inputs[i].name.empty() ? "AES " + std::to_string(i + 1) : st.inputs[i].name);
    if (sc.processing.sources.icecast && sc.icecast_input.enabled) st.processing.processed_inputs.push_back("Icecast");
  }
  st.aes67 = aes67_status(sc, rt);
  st.source_playing = sc.source.primary;
  if (rt) {
    st.source_playing = rt->selector.playing();
    st.on_backup = rt->selector.on_backup();
    st.source_reason = rt->source_reason;
    if (rt->ice) {
      st.icecast_input = rt->ice->status();
      const auto peak = rt->station->icecast_peak();
      for (int s = 0; s < 2; ++s) st.icecast_peak_db[s] = detail::level_db(peak[s]);
    }
  }
  return st;
}

Aes67Status EncoderEngine::Impl::aes67_status(const StationConfig& sc, const StationRuntime* rt) const {
  Aes67Status a;
  a.address = aes67_address(sc);
  a.name = aes67_name(sc);
  a.ptime_us = sc.aes67_output.ptime_us;
  if (!rt || !rt->aes67) return a;  // Off
  a.conflict = rt->aes67_conflict;
  const detail::Aes67Stats stats = rt->aes67->stats();
  a.packets = stats.packets;
  a.gaps = stats.gaps;
  a.send_errors = stats.send_errors;
  double input_delay_s = 0;
  for (const InputConfig& in : sc.inputs)
    if (in.enabled) input_delay_s = std::max(input_delay_s, in.delay_s);
  a.output_latency_ms = rt->aes67->delay() * 1000.0 / kStationRate + input_delay_s * 1000.0;
  const std::string err = aes67_sender ? aes67_sender->error() : std::string();
  if (!err.empty()) {
    a.state = Aes67State::Error;
    a.reason = err;
  } else if (!aes67_allowed()) {
    a.state = Aes67State::WaitingForPtp;
    a.reason = opts.enable_ptp ? "czeka na zegar PTP" : "PTP wyłączony — wyjście AES67 wymaga zegara PTP";
  } else if (ptp_ever_locked && !ptp_clock_ok()) {
    a.state = Aes67State::Holdover;
    a.reason = "zegar podtrzymany (brak mastera PTP)";
  } else {
    a.state = Aes67State::Sending;
  }
  return a;
}

MeterLayout EncoderEngine::meter_layout() const {
  std::lock_guard lock(impl_->m);
  return impl_->meter_cache;
}

MeterLevels EncoderEngine::meter_levels() const {
  const Impl& m = *impl_;
  std::lock_guard lock(m.m);
  MeterLevels out;
  out.version = m.meter_cache.version;
  const int64_t now = platform::monotonic_ns();
  for (const MeterGroup& g : m.meter_cache.groups) {
    for (const MeterInfo& info : g.meters) {
      MeterLevel lv;
      lv.key = info.key;
      // key "s<station>i<input>", "s<station>c" or "s<station>o": indexes in the configuration
      char* kind_at = nullptr;
      const size_t si = std::strtoul(info.key.c_str() + 1, &kind_at, 10);
      const char kind = *kind_at;
      const StationRuntime* rt = nullptr;
      if (m.running && si < m.config.stations.size())
        if (auto it = m.stations.find(m.config.stations[si].id); it != m.stations.end()) rt = it->second.get();
      std::optional<std::array<float, 2>> peak;
      if (rt && kind == 'o') {
        lv.signal = true;
        // the worker's output while it delivers; otherwise (no worker, or one fading out or not
        // delivering) the mix is what the streams get
        if (rt->proc.routed) peak = rt->proc.worker->output_meter();
        if (!peak) peak = rt->station->mix_meter();
      } else if (rt && kind == 'c') {
        if (rt->ice) {  // a disabled Icecast input stays on the wall and reads no signal
          lv.signal = rt->station->icecast_signal();
          peak = rt->station->icecast_meter();
        }
      } else if (rt) {
        const size_t i = std::strtoul(kind_at + 1, nullptr, 10);
        const InputEntry* e = i < rt->inputs.size() ? rt->inputs[i].get() : nullptr;
        if (e) {
          lv.signal = e->rx->stream && e->rx->stream->has_signal(now);
          peak = rt->station->input_meter(e->delay.get());
        }
      }
      if (peak)
        for (int s = 0; s < 2; ++s) lv.peak_db[s] = detail::level_db((*peak)[s]);
      out.levels.push_back(std::move(lv));
    }
  }
  return out;
}

EncoderStatus EncoderEngine::status() const {
  const auto& m = *impl_;
  std::lock_guard lock(m.m);
  EncoderStatus s;
  s.running = m.running;
  s.interface_ip = m.iface;
  s.ptp_enabled = m.opts.enable_ptp;
  s.ptp.domain = static_cast<uint8_t>(m.config.ptp_domain);
  if (m.ptp) {
    s.ptp = m.ptp->status();
    s.ptp_error = m.ptp->error();
  }
  s.ptp_role = m.config.ptp_role;
  s.ptp_priority1 = m.config.ptp_priority1;
  s.ptp_priority2 = m.config.ptp_priority2;
  s.ptp_master_self = m.ptp && s.ptp.state == PtpState::Master;
  // this computer's own clock is the network clock while it is the master: not free-running
  s.ptp_free_run = !m.ptp || (s.ptp.state != PtpState::Locked && s.ptp.state != PtpState::Master);
  if (m.running) s.uptime_s = (platform::monotonic_ns() - m.started_ns) / 1'000'000'000;
  for (const StationConfig& sc : m.config.stations) s.stations.push_back(m.station_status(sc));
  s.stereotool = stereotool_peek();  // never loads the library for the status
  return s;
}

std::vector<PresetInfo> EncoderEngine::list_presets() const { return impl_->store.list(); }

PresetResult EncoderEngine::put_preset(std::string_view name, std::string_view data) {
  auto& m = *impl_;
  PresetResult r = m.store.put(name, data);
  if (!r.ok()) return r;
  log_info("Stereo Tool: wgrano preset „" + std::string(name) + "”");
  // a station that could not start for want of it starts now (one that runs keeps its settings)
  std::lock_guard lock(m.m);
  for (auto& [id, rt] : m.stations) {
    ProcessingRuntime& p = rt->proc;
    if (!p.worker || !same_preset_name(p.preset, name)) continue;
    const ProcessingStatus st = p.worker->status();
    if (st.state != ProcessingState::Error || st.reason_code != ProcessingReason::Setup) continue;
    p.preset_path = m.store.path_of(name);
    log_info(processing_who(rt->cfg.name) + "preset „" + std::string(name) + "” jest już dostępny: ponowne uruchomienie");
    p.worker->set_preset(p.preset_path);
  }
  return r;
}

PresetResult EncoderEngine::get_preset(std::string_view name, std::string* data) const { return impl_->store.get(name, data); }

PresetResult EncoderEngine::remove_preset(std::string_view name) {
  auto& m = *impl_;
  std::lock_guard lock(m.m);  // no configuration change in between
  std::string users;
  for (const StationConfig& sc : m.config.stations)
    if (same_preset_name(sc.processing.preset, name)) users += (users.empty() ? "„" : ", „") + sc.name + "”";
  if (!users.empty()) return {PresetError::InUse, "preset jest używany przez stację " + users};
  PresetResult r = m.store.remove(name);
  if (r.ok()) log_info("Stereo Tool: usunięto preset „" + std::string(name) + "”");
  return r;
}

PresetResult EncoderEngine::save_processing_preset(const std::string& station_id, std::string_view name) {
  auto& m = *impl_;
  std::shared_ptr<ProcessingWorker> worker;
  std::string temp, who;
  {
    std::lock_guard lock(m.m);
    auto it = m.stations.find(station_id);
    if (!m.running || it == m.stations.end() || !it->second->proc.worker)
      return {PresetError::NotRunning, "ta stacja nie ma działającego processingu"};
    if (PresetResult r = m.store.reserve(name, &temp); !r.ok()) return r;
    worker = it->second->proc.worker;
    who = processing_who(it->second->cfg.name);
  }
  // one save at a time in the whole service: a save holds its HTTP thread up to the 10 s bound,
  // so saves of many stations at once could take every thread of the panel
  if (m.saving.exchange(true)) {
    m.store.abandon(temp);
    return {PresetError::Busy, "inny zapis presetu już trwa — spróbuj ponownie za chwilę"};
  }
  struct Saving {
    std::atomic<bool>& flag;
    ~Saving() { flag.store(false); }
  } saving{m.saving};
  // the engine is not held while Stereo Tool saves (on its own thread, between two blocks)
  std::string err;
  bool busy = false;
  if (!worker->save_preset(temp, detail::save_preset_timeout_ms(), &err, &busy)) {
    m.store.abandon(temp);  // one written after a timeout goes at the next start
    log_warning(who + "nie zapisano presetu „" + std::string(name) + "”: " + err);
    return {busy ? PresetError::Busy : PresetError::Failed, err};
  }
  PresetResult r = m.store.commit(name, temp);
  if (r.ok())
    log_info(who + "ustawienia zapisane jako preset „" + std::string(name) + "”");
  else
    log_warning(who + "nie zapisano presetu „" + std::string(name) + "”: " + r.message);
  return r;
}

bool EncoderEngine::restart_processing(const std::string& station_id, std::string* error) {
  auto& m = *impl_;
  std::lock_guard lock(m.m);
  auto it = m.stations.find(station_id);
  if (m.running && it != m.stations.end() && m.held.count(station_id)) {
    m.release_hold(station_id, "ponowne uruchomienie (ręczne)");
    return true;
  }
  if (!m.running || it == m.stations.end() || !it->second->proc.worker) {
    if (error) *error = "ta stacja nie ma działającego processingu";
    return false;
  }
  ProcessingRuntime& p = it->second->proc;
  p.retries = 0;  // a manual restart starts the automatic ones from the beginning
  p.retry_at_ns = 0;
  p.retrying = false;
  log_info(processing_who(it->second->cfg.name) + "ponowne uruchomienie (ręczne)");
  p.worker->restart();
  return true;
}

bool EncoderEngine::release_processing_hold(const std::string& station_id) {
  auto& m = *impl_;
  std::lock_guard lock(m.m);
  if (!m.held.count(station_id)) return false;
  m.release_hold(station_id, "zapis stacji: processing wraca po awarii przy poprzednim uruchomieniu");
  return true;
}

std::optional<std::string> EncoderEngine::processing_web_password(const std::string& station_id, int* web_port,
                                                                 std::string* error) const {
  const auto& m = *impl_;
  std::lock_guard lock(m.m);
  auto it = m.stations.find(station_id);
  if (!m.running || it == m.stations.end() || !it->second->proc.worker) {
    if (error) *error = "ta stacja nie ma działającego processingu";
    return std::nullopt;
  }
  const ProcessingRuntime& p = it->second->proc;
  if (p.web_port <= 0) {
    if (error) *error = "interfejs WWW Stereo Tool tej stacji jest wyłączony (brak portu)";
    return std::nullopt;
  }
  if (web_port) *web_port = p.web_port;
  return p.worker->web_password();
}

}  // namespace bam::encoder
