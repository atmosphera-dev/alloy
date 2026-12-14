// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_playout_reference.h"

#include <utility>
#include <vector>

#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/guest_capture_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"

namespace alloy::capture {

guest::Owner PlayoutReferenceOwner(uint64_t serial) {
  return {serial, serial, serial, serial};
}

std::optional<uint64_t> PlayoutReferenceSerial(const guest::Owner& owner) {
  if (!owner.view || owner != PlayoutReferenceOwner(owner.view)) {
    return std::nullopt;
  }
  return owner.view;
}

bool PackPlayoutReferenceMark(uint64_t serial, bool restart, std::string* out) {
  return serial &&
         PackCaptureControl(PlayoutReferenceOwner(serial),
                            {restart ? "restart" : "discontinuity"}, out);
}

std::optional<std::pair<uint64_t, bool>> UnpackPlayoutReferenceMark(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 1, &fields);
  const auto serial = owner ? PlayoutReferenceSerial(*owner) : std::nullopt;
  if (!serial || (fields[4] != "restart" && fields[4] != "discontinuity")) {
    return std::nullopt;
  }
  return std::pair(*serial, fields[4] == "restart");
}

bool PackPlayoutReferenceDetach(uint64_t serial, std::string* out) {
  return serial && PackCaptureControl(PlayoutReferenceOwner(serial), {}, out);
}

std::optional<uint64_t> UnpackPlayoutReferenceDetach(
    const std::string& payload) {
  std::vector<std::string> fields;
  const auto owner = UnpackCaptureControl(payload, 0, &fields);
  return owner ? PlayoutReferenceSerial(*owner) : std::nullopt;
}

GuestPlayoutReferenceHost::GuestPlayoutReferenceHost(
    std::shared_ptr<const guest::media::SessionClock> clock,
    Hooks hooks)
    : clock_(std::move(clock)), hooks_(std::move(hooks)) {}

GuestPlayoutReferenceHost::~GuestPlayoutReferenceHost() {
  End();
}

bool GuestPlayoutReferenceHost::Attach(const std::string& payload,
                                       const base::ScopedFD& fd) {
  const auto ring = UnpackDisplayAudioRing(payload);
  const auto serial =
      ring ? PlayoutReferenceSerial(ring->first) : std::nullopt;
  if (!serial || !IsValidAudioStartSettings(ring->second) ||
      *serial <= this->serial()) {
    return false;
  }
  auto reader = std::make_unique<GuestMicrophoneReader>(
      ring->first, ring->second.channels, ring->second.capacity);
  if (!reader->Map(fd)) {
    return false;
  }
  // A new attachment replaces the earlier one, which ends once.
  End();
  auto reference = hooks_.create(ring->second.channels);
  if (!reference) {
    return false;
  }
  if (!hooks_.use(reference)) {
    reference->End();
    return false;
  }
  attachment_.emplace(Attachment{*serial, std::move(reader),
                                 std::move(reference)});
  return true;
}

bool GuestPlayoutReferenceHost::Packet(const std::string& payload,
                                       std::string* receipt) {
  const auto credit = UnpackGuestMicrophoneCredit(payload);
  if (!attachment_ || !credit ||
      credit->owner != PlayoutReferenceOwner(attachment_->serial)) {
    return false;
  }
  auto& ring = *attachment_->ring;
  const auto limit = ring.Snapshot();
  auto packet = limit ? ring.Read(*credit, *clock_, *limit) : std::nullopt;
  if (ring.invalid()) {
    // 2A (l): the app broke the ring's contract; the reference ends.
    End();
    return false;
  }
  if (!packet || !PackGuestMicrophoneCredit(*credit, receipt)) {
    return false;
  }
  PlayoutDelivery delivery;
  delivery.discontinuity =
      std::exchange(attachment_->discontinuity, false) || packet->gap_count;
  delivery.packets.push_back(std::move(*packet));
  attachment_->reference->Deliver(std::move(delivery));
  return true;
}

bool GuestPlayoutReferenceHost::Mark(const std::string& payload) {
  const auto mark = UnpackPlayoutReferenceMark(payload);
  if (!attachment_ || !mark || mark->first != attachment_->serial) {
    return false;
  }
  attachment_->ring->ResetTimeline();
  if (mark->second) {
    attachment_->discontinuity = false;
    attachment_->reference->Deliver({.restart = true});
  } else {
    attachment_->discontinuity = true;
  }
  return true;
}

bool GuestPlayoutReferenceHost::Detach(const std::string& payload) {
  const auto serial = UnpackPlayoutReferenceDetach(payload);
  if (!attachment_ || !serial || *serial != attachment_->serial) {
    return false;
  }
  End();
  return true;
}

void GuestPlayoutReferenceHost::Retire() {
  End();
}

void GuestPlayoutReferenceHost::End() {
  if (!attachment_) {
    return;
  }
  auto attachment = std::move(*attachment_);
  attachment_.reset();
  ++detached_;
  // v3 section 5: without the app's reference the view has none.
  hooks_.use(nullptr);
  attachment.reference->End();
}

}  // namespace alloy::capture
