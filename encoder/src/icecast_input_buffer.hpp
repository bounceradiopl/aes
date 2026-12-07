// SPDX-License-Identifier: GPL-3.0-or-later
// Clock matching for the Icecast input (spec §5). The Icecast server's clock is not the
// station's: its decoded audio arrives at its own pace (and at its own sample rate) while the
// station thread takes 48 kHz audio at the media clock's pace. This FIFO sits between the two.
// The producer resamples the decoded audio to 48 kHz with bam::DriftResampler; the consumer
// measures the fill and trims the resampling ratio (bam::RateController, at most +-500 ppm) so
// the fill stays at the target of 1 s. The controller sees a slowly smoothed fill, so a server that
// delivers in blocks does not make the ratio swing. The buffer has no clock of its own: the consumer passes
// the time since its previous pull, so tests run in simulated time.
//
// Threading: one producer thread (push, reset) and one consumer thread (pull); stats() from
// anywhere. The producer's resampling runs outside the lock the consumer takes.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "bam/rate_control.hpp"

namespace bam::encoder {

class IcecastInputBuffer {
 public:
  static constexpr uint32_t kRate = 48000;                 // the station rate
  static constexpr size_t kTargetFrames = kRate;           // 1 s: playing starts here and the controller aims here
  static constexpr size_t kOverflowFrames = 3 * kRate;     // above 3 s the excess is thrown away
  static constexpr double kMaxPpm = 500.0;                 // the largest rate correction
  static constexpr size_t kFadeFrames = 240;               // 5 ms ramps

  IcecastInputBuffer();
  ~IcecastInputBuffer();
  IcecastInputBuffer(const IcecastInputBuffer&) = delete;
  IcecastInputBuffer& operator=(const IcecastInputBuffer&) = delete;

  // Producer: decoded interleaved stereo PCM at `rate` Hz. A rate that differs from the previous
  // push starts a new resampler; the end of the audio already queued fades out and the new audio
  // fades in over 5 ms, so the change makes a short dip but no step. Above 3 s of queued audio
  // the buffer drops the excess down to the target (counted in Stats::overflows), again with a
  // 5 ms dip at the splice. Ignored for rate 0 or no frames.
  void push(const float* stereo, size_t frames, uint32_t rate);

  // Consumer: fills `frames` 48 kHz stereo frames. Returns false and writes silence while
  // starved: before the buffer has filled to the target for the first time (or again after a
  // run-dry) it stays silent; then it plays with a 5 ms fade in. When more than 1.5 s is queued
  // then (a burst), the oldest audio is discarded down to the target first (not an overflow). When the buffer runs dry in
  // the middle of a pull, the audio that is left fades out over 5 ms, the rest of `out` is
  // silence, and the call returns false. dt_seconds: time since the previous pull; it drives the
  // rate controller.
  bool pull(float* out, size_t frames, double dt_seconds);

  struct Stats {
    double fill_ms = 0;     // audio waiting in the FIFO
    // How far the source's clock runs ahead (+) or behind (-) the station clock, as measured by
    // the rate controller: the resampling ratio is trimmed by -ratio_ppm. 0 while not playing.
    double ratio_ppm = 0;
    uint64_t overflows = 0;  // times the excess above 3 s was dropped
    uint64_t underruns = 0;  // times the buffer ran dry while playing
    bool playing = false;
  };
  Stats stats() const;

  // Producer, on a reconnect: empties the FIFO, starts a new resampler and waits for the target
  // fill again. The counters keep counting.
  void reset();

 private:
  void append_locked(const float* frames, size_t count, bool splice);  // m_ held

  // producer thread only
  std::unique_ptr<DriftResampler> resampler_;
  uint32_t in_rate_ = 0;
  size_t fade_in_left_ = 0;       // frames of the new stream still to fade in
  bool fade_tail_pending_ = false;  // the queued audio's end still has to fade out
  std::vector<float> converted_;

  std::atomic<double> multiplier_{1.0};  // consumer -> producer: the resampling ratio trim

  mutable std::mutex m_;
  std::vector<float> fifo_;  // interleaved stereo; the unread audio starts at head_
  size_t head_ = 0;          // in floats
  RateController controller_;
  double smoothed_fill_ = 0;  // frames, low-passed fill the controller works on
  bool playing_ = false;
  size_t fade_pos_ = 0;  // frames of the fade in played so far (while playing)
  uint64_t overflows_ = 0, underruns_ = 0;
};

}  // namespace bam::encoder
