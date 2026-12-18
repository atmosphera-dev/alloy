// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_stream_front.h"

#include <utility>

#include "base/functional/bind.h"

namespace alloy::capture {

AudioStreamFront::AudioStreamFront(
    scoped_refptr<base::SequencedTaskRunner> sequence,
    Deliver deliver)
    : sequence_(std::move(sequence)),
      deliver_(std::move(deliver)) {}

AudioStreamFront::~AudioStreamFront() = default;

AudioWriteResult AudioStreamFront::Write(const float* interleaved,
                                         size_t frames,
                                         base::TimeTicks first_sample,
                                         uint32_t frames_lost_before) {
  base::AutoLock lock(lock_);
  if (ended_) {
    return AudioWriteResult::kEnded;
  }
  if (!packetizer_) {
    return AudioWriteResult::kInvalid;  // Before Started.
  }
  std::vector<MicrophonePacket> packets;
  const auto result = packetizer_->Write(interleaved, frames, first_sample,
                                         frames_lost_before, free_, &packets,
                                         accepting_);
  free_ -= packets.size();
  const auto gap = PublishPendingGap();
  if (!packets.empty() || gap.count) {
    // Posted under the lock, so concurrent writers' packets keep their order.
    sequence_->PostTask(FROM_HERE,
                        base::BindOnce(deliver_, std::move(packets), gap));
  }
  return result;
}

MicrophonePacketGap AudioStreamFront::PublishPendingGap() {
  if (!publish_gap_ || !packetizer_) {
    return {};
  }
  const auto gap = packetizer_->TakePendingGap();
  if (gap.count) {
    publish_gap_.Run(gap);
  }
  return gap;
}

bool AudioStreamFront::ended() const {
  base::AutoLock lock(lock_);
  return ended_;
}

void AudioStreamFront::Start(int channels) {
  base::AutoLock lock(lock_);
  if (!packetizer_ && !ended_) {
    packetizer_.emplace(channels);
    packetizer_->SetMuted(muted_);
  }
}

void AudioStreamFront::SetGapPublisher(PublishGap publish_gap) {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  if (ended_) {
    return;
  }
  publish_gap_ = std::move(publish_gap);
  const auto gap = PublishPendingGap();
  if (gap.count) {
    sequence_->PostTask(
        FROM_HERE, base::BindOnce(deliver_, std::vector<MicrophonePacket>(), gap));
  }
}

void AudioStreamFront::AddFreeSlots(size_t slots) {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  if (slots > 0) {
    accepting_ = true;
  }
  free_ += slots;
}

void AudioStreamFront::SetMuted(bool muted) {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  muted_ = muted;
  if (packetizer_) {
    packetizer_->SetMuted(muted);
  }
}

MicrophonePacketGap AudioStreamFront::pending_gap() const {
  base::AutoLock lock(lock_);
  return packetizer_ ? packetizer_->pending_gap() : MicrophonePacketGap();
}

void AudioStreamFront::End() {
  DCHECK(sequence_->RunsTasksInCurrentSequence());
  base::AutoLock lock(lock_);
  ended_ = true;
  publish_gap_.Reset();
}

}  // namespace alloy::capture
