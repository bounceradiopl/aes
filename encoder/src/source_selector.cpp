// SPDX-License-Identifier: GPL-3.0-or-later
#include "source_selector.hpp"

#include <algorithm>
#include <limits>

namespace bam::encoder {

namespace {
StationSource other(StationSource s) { return s == StationSource::Aes67 ? StationSource::Icecast : StationSource::Aes67; }

const char* failure_reason(StationSource main, bool had_signal) {
  if (main == StationSource::Aes67) return had_signal ? "cisza na wejściach AES67" : "brak sygnału AES67";
  return had_signal ? "cisza w strumieniu Icecast" : "brak strumienia Icecast";
}
}  // namespace

void SourceSelector::Track::observe(const Observation& o, double now, double threshold_dbfs) {
  if (o.signal) {
    if (!seen || !signal) since = now;
    signal = true;
    if (o.peak_dbfs > threshold_dbfs) last_loud = now;  // at the threshold itself the source is silent
  } else {
    if (!seen || signal) since = now;
    signal = false;
    last_loud = -std::numeric_limits<double>::infinity();  // what was heard before the loss does not count
  }
  seen = true;
}

// Gone for kNoSignalS, or there but silent for silence_s (counted from the signal's return when
// that is later than the last loud moment).
bool SourceSelector::Track::bad(double now, double silence_s) const {
  if (!seen) return false;
  if (!signal) return now - since >= kNoSignalS;
  return now - std::max(last_loud, since) >= silence_s;
}

bool SourceSelector::Track::ok(double now, double silence_s) const {
  return seen && signal && now - last_loud < silence_s;
}

SourceSelector::SourceSelector(SourceConfig cfg) : cfg_(cfg), playing_(cfg.primary) {}

void SourceSelector::set_config(SourceConfig cfg) {
  const bool restart = cfg.primary != cfg_.primary || !cfg.failover;
  cfg_ = cfg;
  if (restart) {
    playing_ = cfg_.primary;
    on_backup_ = false;
    primary_ok_running_ = false;
  }
}

StationSource SourceSelector::update(Observation aes67, Observation icecast, double now_s, std::string* reason) {
  if (reason) reason->clear();
  aes67_.observe(aes67, now_s, cfg_.silence_dbfs);
  icecast_.observe(icecast, now_s, cfg_.silence_dbfs);
  if (!cfg_.failover) {
    playing_ = cfg_.primary;
    on_backup_ = false;
    return playing_;
  }
  const Track& main = cfg_.primary == StationSource::Aes67 ? aes67_ : icecast_;
  const Track& backup = cfg_.primary == StationSource::Aes67 ? icecast_ : aes67_;
  const double silence_s = cfg_.silence_s;
  if (!on_backup_) {
    if (main.bad(now_s, silence_s) && backup.ok(now_s, silence_s)) {
      on_backup_ = true;
      playing_ = other(cfg_.primary);
      primary_ok_running_ = false;
      if (reason) *reason = failure_reason(cfg_.primary, main.signal);
    }
    return playing_;
  }
  const bool main_ok = main.ok(now_s, silence_s);
  if (main_ok) {
    if (!primary_ok_running_) {
      primary_ok_running_ = true;
      ok_since_ = now_s;
    }
  } else {
    primary_ok_running_ = false;  // a dropout, however short, starts the wait again
  }
  const bool both_bad = backup.bad(now_s, silence_s) && !main_ok;
  const bool main_back = main_ok && now_s - ok_since_ >= cfg_.return_s;
  if (main_back || both_bad) {
    on_backup_ = false;
    playing_ = cfg_.primary;
    primary_ok_running_ = false;
    if (reason) *reason = main_back ? "powrót do głównego źródła" : "brak sygnału na obu źródłach";
  }
  return playing_;
}

}  // namespace bam::encoder
