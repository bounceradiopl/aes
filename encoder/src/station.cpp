// SPDX-License-Identifier: GPL-3.0-or-later
// The station thread (spec §4.1–§4.3): every 10 ms it reads each input ring up to
// "now - receive latency" on the media clock, feeds the input's delay line, mixes the delayed
// inputs and hands the mix to the queue of each stream worker. It never blocks on I/O, never
// allocates, and never releases what it lets go of: replaced plans and inputs go to a graveyard
// emptied by the API thread.
//
// Processing per input (Bounce Encoder 1.6): while the plan has a processing worker the station
// mixes two buses at the same mix position, the wet one (the inputs selected for Stereo Tool) and
// the dry one (the others), and hands both to the worker. Without a worker (or while the playing
// source has no selected input) every input is on the wet bus and the dry bus stays silent: the
// station sums both and feeds the streams itself, exactly as before 1.6.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "aes67_output.hpp"
#include "bam/platform/time.hpp"
#include "engine_internal.hpp"

namespace bam::encoder::detail {

namespace {
constexpr float kInt32Scale = 1.0f / 2147483648.0f;  // left-aligned int32 ring sample -> ±1.0
constexpr size_t kGraveyardSlots = 64;
constexpr uint64_t kMeterFrames = kStationRate / 20;  // 50 ms meter window (the meter wall)
constexpr int kMetersPerStatusPeak = 2;                // /api/status peaks keep their ~100 ms window
constexpr uint64_t kResyncBackFrames = kStationRate * 2;  // "now" went back this far: start over

// The writer thread raises `peak` to `value`; the engine's exchange(0) takes the highest since.
void hold_max(std::atomic<float>& peak, float value) {
  float seen = peak.load(std::memory_order_relaxed);
  while (value > seen && !peak.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
  }
}
}  // namespace

Station::Station(const ClockSource& clock, std::shared_ptr<const StationPlan> plan, StationSource source)
    : clock_(clock),
      started_ns_(platform::monotonic_ns()),
      pending_(std::move(plan)),
      has_pending_(true),
      source_target_(int(source)),
      src_aes_(source == StationSource::Aes67 ? 1.0 : 0.0),
      src_ice_(source == StationSource::Icecast ? 1.0 : 0.0) {
  graveyard_.reserve(kGraveyardSlots);
  for (auto& p : pcm_) p.assign(kPassFrames, 0);
  for (auto& b : in_) b.assign(size_t(kPassFrames) * 2, 0.0f);
  mix_.assign(size_t(kPassFrames) * 2, 0.0f);
  dry_mix_.assign(size_t(kPassFrames) * 2, 0.0f);
  ice_work_.assign((size_t(kRampFrames) + kPassFrames) * 2, 0.0f);
  thread_ = std::thread([this] { run(); });
}

Station::~Station() { stop(); }

void Station::publish(std::shared_ptr<const StationPlan> plan) {
  std::shared_ptr<const StationPlan> unused;
  std::vector<std::shared_ptr<const void>> dead;
  dead.reserve(kGraveyardSlots);
  {
    std::lock_guard lock(plan_m_);
    unused = std::move(pending_);  // a plan the thread never took
    pending_ = std::move(plan);
    graveyard_.swap(dead);  // `dead` was reserved here, so the station's next retire() never allocates
    has_pending_.store(true, std::memory_order_release);
  }
  // `dead` and `unused` are released here, on the caller's thread
}

void Station::collect() {
  std::vector<std::shared_ptr<const void>> dead;
  dead.reserve(kGraveyardSlots);
  std::lock_guard lock(plan_m_);
  if (graveyard_.empty()) return;  // `dead` (still empty) goes on this thread
  graveyard_.swap(dead);
  // `dead` holds the released objects now; they go when it leaves scope, after the lock
}

void Station::stop() {
  running_ = false;
  if (thread_.joinable()) thread_.join();
  // everything the thread held is released on the caller's thread
  plan_.reset();
  for (auto& a : active_) a = Active{};
  ice_ = IceActive{};
  std::lock_guard lock(plan_m_);
  pending_.reset();
  graveyard_.clear();
}

void Station::retire(std::shared_ptr<const void> p) {
  if (!p) return;
  std::lock_guard lock(plan_m_);
  if (graveyard_.size() < graveyard_.capacity()) graveyard_.push_back(std::move(p));
  // else (more than kGraveyardSlots releases between two publishes): released here after all
}

// The plan input with the same identity (delay line) as `delay`, or nullptr.
static const std::shared_ptr<const StationPlan::Input>* same_input(const StationPlan& plan, const DelayLine* delay) {
  for (const auto& w : plan.inputs)
    if (w && w->delay.get() == delay) return &w;
  return nullptr;
}

void Station::apply_settings(int slot, const StationPlan::Input& w, bool routed) {
  // only changed values reach the delay line and the mixers (a repeated set would re-fade)
  Active& a = active_[slot];
  if (w.delay_s != a.delay_s) {
    w.delay->set_delay_seconds(w.delay_s);
    a.delay_s = w.delay_s;
  }
  // Which bus the input is on: the wet one, unless a worker is there and the input is not selected.
  // The input's gain goes to the bus it is on, 0 to the other: the two ramps (over kRampFrames, from
  // the levels reached) are complementary, so a change of bus makes no step, repeats and skips nothing.
  const bool wet = !routed || w.processing;
  if (w.gain != a.gain || wet != a.wet) {
    mixer_.set_gain(slot, wet ? w.gain : 0.0);
    dry_mixer_.set_gain(slot, wet ? 0.0 : w.gain);
    a.gain = w.gain;
    a.wet = wet;
  }
}

void Station::take_plan() {
  std::shared_ptr<const StationPlan> next;
  {
    std::lock_guard lock(plan_m_);
    next = std::move(pending_);
    has_pending_.store(false, std::memory_order_relaxed);
  }
  if (!next) return;
  // An input is the same input as long as its delay line is (the engine keys it by its SDP):
  // its settings change in place. One no longer in the plan leaves: it fades out over
  // kRampFrames, still feeding its delay line, and frees its slot once inaudible.
  const bool routed = next->processing != nullptr;
  for (int i = 0; i < kStationInputs; ++i) {
    Active& a = active_[i];
    if (!a.input) continue;
    if (const auto* w = same_input(*next, a.input->delay.get())) {
      apply_settings(i, **w, routed);
      if (a.input != *w) {
        retire(std::move(a.input));
        a.input = *w;  // e.g. the same input on a new socket (a retried receiver)
      }
      if (a.leaving) {  // back before it had faded out
        mixer_.set_enabled(i, true);
        dry_mixer_.set_enabled(i, true);
        a.leaving = false;
      }
    } else if (!a.leaving) {
      mixer_.set_enabled(i, false);
      dry_mixer_.set_enabled(i, false);
      a.leaving = true;
    }
  }
  take_icecast(*next);
  if (next->fade_in != fade_in_) {  // the output went elsewhere until now: it comes in from silence
    fade_in_ = next->fade_in;
    out_ = GainRamp(0.0);
    out_.set_target(1.0);
  }
  retire(std::move(plan_));
  plan_ = std::move(next);
  place_joins();
  place_icecast_join();
}

// The Icecast input with the same identity stays (its gain and delay change in place); one that is
// no longer in the plan, or another one, fades out over kRampFrames (still pulled meanwhile) and
// is released then; a new one joins after that.
void Station::take_icecast(const StationPlan& next) {
  if (!ice_.plan) return;  // place_icecast_join() takes the new one
  if (next.icecast && next.icecast->input == ice_.plan->input) {
    apply_icecast_settings(*next.icecast);
    if (ice_.plan != next.icecast) {
      retire(std::move(ice_.plan));
      ice_.plan = next.icecast;
    }
    if (ice_.leaving) {  // back before it had faded out
      ice_.leaving = false;
      ice_gain_.set_target(ice_.gain);
    }
  } else if (!ice_.leaving) {
    ice_.leaving = true;
    ice_gain_.set_target(0.0);
  }
}

void Station::place_icecast_join() {
  if (ice_.plan || !plan_ || !plan_->icecast) return;
  ice_ = IceActive{};
  ice_.plan = plan_->icecast;
  ice_tail_.fill(0.0f);
  ice_edge_ = GainRamp(0.0);
  ice_gain_ = GainRamp(0.0);  // fades in from silence
  ice_wet_ = GainRamp(!plan_->processing || ice_.plan->processing ? 1.0 : 0.0);  // on its bus from the start
  apply_icecast_settings(*ice_.plan);
}

void Station::apply_icecast_settings(const StationPlan::Icecast& w) {
  if (w.delay_s != ice_.delay_s) {
    w.delay->set_delay_seconds(w.delay_s);
    ice_.delay_s = w.delay_s;
  }
  if (w.gain != ice_.gain) {
    ice_.gain = w.gain;
    if (!ice_.leaving) ice_gain_.set_target(w.gain);
  }
}

void Station::place_joins() {
  for (const auto& w : plan_->inputs) {
    if (!w) continue;
    bool placed = false;
    for (const Active& a : active_) placed = placed || (a.input && a.input->delay == w->delay);
    if (placed) continue;
    int free = -1;
    for (int i = 0; i < kStationInputs && free < 0; ++i)
      if (!active_[i].input) free = i;
    if (free < 0) return;  // every slot busy (one still fading out): joins after that fade
    Active& a = active_[free];
    a = Active{};
    a.input = w;
    owner_[free].store(w->delay.get(), std::memory_order_relaxed);
    apply_settings(free, *w, plan_->processing != nullptr);
    mixer_.set_enabled(free, true);  // fades in from silence (a fresh delay line)
    dry_mixer_.set_enabled(free, true);
  }
}

void Station::run() {
  platform::set_realtime_priority("Pro Audio");
  int64_t next_wake = platform::monotonic_ns();
  while (running_) {
    next_wake += kTickNs;
    const int64_t before = platform::monotonic_ns();
    if (before - next_wake > 5 * kTickNs) next_wake = before;  // fell far behind: no burst of ticks
    platform::sleep_until_ns(next_wake);

    if (has_pending_.load(std::memory_order_acquire)) take_plan();
    if (!plan_) continue;

    uint64_t generation = 0;
    const MediaClock clock = clock_.get(&generation);  // the mapping and its generation together
    const uint64_t now = clock.sample_at(platform::monotonic_ns());
    if (now < plan_->latency_frames) continue;
    const uint64_t end = now - plan_->latency_frames;
    if (!positioned_ || generation != step_generation_) {
      // first tick, or the media clock jumped (PTP step): start mixing from here
      pos_ = end;
      positioned_ = true;
      step_generation_ = generation;
      continue;
    }
    if (end <= pos_) {
      if (pos_ - end > kResyncBackFrames) pos_ = end;  // clock far behind without a step: start over
      continue;  // a longer receive latency: wait until the inputs are that far again
    }
    if (end - pos_ > kMaxCatchUpFrames) {  // stalled for longer than the rings can bridge
      skipped_.fetch_add(end - pos_ - kMaxCatchUpFrames, std::memory_order_relaxed);
      pos_ = end - kMaxCatchUpFrames;
    }
    while (pos_ < end && running_) {  // catch-up in passes the delay lines can hold
      const size_t n = static_cast<size_t>(std::min<uint64_t>(end - pos_, kPassFrames));
      process(pos_, n);
      pos_ += n;
    }
  }
}

void Station::process(uint64_t from, size_t frames) {
  const float* inputs[kStationInputs] = {nullptr, nullptr, nullptr};
  for (int i = 0; i < kStationInputs; ++i) {
    Active& a = active_[i];
    if (!a.input) continue;
    float* buf = in_[i].data();
    const InputRx& rx = *a.input->rx;
    if (rx.stream) {
      rx.rings[0].read(from, pcm_[0].data(), frames);
      rx.rings[1].read(from, pcm_[1].data(), frames);
      for (size_t f = 0; f < frames; ++f) {
        buf[f * 2] = static_cast<float>(pcm_[0][f]) * kInt32Scale;
        buf[f * 2 + 1] = static_cast<float>(pcm_[1][f]) * kInt32Scale;
      }
    } else {
      std::fill(buf, buf + frames * 2, 0.0f);  // not receiving: silence keeps the delay timeline
    }
    a.input->delay->write(buf, frames);
    a.input->delay->read(buf, frames);
    inputs[i] = buf;
  }
  mixer_.mix(inputs, frames, mix_.data());
  // the dry bus: only while some input is heard on it (or still fading in or out of it); else it is
  // silent and costs nothing (a station with every input selected, or none of them, never runs it)
  bool dry_heard = false;
  for (int i = 0; i < kStationInputs; ++i) dry_heard = dry_heard || dry_mixer_.audible(i);
  if (dry_heard) dry_mixer_.mix(inputs, frames, dry_mix_.data());
  bool freed = false;
  for (int i = 0; i < kStationInputs; ++i) {
    Active& a = active_[i];
    if (a.leaving && !mixer_.audible(i) && !dry_mixer_.audible(i)) {  // faded out: let go of it
      retire(std::move(a.input));
      a = Active{};
      owner_[i].store(nullptr, std::memory_order_relaxed);
      freed = true;
    }
  }
  if (freed) place_joins();
  float* wet = mix_.data();
  float* dry = dry_heard ? dry_mix_.data() : nullptr;  // null: silent
  const bool staged = !source_stage_idle();
  if (staged) dry = mix_source(frames, dry != nullptr);
  // the station's mix as the meters see it: wet and dry together (the mixer measured the wet bus alone)
  if (staged || dry || mix_acc_used_) note_mix_peaks(wet, dry, frames);
  if (out_.ramping()) {
    for (size_t f = 0; f < frames; ++f) {
      const double g = out_.next();
      for (int s = 0; s < 2; ++s) {
        wet[f * 2 + s] = static_cast<float>(g * double(wet[f * 2 + s]));
        if (dry) dry[f * 2 + s] = static_cast<float>(g * double(dry[f * 2 + s]));
      }
    }
  }
  if (plan_->processing) {
    plan_->processing->push(wet, dry, frames, from);  // a copy into its queue: never waits on Stereo Tool
  } else {
    // the station's own path: both buses sum into the one signal (the dry bus is empty at rest)
    if (dry)
      for (size_t k = 0; k < frames * 2; ++k) wet[k] += dry[k];
    for (const auto& stream : plan_->streams) stream->push(wet, frames);
    // the one writer of the AES67 output now: a worker switched away from has faded out before
    // this plan was published (ProcessingWorker::set_aes67)
    if (plan_->aes67) plan_->aes67->write(wet, frames, from);
  }

  frames_since_peaks_ += frames;
  if (frames_since_peaks_ >= kMeterFrames) publish_meters();
}

// True while the station's signal is just the AES67 mix: no Icecast input, and the crossfade at rest.
bool Station::source_stage_idle() const {
  const bool want_ice = source_target_.load(std::memory_order_relaxed) == int(StationSource::Icecast);
  return !ice_.plan && !want_ice && src_aes_.level() == 1.0 && !src_aes_.ramping() && src_ice_.level() == 0.0 &&
         !src_ice_.ramping();
}

// Pulls the Icecast input for this block (every block, whether or not it plays) and returns its
// signal after the delay line and the gain, or nullptr without an input. The signal runs
// kRampFrames behind the pull (ice_tail_), so the fade of an edge of the signal (ice_edge_) covers
// real audio: a signal that stops fades out from its last 5 ms.
const float* Station::pull_icecast(size_t frames) {
  if (!ice_.plan) return nullptr;
  constexpr size_t kTail = kRampFrames * 2;
  float* c = ice_work_.data();
  std::memcpy(c, ice_tail_.data(), kTail * sizeof(float));
  const bool signal = ice_.plan->input->pull(c + kTail, frames, double(frames) / kStationRate);
  ice_signal_.store(signal, std::memory_order_relaxed);
  std::memcpy(ice_tail_.data(), c + frames * 2, kTail * sizeof(float));  // what follows this block's frames
  ice_edge_.set_target(signal ? 1.0 : 0.0);
  if (ice_edge_.level() != 1.0 || ice_edge_.ramping()) {
    for (size_t f = 0; f < frames; ++f) {
      const float g = static_cast<float>(ice_edge_.next());
      c[f * 2] *= g;
      c[f * 2 + 1] *= g;
    }
  }
  ice_.plan->delay->write(c, frames);
  ice_.plan->delay->read(c, frames);
  float peak_l = 0.0f, peak_r = 0.0f;
  for (size_t f = 0; f < frames; ++f) {
    peak_l = std::max(peak_l, std::abs(c[f * 2]));
    peak_r = std::max(peak_r, std::abs(c[f * 2 + 1]));
  }
  ice_acc_[0] = std::max(ice_acc_[0], peak_l);
  ice_acc_[1] = std::max(ice_acc_[1], peak_r);
  if (ice_gain_.level() != 1.0 || ice_gain_.ramping()) {
    for (size_t f = 0; f < frames; ++f) {
      const float g = static_cast<float>(ice_gain_.next());
      c[f * 2] *= g;
      c[f * 2 + 1] *= g;
    }
  }
  return c;
}

// The crossfade of the AES67 mix (mix_) and the Icecast signal into the two buses: the two ramps
// follow the engine's source and add up to 1 at every frame. Each source's part goes to the bus its
// selection names (the Icecast input by ice_wet_: its share of the wet bus, the rest of the dry
// bus; the two shares add up to 1 at every frame as well, also while the selection changes).
// `have_dry`: dry_mix_ holds the AES67 inputs of the dry bus. Returns dry_mix_ when the dry bus has
// a signal after this (it is then filled), else null.
float* Station::mix_source(size_t frames, bool have_dry) {
  const bool ice_wanted = source_target_.load(std::memory_order_relaxed) == int(StationSource::Icecast);
  src_aes_.set_target(ice_wanted ? 0.0 : 1.0);
  src_ice_.set_target(ice_wanted ? 1.0 : 0.0);
  const float* ice = pull_icecast(frames);
  if (ice_.plan) ice_wet_.set_target(!plan_->processing || ice_.plan->processing ? 1.0 : 0.0);
  float* m = mix_.data();
  float* d = dry_mix_.data();
  // The Icecast signal needs the dry bus while a part of it is there (or on its way).
  const bool ice_dry = ice && (ice_wet_.level() != 1.0 || ice_wet_.ramping());
  if (ice_dry && !have_dry) std::fill(d, d + frames * 2, 0.0f);
  have_dry = have_dry || ice_dry;
  if (src_aes_.level() != 1.0 || src_aes_.ramping() || src_ice_.level() != 0.0 || src_ice_.ramping()) {
    for (size_t f = 0; f < frames; ++f) {
      const double a = src_aes_.next(), b = src_ice_.next(), k = ice_wet_.next();
      for (int s = 0; s < 2; ++s) {
        const double part = ice ? b * double(ice[f * 2 + s]) : 0.0;
        m[f * 2 + s] = static_cast<float>(a * double(m[f * 2 + s]) + part * k);
        if (have_dry) d[f * 2 + s] = static_cast<float>(a * double(d[f * 2 + s]) + part * (1.0 - k));
      }
    }
  } else {
    ice_wet_.skip(frames);  // the Icecast part is silent: its share still moves on
  }
  // an Icecast input that left has faded out: let go of it
  if (ice_.plan && ice_.leaving && ice_gain_.level() == 0.0 && !ice_gain_.ramping()) {
    retire(std::move(ice_.plan));
    ice_ = IceActive{};
    ice_signal_.store(false, std::memory_order_relaxed);
    ice_acc_ = {};
    place_icecast_join();
  }
  return have_dry ? d : nullptr;
}

// The peaks of the station's mix, wet and dry bus together.
void Station::note_mix_peaks(const float* wet, const float* dry, size_t frames) {
  float peak_l = 0.0f, peak_r = 0.0f;
  for (size_t f = 0; f < frames; ++f) {
    const float l = dry ? wet[f * 2] + dry[f * 2] : wet[f * 2];
    const float r = dry ? wet[f * 2 + 1] + dry[f * 2 + 1] : wet[f * 2 + 1];
    peak_l = std::max(peak_l, std::abs(l));
    peak_r = std::max(peak_r, std::abs(r));
  }
  mix_acc_[0] = std::max(mix_acc_[0], peak_l);
  mix_acc_[1] = std::max(mix_acc_[1], peak_r);
  mix_acc_used_ = true;
}

// Every 50 ms: the window goes to the meter wall; the same peaks also fold into the status
// accumulators, which are published (and cleared) every second window, as the ~100 ms peaks of
// /api/status always were.
void Station::publish_meters() {
  StationMixer::Peaks p = mixer_.take_peaks();
  if (mix_acc_used_) {  // the crossfade ran: the mix is what it made of the AES67 mix and the Icecast signal
    p.mix = mix_acc_;
    mix_acc_ = {};
    mix_acc_used_ = false;
  }
  float aes67_peak = 0.0f;
  for (int i = 0; i < kStationInputs; ++i)
    for (int s = 0; s < 2; ++s) {
      input_meter_[i * 2 + s].store(std::max(p.input[i][s], prev_input_[i * 2 + s]), std::memory_order_relaxed);
      prev_input_[i * 2 + s] = p.input[i][s];
      status_input_[i * 2 + s] = std::max(status_input_[i * 2 + s], p.input[i][s]);
      aes67_peak = std::max(aes67_peak, p.input[i][s]);
    }
  for (int s = 0; s < 2; ++s) {
    mix_meter_[s].store(std::max(p.mix[s], prev_mix_[s]), std::memory_order_relaxed);
    prev_mix_[s] = p.mix[s];
    status_mix_[s] = std::max(status_mix_[s], p.mix[s]);
  }
  float ice_peak = 0.0f;
  for (int s = 0; s < 2; ++s) {
    ice_meter_[s].store(std::max(ice_acc_[s], prev_ice_[s]), std::memory_order_relaxed);
    prev_ice_[s] = ice_acc_[s];
    status_ice_[s] = std::max(status_ice_[s], ice_acc_[s]);
    ice_peak = std::max(ice_peak, ice_acc_[s]);
    ice_acc_[s] = 0.0f;
  }
  hold_max(obs_aes67_, aes67_peak);
  hold_max(obs_icecast_, ice_peak);
  frames_since_peaks_ = 0;
  if (++meter_windows_ < kMetersPerStatusPeak) return;
  for (int i = 0; i < kStationInputs * 2; ++i) {
    input_peak_[i].store(status_input_[i], std::memory_order_relaxed);
    status_input_[i] = 0.0f;
  }
  for (int s = 0; s < 2; ++s) {
    mix_peak_[s].store(status_mix_[s], std::memory_order_relaxed);
    status_mix_[s] = 0.0f;
    ice_peak_[s].store(status_ice_[s], std::memory_order_relaxed);
    status_ice_[s] = 0.0f;
  }
  meter_windows_ = 0;
}

std::optional<std::array<float, 2>> Station::input_peak(const DelayLine* input) const {
  for (int i = 0; i < kStationInputs; ++i)
    if (input && owner_[i].load(std::memory_order_relaxed) == input)
      return std::array<float, 2>{input_peak_[i * 2].load(std::memory_order_relaxed),
                                  input_peak_[i * 2 + 1].load(std::memory_order_relaxed)};
  return std::nullopt;
}

std::optional<std::array<float, 2>> Station::input_meter(const DelayLine* input) const {
  for (int i = 0; i < kStationInputs; ++i)
    if (input && owner_[i].load(std::memory_order_relaxed) == input)
      return std::array<float, 2>{input_meter_[i * 2].load(std::memory_order_relaxed),
                                  input_meter_[i * 2 + 1].load(std::memory_order_relaxed)};
  return std::nullopt;
}

std::array<float, 2> Station::mix_meter() const {
  return {mix_meter_[0].load(std::memory_order_relaxed), mix_meter_[1].load(std::memory_order_relaxed)};
}

std::array<float, 2> Station::icecast_peak() const {
  return {ice_peak_[0].load(std::memory_order_relaxed), ice_peak_[1].load(std::memory_order_relaxed)};
}

std::array<float, 2> Station::icecast_meter() const {
  return {ice_meter_[0].load(std::memory_order_relaxed), ice_meter_[1].load(std::memory_order_relaxed)};
}

Station::SourcePeaks Station::take_source_peaks() {
  return {obs_aes67_.exchange(0.0f, std::memory_order_relaxed), obs_icecast_.exchange(0.0f, std::memory_order_relaxed)};
}

std::array<float, 2> Station::mix_peak() const {
  return {mix_peak_[0].load(std::memory_order_relaxed), mix_peak_[1].load(std::memory_order_relaxed)};
}

}  // namespace bam::encoder::detail
