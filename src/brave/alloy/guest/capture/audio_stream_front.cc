// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_stream_front.h"

#include <utility>

#include "base/functional/bind.h"

namespace alloy::capture {

AudioStreamFront::AudioStreamFront(
    scoped_refptr<base::SequencedTaskRunner> sequence,
    Deliver deliver,
    bool publish_gaps)
    : sequence_(std::move(sequence)),
      deliver_(std::move(deliver)),
      publish_gaps_(publish_gaps) {}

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
  const auto gap =
      publish_gaps_ ? packetizer_->TakePendingGap() : MicrophonePacketGap();
  if (!packets.empty() || gap.count) {
    // Posted under the lock, so concurrent writers' packets keep their order.
    sequence_->PostTask(FROM_HERE,
                        base::BindOnce(deliver_, std::move(packets), gap));
  }
  return result;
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
}

}  // namespace alloy::capture
