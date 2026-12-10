// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace alloy::reference {

// Playback-worker state only. Pulse positions are output frames; depth and
// references are source frames. The adjusted playhead, not the server read
// index or packet lease return, advances the source timeline.
class LiveAudioRate {
 public:
  static constexpr double kFramesPerUs = 0.048;
  static constexpr double kTargetFrames = 0.032 * 48000;

  void Reset() { *this = {}; }

  double MatchDepth(double playhead, double native_frames, size_t ready_frames, double target_frames) {
    const double source_frames = QueuedSourceFrames(playhead, native_frames) + ready_frames;
    if (last_playhead_ && playhead <= *last_playhead_) return step_;
    last_playhead_ = playhead;
    // Smooth device timing/packetization jitter. The proportional term drains
    // a queue error; the integrator learns the small persistent clock error.
    const double error = (source_frames - target_frames) / 48000;
    filtered_error_ += 0.02 * (error - filtered_error_);
    integral_ = std::clamp(integral_ + 0.00015 * filtered_error_, -0.002, 0.002);
    return step_ = std::clamp(1 + integral_ + 0.15 * filtered_error_, 0.998, 1.002);
  }

  double step() const { return step_; }

  struct Resampled {
    std::vector<float> pcm;
    double first_source_frame = 0;
    double source_step = 1;
  };

  Resampled Convert(std::span<const float> pcm, double step) {
    const size_t frames = pcm.size() / 2;
    Resampled out{{}, phase_, step};
    if (frames == 0) return out;
    out.pcm.reserve(pcm.size() + 8);
    // Keep the final source frame as the interpolator's left boundary for the
    // next packet; fractional phase therefore survives packetization.
    while (phase_ <= static_cast<double>(frames) - 1) {
      if (phase_ == static_cast<double>(frames) - 1) {
        out.pcm.insert(out.pcm.end(), pcm.end() - 2, pcm.end());
        phase_ += step;
        break;
      }
      const size_t next = phase_ < 0 ? 0 : static_cast<size_t>(phase_) + 1;
      const double fraction = phase_ - (static_cast<double>(next) - 1);
      for (size_t ch = 0; ch < 2; ++ch) {
        const float left = next ? pcm[2 * (next - 1) + ch] : tail_[ch];
        out.pcm.push_back(left + (pcm[2 * next + ch] - left) * fraction);
      }
      phase_ += step;
    }
    phase_ -= frames;
    tail_ = {pcm[pcm.size() - 2], pcm.back()};
    return out;
  }

  void Submitted(double output_start, size_t output_frames, double source_start, double source_step) {
    if (!output_frames) return;
    if (!submitted_.empty() && submitted_.back().end != output_start) submitted_.clear();
    // Bound memory even if the native clock stops advancing. The normal
    // playable FIFO uses only a few segments; this retains over a second
    // of 10 ms packets while a timing hole clears.
    if (submitted_.size() == 128) submitted_.pop_front();
    submitted_.push_back({output_start, output_start + output_frames, source_start, source_step});
  }

  std::optional<double> SourceAt(double playhead) {
    while (submitted_.size() > 1 && playhead >= submitted_.front().end &&
           playhead >= submitted_[1].start) submitted_.pop_front();
    if (submitted_.empty()) return std::nullopt;
    const auto& segment = submitted_.front();
    if (playhead < segment.start || playhead > segment.end) return std::nullopt;
    return segment.source + (playhead - segment.start) * segment.step;
  }

  double QueuedSourceFrames(double playhead, double fallback) {
    const auto source = SourceAt(playhead);
    if (!source) return fallback;
    const auto& last = submitted_.back();
    return last.source + (last.end - last.start) * last.step - *source;
  }

  void InvalidatePlayhead() { submitted_.clear(); last_playhead_.reset(); }

 private:
  struct Segment { double start, end, source, step; };
  std::deque<Segment> submitted_;
  std::array<float, 2> tail_{};
  std::optional<double> last_playhead_;
  double step_ = 1;
  double phase_ = 0;
  double filtered_error_ = 0;
  double integral_ = 0;
};
}  // namespace alloy::reference
#endif
