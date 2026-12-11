// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_AUDIO_RATE_H_

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <vector>

namespace alloy::reference {

inline constexpr size_t kLiveAudioTargetFrames = 2 * 480;

// Only app-queued PCM counts. Time spent blocked without submitting PCM does
// not count toward sustained backlog. Observe each write boundary, including
// both ends of a blocked write, and restart at source discontinuities.
class LiveAudioBacklog {
 public:
  void Reset() { *this = {}; }

  size_t Excess(size_t ready_frames, size_t last_written_frames) {
    if (ready_frames <= kLiveAudioTargetFrames + 3 * 480) {
      Reset();
      return 0;
    }
    if (over_limit_) over_limit_frames_ += last_written_frames;
    over_limit_ = true;
    if (over_limit_frames_ < 200 * 48) return 0;
    Reset();
    return ready_frames - kLiveAudioTargetFrames;
  }

 private:
  bool over_limit_ = false;
  size_t over_limit_frames_ = 0;
};

// Playback-worker state only: resample against the app-side source depth,
// never against picture timing or the native FIFO.
class LiveAudioRate {
 public:
  void Reset() { *this = {}; }

  double MatchDepth(double ready_frames) {
    constexpr double kMaxChange = 0.0005;
    // Smooth packetization jitter; integrate the small persistent clock error.
    const double error = (ready_frames - kLiveAudioTargetFrames) / 48000;
    filtered_error_ += 0.02 * (error - filtered_error_);
    integral_ = std::clamp(integral_ + 0.00015 * filtered_error_, -kMaxChange, kMaxChange);
    return std::clamp(1 + integral_ + 0.15 * filtered_error_, 1 - kMaxChange, 1 + kMaxChange);
  }

  std::vector<float> Convert(std::span<const float> pcm, double step) {
    const size_t frames = pcm.size() / 2;
    std::vector<float> out;
    if (frames == 0) return out;
    out.reserve(pcm.size() + 8);
    // Keep the final source frame as the interpolator's left boundary for the
    // next packet; fractional phase therefore survives packetization.
    while (phase_ <= static_cast<double>(frames) - 1) {
      if (phase_ == static_cast<double>(frames) - 1) {
        out.insert(out.end(), pcm.end() - 2, pcm.end());
        phase_ += step;
        break;
      }
      const size_t next = phase_ < 0 ? 0 : static_cast<size_t>(phase_) + 1;
      const double fraction = phase_ - (static_cast<double>(next) - 1);
      for (size_t ch = 0; ch < 2; ++ch) {
        const float left = next ? pcm[2 * (next - 1) + ch] : tail_[ch];
        out.push_back(left + (pcm[2 * next + ch] - left) * fraction);
      }
      phase_ += step;
    }
    phase_ -= frames;
    tail_ = {pcm[pcm.size() - 2], pcm.back()};
    return out;
  }

 private:
  std::array<float, 2> tail_{};
  double phase_ = 0;
  double filtered_error_ = 0;
  double integral_ = 0;
};
}  // namespace alloy::reference
#endif
