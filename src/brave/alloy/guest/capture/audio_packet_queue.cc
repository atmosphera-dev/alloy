// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_packet_queue.h"

#include <utility>

namespace alloy::capture {

AudioPacketQueue::AudioPacketQueue(size_t capacity) : capacity_(capacity) {}
AudioPacketQueue::AudioPacketQueue(AudioPacketQueue&&) = default;
AudioPacketQueue& AudioPacketQueue::operator=(AudioPacketQueue&&) = default;
AudioPacketQueue::~AudioPacketQueue() = default;

bool AudioPacketQueue::Add(MicrophonePacket packet) {
  MicrophonePacketGap gap{packet.gap_duration, packet.gap_count};
  if (!free()) {
    DropTail(gap);
    return false;
  }
  if (gap.IsValid()) {
    gap.Accumulate(std::exchange(tail_gap_, {}));
    packet.gap_duration = gap.duration;
    packet.gap_count = gap.count;
  }
  waiting_.push_back(std::move(packet));
  return true;
}

void AudioPacketQueue::DropTail(MicrophonePacketGap gap) {
  ++dropped_packets_;
  tail_gap_.Accumulate(gap);
  tail_gap_.Accumulate({base::Milliseconds(10), 1});
}

std::optional<MicrophonePacket> AudioPacketQueue::Send() {
  if (in_flight_ || waiting_.empty()) {
    return std::nullopt;
  }
  in_flight_ = true;
  MicrophonePacket packet = std::move(waiting_.front());
  waiting_.pop_front();
  return packet;
}

void AudioPacketQueue::Sent() {
  in_flight_ = false;
}

std::deque<MicrophonePacket> AudioPacketQueue::TakeWaiting() {
  return std::exchange(waiting_, {});
}

size_t AudioPacketQueue::waiting() const {
  return waiting_.size();
}

size_t AudioPacketQueue::free() const {
  const size_t used = waiting_.size() + (in_flight_ ? 1 : 0);
  return used < capacity_ ? capacity_ - used : 0;
}

MicrophoneIngressAccounting SnapshotMicrophoneIngress(
    const MicrophonePacketDelivery& delivery,
    const AudioPacketQueue& queue) {
  auto accounting = delivery.Accounting();
  accounting.dropped_packets += queue.dropped_packets() + queue.waiting();
  return accounting;
}

}  // namespace alloy::capture
