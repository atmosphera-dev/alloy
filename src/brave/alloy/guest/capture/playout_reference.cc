// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/playout_reference.h"

#include <utility>
#include <vector>

#include "base/check.h"

namespace alloy::capture {

AudioWriteResult WritePlayoutPackets(std::optional<AudioPacketizer>& packetizer,
                                     int channels,
                                     const float* interleaved,
                                     size_t frames,
                                     base::TimeTicks audible,
                                     uint32_t flags,
                                     size_t free_slots,
                                     std::vector<MicrophonePacket>* packets) {
  if (flags & ~PlayoutReference::kDiscontinuity) {
    return AudioWriteResult::kInvalid;
  }
  if ((flags & PlayoutReference::kDiscontinuity) || !packetizer) {
    packetizer.emplace(channels);
  }
  return packetizer->Write(interleaved, frames, audible, 0, free_slots,
                           packets);
}

scoped_refptr<PlayoutReference> PlayoutReference::Create(
    int channels,
    std::unique_ptr<PlayoutReferenceTransport> transport) {
  if ((channels != 1 && channels != 2) || !transport) {
    return nullptr;
  }
  return base::WrapRefCounted(
      new PlayoutReference(channels, std::move(transport)));
}

PlayoutReference::PlayoutReference(
    int channels,
    std::unique_ptr<PlayoutReferenceTransport> transport)
    : channels_(channels),
      transport_(std::move(transport)),
      packetizer_(std::in_place, channels) {
  transport_->Register(id_, channels_);
}

PlayoutReference::~PlayoutReference() {
  End();
}

AudioWriteResult PlayoutReference::Write(const float* interleaved,
                                         size_t frames,
                                         base::TimeTicks audible,
                                         uint32_t flags) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!transport_) {
    return AudioWriteResult::kEnded;
  }
  std::vector<MicrophonePacket> packets;
  const auto result =
      WritePlayoutPackets(packetizer_, channels_, interleaved, frames, audible,
                          flags, transport_->FreeSlots(id_), &packets);
  Deliver(std::move(packets));
  return result;
}

void PlayoutReference::Deliver(std::vector<MicrophonePacket> packets) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!transport_) {
    return;
  }
  for (auto& packet : packets) {
    transport_->Push(id_, std::move(packet));
  }
}

size_t PlayoutReference::FreeSlots() const {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  return transport_ ? transport_->FreeSlots(id_) : 0;
}

void PlayoutReference::ObserveFreed(base::RepeatingClosure freed) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (transport_) {
    transport_->ObserveFreed(std::move(freed));
  }
}

void PlayoutReference::Reset() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (transport_) {
    packetizer_.emplace(channels_);
  }
}

void PlayoutReference::End() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (auto transport = std::move(transport_)) {
    transport->Revoke(id_);
  }
}

}  // namespace alloy::capture
