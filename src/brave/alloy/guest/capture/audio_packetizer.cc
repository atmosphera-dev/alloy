// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_packetizer.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "base/compiler_specific.h"
#include "base/containers/span.h"

namespace alloy::capture {
namespace {

base::TimeDelta FramesDuration(uint64_t frames) {
  return base::Microseconds(static_cast<int64_t>(
      std::min<uint64_t>(frames, std::numeric_limits<int64_t>::max() / 1000000) *
      1000000 / kAudioSampleRate));
}

}  // namespace

AudioPacketizer::AudioPacketizer(int channels) : channels_(channels) {}
AudioPacketizer::~AudioPacketizer() = default;

AudioWriteResult AudioPacketizer::Write(const float* interleaved,
                                        size_t frames,
                                        base::TimeTicks time,
                                        uint32_t frames_lost_before,
                                        size_t free_slots,
                                        std::vector<MicrophonePacket>* packets,
                                        bool accepting) {
  if (!interleaved || !frames || frames > kMaxAudioWriteFrames ||
      time.is_null() || (!last_time_.is_null() && time <= last_time_)) {
    ++invalid_writes_;
    return AudioWriteResult::kInvalid;
  }
  // SAFETY: the app passes |frames| interleaved frames of |channels_|.
  const auto samples = UNSAFE_BUFFERS(
      base::span<const float>(interleaved, frames * channels_));
  if (!std::ranges::all_of(samples, [](float v) { return std::isfinite(v); })) {
    ++invalid_writes_;
    return AudioWriteResult::kInvalid;
  }
  last_time_ = time;

  if (muted_) {
    muted_frames_ += frames;
    Lose(waiting_.size() / channels_ + frames_lost_before + frames);
    waiting_.clear();
    return AudioWriteResult::kAccepted;
  }
  if (frames_lost_before) {
    // A gap before this write: the waiting frames can't be continued.
    Lose(waiting_.size() / channels_ + frames_lost_before);
    waiting_.clear();
  }
  const size_t waiting_frames = waiting_.size() / channels_;
  const size_t total = waiting_frames + frames;
  if (!accepting) {
    Lose(total);
    waiting_.clear();
    return AudioWriteResult::kFull;
  }
  const size_t whole = total / kAudioPacketFrames;
  if (whole > free_slots) {
    Lose(total);
    waiting_.clear();
    return AudioWriteResult::kFull;
  }
  if (!waiting_frames) {
    waiting_time_ = time;
  }
  waiting_.insert(waiting_.end(), samples.begin(), samples.end());

  // The capture time of frame |f| of the waiting buffer.
  const auto frame_time = [&](size_t f) {
    return f < waiting_frames ? waiting_time_ + FramesDuration(f)
                              : time + FramesDuration(f - waiting_frames);
  };
  for (size_t k = 0; k < whole; ++k) {
    MicrophonePacket packet;
    packet.planar_pcm.resize(kAudioPacketFrames * channels_);
    const size_t first = k * kAudioPacketFrames;
    for (size_t f = 0; f < kAudioPacketFrames; ++f) {
      for (size_t c = 0; c < channels_; ++c) {
        packet.planar_pcm[c * kAudioPacketFrames + f] =
            waiting_[(first + f) * channels_ + c];
      }
    }
    packet.first_sample = frame_time(first);
    if (k == 0 && lost_frames_) {
      packet.gap_duration = FramesDuration(lost_frames_);
      packet.gap_count = lost_events_;
      lost_frames_ = 0;
      lost_events_ = 0;
    }
    packets->push_back(std::move(packet));
  }
  const size_t used = whole * kAudioPacketFrames;
  if (used) {
    waiting_time_ = frame_time(used);
    waiting_.erase(waiting_.begin(), waiting_.begin() + used * channels_);
  }
  return AudioWriteResult::kAccepted;
}

void AudioPacketizer::SetMuted(bool muted) {
  muted_ = muted;
}

MicrophonePacketGap AudioPacketizer::pending_gap() const {
  return {FramesDuration(lost_frames_), lost_events_};
}

MicrophonePacketGap AudioPacketizer::TakePendingGap() {
  const auto gap = pending_gap();
  lost_frames_ = 0;
  lost_events_ = 0;
  return gap;
}

void AudioPacketizer::Lose(uint64_t frames) {
  if (!frames) {
    return;
  }
  lost_frames_ += frames;
  if (lost_events_ < std::numeric_limits<unsigned int>::max()) {
    ++lost_events_;
  }
}

}  // namespace alloy::capture
