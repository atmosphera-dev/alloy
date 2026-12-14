// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_PLAYOUT_REFERENCE_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_PLAYOUT_REFERENCE_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "base/files/scoped_file.h"
#include "base/memory/scoped_refptr.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/capture/playout_reference.h"
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/extensions.h"

namespace alloy::capture {

// App -> guest, for one guest binding's playout reference (v3 section 5).
// All are view-scoped (IsViewScopedCall): they belong to the binding, not
// to a document. The binding's sealed ring travels once with
// kPlayoutReferenceRing (the display audio ring payload: channels and
// capacity); each packet names one ring credit; marks and the detach come
// in order on the same lane.
inline constexpr auto& kPlayoutReferenceRing =
    guest::kPlayoutReferenceRingOperation;
inline constexpr auto& kPlayoutReferencePacket =
    guest::kPlayoutReferencePacketOperation;
inline constexpr auto& kPlayoutReferenceMark =
    guest::kPlayoutReferenceMarkOperation;
inline constexpr auto& kPlayoutReferenceDetach =
    guest::kPlayoutReferenceDetachOperation;

// The ring capacity of a binding's reference, in 10 ms packets.
inline constexpr size_t kPlayoutReferenceRingCapacity = 32;

// A reference ring's owner names one attachment of a reference to a binding
// (|serial|, never 0). Ring credits need every field set, so each holds it.
guest::Owner PlayoutReferenceOwner(uint64_t serial);
// The serial of a reference owner; nullopt for any other owner.
std::optional<uint64_t> PlayoutReferenceSerial(const guest::Owner& owner);

// kPlayoutReferenceMark: a discontinuity before the next packet, or with
// |restart| the app's Reset().
bool PackPlayoutReferenceMark(uint64_t serial, bool restart, std::string* out);
std::optional<std::pair<uint64_t, bool>> UnpackPlayoutReferenceMark(
    const std::string& payload);
// kPlayoutReferenceDetach: the attachment ends.
bool PackPlayoutReferenceDetach(uint64_t serial, std::string* out);
std::optional<uint64_t> UnpackPlayoutReferenceDetach(const std::string& payload);

// The guest browser's half: at most one attachment per view. It maps the
// app's ring read-only and feeds a PlayoutReference to the view's
// AudioService (the regular views' path from there on): the view's Alloy
// inputs listen to it. A detach, a new attachment, the view's unbind or its
// close switch the view back to no reference, once.
class GuestPlayoutReferenceHost {
 public:
  struct Hooks {
    // A reference feeding the view's AudioService, or null.
    std::function<scoped_refptr<PlayoutReference>(int channels)> create;
    // Sets the view's microphone binding's reference; null clears it. False
    // when the view has no microphone binding.
    std::function<bool(scoped_refptr<PlayoutReference>)> use;
  };

  GuestPlayoutReferenceHost(
      std::shared_ptr<const guest::media::SessionClock> clock,
      Hooks hooks);
  ~GuestPlayoutReferenceHost();
  GuestPlayoutReferenceHost(const GuestPlayoutReferenceHost&) = delete;
  GuestPlayoutReferenceHost& operator=(const GuestPlayoutReferenceHost&) =
      delete;

  // kPlayoutReferenceRing with its sealed ring. Replaces an earlier
  // attachment.
  bool Attach(const std::string& payload, const base::ScopedFD& fd);
  // kPlayoutReferencePacket: copies the named packet into the reference;
  // |receipt| is the credit, returned once the copy is done.
  bool Packet(const std::string& payload, std::string* receipt);
  bool Mark(const std::string& payload);
  bool Detach(const std::string& payload);
  // The view's capture unbinds or closes: the attachment ends, if any.
  void Retire();

  // The current attachment's serial, or 0.
  uint64_t serial() const { return attachment_ ? attachment_->serial : 0; }
  // Attachments ended so far (each ends once).
  uint64_t detached() const { return detached_; }

 private:
  struct Attachment {
    uint64_t serial;
    std::unique_ptr<GuestMicrophoneReader> ring;
    scoped_refptr<PlayoutReference> reference;
    bool discontinuity = false;
  };
  void End();

  const std::shared_ptr<const guest::media::SessionClock> clock_;
  const Hooks hooks_;
  std::optional<Attachment> attachment_;
  uint64_t detached_ = 0;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_PLAYOUT_REFERENCE_H_
