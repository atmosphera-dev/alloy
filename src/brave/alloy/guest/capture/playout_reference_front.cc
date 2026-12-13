// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/playout_reference_front.h"

#include <utility>

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/playout_reference.h"

namespace alloy::capture {

scoped_refptr<PlayoutReferenceFront> PlayoutReferenceFront::Create(
    int sample_rate,
    int channels) {
  if (sample_rate != kAudioSampleRate || (channels != 1 && channels != 2)) {
    return nullptr;
  }
  return base::WrapRefCounted(new PlayoutReferenceFront(channels));
}

PlayoutReferenceFront::PlayoutReferenceFront(int channels)
    : channels_(channels) {}

PlayoutReferenceFront::~PlayoutReferenceFront() = default;

AudioWriteResult PlayoutReferenceFront::Write(const float* interleaved,
                                              size_t frames,
                                              base::TimeTicks audible,
                                              uint32_t flags) {
  base::AutoLock lock(lock_);
  if (ended_) {
    return AudioWriteResult::kEnded;
  }
  PlayoutDelivery delivery;
  const auto result = WritePlayoutPackets(packetizer_, channels_, interleaved,
                                          frames, audible, flags, free_,
                                          &delivery);
  free_ -= delivery.packets.size();
  if (!delivery.packets.empty()) {
    // Posted under the lock, so concurrent writers' packets keep their order.
    sequence_->PostTask(FROM_HERE,
                        base::BindOnce(deliver_, std::move(delivery)));
  }
  return result;
}

void PlayoutReferenceFront::Reset() {
  base::AutoLock lock(lock_);
  if (!ended_) {
    packetizer_.emplace(channels_);
    if (sequence_) {
      sequence_->PostTask(FROM_HERE, base::BindOnce(deliver_, PlayoutDelivery{
                                                                  .restart = true}));
    }
  }
}

bool PlayoutReferenceFront::Attach(
    scoped_refptr<base::SequencedTaskRunner> sequence,
    Deliver deliver) {
  base::AutoLock lock(lock_);
  if (ended_ || sequence_ || !sequence || !deliver) {
    return false;
  }
  sequence_ = std::move(sequence);
  deliver_ = std::move(deliver);
  return true;
}

void PlayoutReferenceFront::AddFreeSlots(size_t slots) {
  base::AutoLock lock(lock_);
  DCHECK(sequence_ && sequence_->RunsTasksInCurrentSequence());
  free_ += slots;
}

void PlayoutReferenceFront::End() {
  base::AutoLock lock(lock_);
  ended_ = true;
}

bool PlayoutReferenceFront::ended() const {
  base::AutoLock lock(lock_);
  return ended_;
}

}  // namespace alloy::capture
