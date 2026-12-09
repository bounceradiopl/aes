// SPDX-License-Identifier: GPL-3.0-or-later
#include "icecast_input_buffer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace bam::encoder {

namespace {
constexpr size_t kChunkFrames = 4096;       // input frames per resampler call
// The rate controller (core) is tuned for a smooth fill: a fill error of about 2 ms already
// saturates its 500 ppm limit. A server delivers in blocks of 250 to 500 ms, so the fill the
// consumer sees jumps by hundreds of ms. The controller therefore gets the fill smoothed with a
// 30 s time constant, and its error and time are both scaled by kLoopScale: P x g, I x g^2 is
// the same loop run slower by 1/g (same damping; the core's 50 s period becomes about 28 minutes). The block
// ripple that is left over moves the ratio by a few tens of ppm, slowly. Starvation, the start
// trim and the overflow work on the raw fill.
constexpr size_t kStartSlackFrames = IcecastInputBuffer::kRate / 2;  // 0.5 s
constexpr double kSmoothTauS = 30.0;
constexpr double kLoopScale = 0.03;
constexpr size_t kCompactFloats = 2 * 24000;  // consumed audio is erased from the FIFO in blocks of this size

// Multiplies `count` frames by a linear ramp from `from` to `to` (exclusive end: the last frame
// does not quite reach `to`).
void ramp(float* f, size_t count, double from, double to) {
  for (size_t i = 0; i < count; ++i) {
    const float g = static_cast<float>(from + (to - from) * (static_cast<double>(i) / static_cast<double>(count)));
    f[2 * i] *= g;
    f[2 * i + 1] *= g;
  }
}
}  // namespace

IcecastInputBuffer::IcecastInputBuffer() : controller_(static_cast<double>(kTargetFrames), kMaxPpm) {}

IcecastInputBuffer::~IcecastInputBuffer() = default;

void IcecastInputBuffer::push(const float* stereo, size_t frames, uint32_t rate) {
  if (frames == 0 || rate == 0) return;
  if (!resampler_ || rate != in_rate_) {
    resampler_ = std::make_unique<DriftResampler>(static_cast<double>(kRate) / rate, 2);
    in_rate_ = rate;
    fade_in_left_ = kFadeFrames;
    fade_tail_pending_ = true;
  }
  const double mult = multiplier_.load(std::memory_order_relaxed);
  const double base = resampler_->base_ratio();
  converted_.clear();
  for (size_t done = 0; done < frames;) {
    const size_t n = std::min(kChunkFrames, frames - done);
    const size_t cap = static_cast<size_t>(std::ceil(static_cast<double>(n) * base * (mult + 0.001))) + 64;
    const size_t at = converted_.size();
    converted_.resize(at + cap * 2);
    size_t used = 0;
    const size_t got = resampler_->process(stereo + done * 2, n, converted_.data() + at, cap, mult, &used);
    converted_.resize(at + got * 2);
    if (used == 0 && got == 0) break;  // no progress: drop the rest rather than spin
    done += used;
  }
  const size_t out_frames = converted_.size() / 2;
  if (out_frames == 0) return;
  if (fade_in_left_ > 0) {  // the new stream's start
    const size_t n = std::min(fade_in_left_, out_frames);
    const size_t played = kFadeFrames - fade_in_left_;
    ramp(converted_.data(), n, static_cast<double>(played) / kFadeFrames, static_cast<double>(played + n) / kFadeFrames);
    fade_in_left_ -= n;
  }
  std::lock_guard lk(m_);
  append_locked(converted_.data(), out_frames, fade_tail_pending_);
  fade_tail_pending_ = false;
}

