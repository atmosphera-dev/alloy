// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_

#include <array>
#include <cstdint>
#include <cstddef>
#include <optional>
#include <vector>

#include "base/files/scoped_file.h"
#include "base/synchronization/lock.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/microphone_packet.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"
#include "brave/alloy/guest/media/session_clock.h"
#include "brave/alloy/guest/protocol/session.h"
#include "brave/alloy/guest/session/view_referee.h"

namespace alloy::capture {

// The memfd size of a ring with |capacity| packet slots (v3 4.2: 8-64).
size_t GuestMicrophoneRingBytes(size_t capacity);

struct GuestMicrophoneWatermark {
  uint32_t packets = 0;
  uint32_t gaps = 0;
  friend bool operator==(GuestMicrophoneWatermark,
                         GuestMicrophoneWatermark) = default;
};

// The control notice and receipt name exactly one credit, not a buffer handle.
struct GuestMicrophoneCredit {
  guest::Owner owner;
  uint32_t index;
};

bool PackGuestMicrophoneCredit(GuestMicrophoneCredit credit, std::string* out);
std::optional<GuestMicrophoneCredit> UnpackGuestMicrophoneCredit(
    const std::string& payload);

struct GuestMicrophoneStorage;

// Slots are written on the app provider sequence and may be reused only
// after the matching receipt. Any app writer can record a gap in the
// watermark before the provider sequence delivers it.
class GuestMicrophoneRing {
 public:
  GuestMicrophoneRing(guest::Owner owner, guest::media::ClockSample clock);
  ~GuestMicrophoneRing();
  GuestMicrophoneRing(const GuestMicrophoneRing&) = delete;
  GuestMicrophoneRing& operator=(const GuestMicrophoneRing&) = delete;

  // |capacity| is the stream's Started capacity (IsValidAudioCapacity).
  bool Configure(int channels, size_t capacity);
  base::ScopedFD DuplicateRing() const;
  std::optional<GuestMicrophoneCredit> Write(MicrophonePacket packet);
  // Loss the app detected before any packet carries it: published on the
  // watermark now (decision k), attached to the next packet's record.
  void CommitGap(MicrophonePacketGap gap);
  // Counts loss synchronously without modifying which packet carries it.
  bool RecordGap(MicrophonePacketGap gap);
  // The provider sequence attaches previously recorded loss in write order.
  void AttachRecordedGap(MicrophonePacketGap gap);
  // Playout reference only: starts a new timeline (e.g. after Reset or
  // discontinuity) so an earlier future audible timestamp is accepted.
  void ResetTimeline();
  // How many packets the next writes can commit in order before reaching a
  // slot the guest still holds; zero before Configure and after Retire.
  size_t FreeSlots() const;
  bool Release(GuestMicrophoneCredit credit);
  void Retire();

 private:
  bool Publish(GuestMicrophoneWatermark next) EXCLUSIVE_LOCKS_REQUIRED(lock_);
  void AddWatermarkGaps(uint64_t count) EXCLUSIVE_LOCKS_REQUIRED(lock_);
  void Drop(MicrophonePacketGap gap) EXCLUSIVE_LOCKS_REQUIRED(lock_);

  const guest::Owner owner_;
  const guest::media::ClockSample clock_;
  base::ScopedFD fd_;
  mutable base::Lock lock_;
  GuestMicrophoneStorage* storage_ = nullptr;
  GuestMicrophoneWatermark committed_ GUARDED_BY(lock_);
  MicrophonePacketGap pending_gap_;
  std::vector<uint32_t> held_;
  uint64_t last_time_ = 0;
  int channels_ = 0;
  bool retired_ GUARDED_BY(lock_) = false;
};

// The browser only reads. Sample time is recovered from the exchange on the
// session clock; receipt time never replaces the app's capture timestamp.
class GuestMicrophoneReader {
 public:
  GuestMicrophoneReader(guest::Owner owner, int channels, size_t capacity);
  ~GuestMicrophoneReader();
  GuestMicrophoneReader(const GuestMicrophoneReader&) = delete;
  GuestMicrophoneReader& operator=(const GuestMicrophoneReader&) = delete;

  bool Map(const base::ScopedFD& fd);
  std::optional<GuestMicrophoneWatermark> Snapshot();
  std::optional<MicrophonePacket> Read(GuestMicrophoneCredit credit,
                                       const guest::media::SessionClock& clock,
                                       GuestMicrophoneWatermark limit);
  // Playout reference only: ordered with the app's mark so a new timeline
  // after Reset or discontinuity accepts an earlier future audible timestamp.
  void ResetTimeline();
  bool mapped() const { return storage_ != nullptr; }
  bool invalid() const { return invalid_; }
  GuestMicrophoneWatermark received() const { return received_; }

 private:
  const guest::Owner owner_;
  const int channels_;
  const size_t capacity_;
  const GuestMicrophoneStorage* storage_ = nullptr;
  GuestMicrophoneWatermark observed_;
  GuestMicrophoneWatermark received_;
  uint64_t last_time_ = 0;
  bool invalid_ = false;
};

// Drains |ring| up to its current watermark on a clean stop (2A (k), (l)):
// the app's committed packets and gaps, read with |clock|.
GuestMicrophoneWatermark DrainGuestMicrophoneRing(
    guest::Owner owner,
    GuestMicrophoneReader& ring,
    const guest::media::SessionClock& clock);

// One audio stream's terminal record (2A (k), (o)). A clean end drains what
// the app committed by now; a closed or disconnected view counts only what
// was received and marks the record incomplete.
guest::ViewReferee::CaptureTerminal AudioStreamTerminal(
    guest::Owner owner,
    GuestMicrophoneReader& ring,
    const MicrophoneIngressAccounting& ingress,
    CaptureEndReason reason,
    const guest::media::SessionClock& clock);

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_
