// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace alloy::reference {

inline constexpr double kLiveAudioFramesPerUs = .048;

// Use wall time between over-limit write observations, not the number of
// frames accepted by the device (which can accept a burst without playing it).
class LiveAudioBacklog {
 public:
  struct Cut {
    size_t requested_frames;
    size_t frames;
  };

  void Reset() { over_since_.reset(); }

  static double ProjectedLatency(uint64_t app_us, int64_t session_offset_us,
                                 int64_t device_latency_us, uint64_t next_source_us) {
    // The next write follows audio already in Pulse. Negative latency means
    // the device has caught up: new audio cannot play before this observation.
    return static_cast<double>(static_cast<__int128>(app_us) + session_offset_us +
        std::max<int64_t>(0, device_latency_us) - next_source_us);
  }

  std::optional<Cut> Excess(uint64_t app_us, std::optional<double> setpoint_us,
                           double projected_us, size_t contiguous_frames) {
    if (!setpoint_us || projected_us <= *setpoint_us + 50'000) {
      Reset();
      return std::nullopt;
    }
    if (!over_since_) over_since_ = app_us;
    if (app_us - *over_since_ < 200'000 || contiguous_frames < 2) return std::nullopt;
    const auto requested = static_cast<size_t>(
        std::ceil((projected_us - *setpoint_us) * kLiveAudioFramesPerUs));
    // Keep at least one sample for the splice. Never cut across a source
    // boundary or wait for Pulse to drain when the exact deadline is out of reach.
    Reset();
    return Cut{requested, std::min(requested, contiguous_frames - 1)};
  }

 private:
  std::optional<uint64_t> over_since_;
};

// Playback-worker state only. The adjusted native playhead identifies the
// source PCM actually playing; queue depth and picture timing are not inputs.
class LiveAudioRate {
 public:
  static constexpr double kFramesPerUs = kLiveAudioFramesPerUs;
  struct Route {
    std::string sink;
    uint32_t sample_rate;
    uint8_t channels;
    int sample_format;
    bool operator==(const Route&) const = default;
  };

  bool SetRoute(Route route) {
    if (route_ == route) return false;
    route_ = std::move(route);
    setpoint_us_.reset();
    ResetSource();
    return true;
  }

  std::optional<double> setpoint_us() const { return setpoint_us_; }

  void ResetSource() {
    submitted_.clear();
    phase_ = 0;
    tail_ = {};
    ResetPlayhead();
  }

  void ResetPlayhead() {
    last_playhead_.reset();
    // If the initial lock has not happened, no partial window can represent
    // a full second of stable playback. An established target is immutable.
    if (!setpoint_us_) {
      started_at_.reset();
      startup_.clear();
    }
  }

  double MatchPlayout(double playhead, uint64_t app_us, int64_t session_offset_us) {
    if (last_playhead_ && playhead <= *last_playhead_) return 1;
    const auto source_us = SourceAt(playhead);
    if (!source_us) return 1;
    last_playhead_ = playhead;
    const double latency_us = static_cast<double>(static_cast<__int128>(app_us) + session_offset_us) - *source_us;
    if (!setpoint_us_) {
      if (!started_at_) started_at_ = app_us;
      if (app_us - *started_at_ < 1'000'000) {
        startup_.push_back(latency_us);
        return 1;
      }
      std::sort(startup_.begin(), startup_.end());
      const size_t middle = startup_.size() / 2;
      setpoint_us_ = (startup_[middle] + startup_[(startup_.size() - 1) / 2]) / 2;
      startup_.clear();
    }
    constexpr double kDeadbandUs = 1'000;
    constexpr double kGainPerUs = 100e-6 / 1'000;
    constexpr double kMaxChange = 500e-6;
    const double error = latency_us - *setpoint_us_;
    const double correction = kGainPerUs * std::max(0., std::abs(error) - kDeadbandUs);
    return 1 + std::copysign(std::min(correction, kMaxChange), error);
  }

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

  void Submitted(int64_t output_start, size_t output_frames, uint64_t source_reference_us,
                 double first_source_frame, double source_step) {
    if (!output_frames) return;
    if (!submitted_.empty() && output_start < submitted_.back().end) {
      submitted_.clear();
      ResetPlayhead();
    }
    // Bound history even if the native clock does not advance or timing is
    // unavailable. Missing write indices leave unmapped holes, not estimates.
    if (submitted_.size() == 128) submitted_.pop_front();
    submitted_.push_back({output_start, output_start + static_cast<int64_t>(output_frames),
                          source_reference_us + first_source_frame / kFramesPerUs, source_step});
  }

 private:
  std::optional<double> SourceAt(double playhead) {
    while (submitted_.size() > 1 && playhead >= submitted_.front().end) submitted_.pop_front();
    if (submitted_.empty()) return std::nullopt;
    const auto& span = submitted_.front();
    if (playhead < span.start || playhead >= span.end) return std::nullopt;
    return span.source_us + (playhead - span.start) * span.step / kFramesPerUs;
  }

  struct Span { int64_t start, end; double source_us, step; };
  std::deque<Span> submitted_;
  std::optional<Route> route_;
  std::vector<double> startup_;
  std::optional<uint64_t> started_at_;
  std::optional<double> last_playhead_, setpoint_us_;
  std::array<float, 2> tail_{};
  double phase_ = 0;
};
}  // namespace alloy::reference
#endif