void IcecastInputBuffer::append_locked(const float* frames, size_t count, bool fade_tail) {
  if (head_ >= kCompactFloats) {
    fifo_.erase(fifo_.begin(), fifo_.begin() + static_cast<std::ptrdiff_t>(head_));
    head_ = 0;
  }
  if (fade_tail) {  // another stream follows: its start fades in, so the end of this one fades out
    const size_t queued = (fifo_.size() - head_) / 2;
    const size_t n = std::min(queued, kFadeFrames);
    if (n > 0) ramp(fifo_.data() + fifo_.size() - n * 2, n, 1.0, 0.0);
  }
  fifo_.insert(fifo_.end(), frames, frames + count * 2);

  size_t queued = (fifo_.size() - head_) / 2;
  if (queued > kOverflowFrames) {
    // Keep the next 5 ms (fading out), drop the older audio after it down to the target, and
    // continue with the newest audio (fading in): no step in the output.
    const size_t drop = queued - kTargetFrames;
    float* at = fifo_.data() + head_;
    ramp(at, kFadeFrames, 1.0, 0.0);
    fifo_.erase(fifo_.begin() + static_cast<std::ptrdiff_t>(head_ + kFadeFrames * 2),
                fifo_.begin() + static_cast<std::ptrdiff_t>(head_ + (kFadeFrames + drop) * 2));
    ramp(fifo_.data() + head_ + kFadeFrames * 2, kFadeFrames, 0.0, 1.0);
    ++overflows_;
  }
}

bool IcecastInputBuffer::pull(float* out, size_t frames, double dt_seconds) {
  std::lock_guard lk(m_);
  size_t queued = (fifo_.size() - head_) / 2;
  if (!playing_) {
    if (queued < kTargetFrames) {
      std::memset(out, 0, frames * 2 * sizeof(float));
      return false;
    }
    // Playing starts at the target: a burst that queued far more (the oldest audio) is dropped
    // before the first audible sample, or its excess would stay as extra delay for half an
    // hour (the controller moves 500 ppm at most). A moderate excess is a block that just
    // arrived and stays: the fill then swings around the target, and trimming to exactly the
    // target would start every connection half a block below its mean.
    if (queued > kTargetFrames + kStartSlackFrames) {
      head_ += (queued - kTargetFrames) * 2;
      queued = kTargetFrames;
    }
    playing_ = true;
    fade_pos_ = 0;
    smoothed_fill_ = static_cast<double>(queued);
    controller_.reset();
  }
  const float* src = fifo_.data() + head_;
  if (queued < frames) {  // ran dry: the rest fades out, then silence until the target fill again
    std::memcpy(out, src, queued * 2 * sizeof(float));
    const size_t n = std::min(queued, kFadeFrames);
    if (n > 0) ramp(out + (queued - n) * 2, n, 1.0, 0.0);
    std::memset(out + queued * 2, 0, (frames - queued) * 2 * sizeof(float));
    fifo_.clear();
    head_ = 0;
    playing_ = false;
    ++underruns_;
    multiplier_.store(1.0, std::memory_order_relaxed);
    return false;
  }
  std::memcpy(out, src, frames * 2 * sizeof(float));
  if (fade_pos_ < kFadeFrames) {
    const size_t n = std::min(frames, kFadeFrames - fade_pos_);
    ramp(out, n, static_cast<double>(fade_pos_) / kFadeFrames, static_cast<double>(fade_pos_ + n) / kFadeFrames);
    fade_pos_ += n;
  }
  head_ += frames * 2;
  queued -= frames;
  if (dt_seconds > 0 && std::isfinite(dt_seconds)) {
    smoothed_fill_ += (static_cast<double>(queued) - smoothed_fill_) * (1.0 - std::exp(-dt_seconds / kSmoothTauS));
    const double target = static_cast<double>(kTargetFrames);
    multiplier_.store(controller_.update(target + kLoopScale * (smoothed_fill_ - target), dt_seconds * kLoopScale),
                      std::memory_order_relaxed);
  }
  return true;
}

IcecastInputBuffer::Stats IcecastInputBuffer::stats() const {
  std::lock_guard lk(m_);
  Stats s;
  s.fill_ms = static_cast<double>((fifo_.size() - head_) / 2) * 1000.0 / kRate;
  s.ratio_ppm = playing_ ? -controller_.correction_ppm() : 0.0;
  s.overflows = overflows_;
  s.underruns = underruns_;
  s.playing = playing_;
  return s;
}

void IcecastInputBuffer::reset() {
  if (resampler_) resampler_->reset();
  fade_in_left_ = kFadeFrames;  // after a reset the first audio fades in
  fade_tail_pending_ = false;   // nothing queued to fade out
  multiplier_.store(1.0, std::memory_order_relaxed);
  std::lock_guard lk(m_);
  fifo_.clear();
  head_ = 0;
  playing_ = false;
  controller_.reset();
}

}  // namespace bam::encoder
