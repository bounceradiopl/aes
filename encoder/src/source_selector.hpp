// SPDX-License-Identifier: GPL-3.0-or-later
// The failover logic of a station's source (spec §6), as pure logic in simulated time: the
// engine's housekeeper feeds it one observation per source about every 100 ms and applies the
// source it names. It has no clock, no threads and no I/O.
//
// A source is "ok" when it has a signal now and was heard above silence_dbfs at least once within
// the last silence_s since its signal last came back (a loss of the signal forgets what was heard). The main source "fails" when it has had no signal for 2 s, or has had a
// signal but nothing above silence_dbfs for silence_s. With failover on, a failed main source hands
// over to the other one only when that one is ok; the main source takes over again once it was ok at
// every observation for return_s. When both sources are bad the main one plays. With failover off
// the main source always plays.
#pragma once
#include <limits>
#include <string>

#include "bam/encoder/config.hpp"

namespace bam::encoder {

class SourceSelector {
 public:
  // What one source did since the last update: signal now, and its highest sample over that time.
  struct Observation {
    bool signal = false;
    double peak_dbfs = -120;
  };
  static constexpr double kNoSignalS = 2.0;  // no signal for this long = the source has failed

  explicit SourceSelector(SourceConfig cfg = {});
  // A new main source or failover switched off puts the main source on air at once; any other
  // change (levels, times) keeps the state.
  void set_config(SourceConfig cfg);
  // Returns the source that should play. When it changed, `reason` (may be null) gets the Polish
  // reason: "brak sygnału AES67", "cisza na wejściach AES67", "brak strumienia Icecast",
  // "cisza w strumieniu Icecast", "powrót do głównego źródła" or (both sources bad, back to the
  // main one) "brak sygnału na obu źródłach"; else it is cleared.
  StationSource update(Observation aes67, Observation icecast, double now_s, std::string* reason);
  StationSource playing() const { return playing_; }
  bool on_backup() const { return on_backup_; }

 private:
  struct Track {
    bool seen = false;
    bool signal = false;
    double since = 0;  // when the current signal / no-signal stretch began
    double last_loud = -std::numeric_limits<double>::infinity();
    void observe(const Observation& o, double now, double threshold_dbfs);
    bool bad(double now, double silence_s) const;
    bool ok(double now, double silence_s) const;
  };

  SourceConfig cfg_;
  Track aes67_, icecast_;
  StationSource playing_;
  bool on_backup_ = false;
  bool primary_ok_running_ = false;  // on the backup: the main source was ok at every update since ok_since_
  double ok_since_ = 0;
};

}  // namespace bam::encoder
