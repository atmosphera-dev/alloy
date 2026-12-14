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
  // The front itself holds nothing back: any whole write fits once a
  // consumer is attached.
  const size_t room =
      consumers_.empty() ? 0 : kMaxAudioWriteFrames / kAudioPacketFrames + 1;
  PlayoutDelivery delivery;
  const auto result = WritePlayoutPackets(packetizer_, channels_, interleaved,
                                          frames, audible, flags, room,
                                          &delivery);
  if (delivery.packets.empty()) {
    return result;
  }
  for (auto& [id, consumer] : consumers_) {
    if (consumer.free < delivery.packets.size()) {
      // This consumer misses the write; the others don't wait for it.
      consumer.gap = true;
      ++consumer.missed;
      continue;
    }
    consumer.free -= delivery.packets.size();
    PlayoutDelivery copy{false,
                         delivery.discontinuity || std::exchange(consumer.gap,
                                                                 false),
                         delivery.packets};
    // Posted under the lock, so concurrent writers' packets keep their order.
    consumer.sequence->PostTask(
        FROM_HERE,
        base::BindOnce(&PlayoutReferenceFront::DeliverToConsumer,
                       base::WrapRefCounted(this), id, consumer.deliver,
                       std::move(copy)));
  }
  return result;
}

void PlayoutReferenceFront::Reset() {
  base::AutoLock lock(lock_);
  if (ended_) {
    return;
  }
  packetizer_.emplace(channels_);
  for (auto& [id, consumer] : consumers_) {
    consumer.sequence->PostTask(
        FROM_HERE,
        base::BindOnce(&PlayoutReferenceFront::DeliverToConsumer,
                       base::WrapRefCounted(this), id, consumer.deliver,
                       PlayoutDelivery{.restart = true}));
  }
}

void PlayoutReferenceFront::DeliverToConsumer(ConsumerId id,
                                              Deliver deliver,
                                              PlayoutDelivery delivery) {
  {
    base::AutoLock lock(lock_);
    if (ended_ || !consumers_.contains(id)) {
      return;
    }
  }
  deliver.Run(std::move(delivery));
}

PlayoutReferenceFront::ConsumerId PlayoutReferenceFront::Attach(
    scoped_refptr<base::SequencedTaskRunner> sequence,
    Deliver deliver,
    base::OnceClosure ended) {
  base::AutoLock lock(lock_);
  if (ended_ || !sequence || !deliver) {
    return 0;
  }
  const ConsumerId id = ++next_consumer_;
  consumers_.emplace(id, Consumer{std::move(sequence), std::move(deliver),
                                  std::move(ended)});
  return id;
}

void PlayoutReferenceFront::Detach(ConsumerId consumer) {
  base::AutoLock lock(lock_);
  consumers_.erase(consumer);
}

void PlayoutReferenceFront::AddFreeSlots(ConsumerId consumer, size_t slots) {
  base::AutoLock lock(lock_);
  const auto found = consumers_.find(consumer);
  if (found != consumers_.end()) {
    DCHECK(found->second.sequence->RunsTasksInCurrentSequence());
    found->second.free += slots;
  }
}

void PlayoutReferenceFront::End() {
  base::AutoLock lock(lock_);
  if (std::exchange(ended_, true)) {
    return;
  }
  for (auto& [id, consumer] : consumers_) {
    if (consumer.ended) {
      consumer.sequence->PostTask(FROM_HERE, std::move(consumer.ended));
    }
  }
  consumers_.clear();
}

bool PlayoutReferenceFront::ended() const {
  base::AutoLock lock(lock_);
  return ended_;
}

uint64_t PlayoutReferenceFront::missed(ConsumerId consumer) const {
  base::AutoLock lock(lock_);
  const auto found = consumers_.find(consumer);
  return found == consumers_.end() ? 0 : found->second.missed;
}

}  // namespace alloy::capture
