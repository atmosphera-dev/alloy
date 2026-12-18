// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKET_QUEUE_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKET_QUEUE_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

#include "brave/alloy/guest/capture/microphone_packet.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"

namespace alloy::capture {

// The browser's bounded ingress for one audio stream (v3 section 4, row 2):
// up to |capacity| packets, counting the one in flight to the AudioService.
// Packets leave in order, one at a time; the utility's reply frees the slot.
class AudioPacketQueue {
 public:
  explicit AudioPacketQueue(size_t capacity);
  AudioPacketQueue(AudioPacketQueue&&);
  AudioPacketQueue& operator=(AudioPacketQueue&&);
  ~AudioPacketQueue();

  // False when every slot is taken. Lost tail packets become a gap before the
  // next packet admitted to the queue.
  bool Add(MicrophonePacket packet);
  void DropTail(MicrophonePacketGap gap);
  // The oldest waiting packet, if none is in flight; it's then in flight.
  std::optional<MicrophonePacket> Send();
  // The in-flight packet's reply arrived.
  void Sent();
  // Removes and returns the waiting packets (not the one in flight).
  std::deque<MicrophonePacket> TakeWaiting();
  size_t waiting() const;
  size_t free() const;
  uint64_t dropped_packets() const { return dropped_packets_; }

 private:
  size_t capacity_;
  std::deque<MicrophonePacket> waiting_;
  MicrophonePacketGap tail_gap_;
  uint64_t dropped_packets_ = 0;
  bool in_flight_ = false;
};

// Snapshot of browser ingress accounting including packets still waiting in
// |queue| (which an explicit Revoke will discard without reaching the utility),
// without double-counting once TakeWaiting() has already drained them.
MicrophoneIngressAccounting SnapshotMicrophoneIngress(
    const MicrophonePacketDelivery& delivery,
    const AudioPacketQueue& queue);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_AUDIO_PACKET_QUEUE_H_
