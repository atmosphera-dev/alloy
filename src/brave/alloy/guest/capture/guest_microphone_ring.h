// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_

#include <array>
#include <cstdint>
#include <optional>

#include "base/files/scoped_file.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"
#include "brave/alloy/guest/media/session_clock.h"

namespace alloy::capture {

inline constexpr size_t kGuestMicrophoneSlots = 8;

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

// Confined to the app provider sequence. Slots are written once per commit
// and may be reused only after the matching receipt.
class GuestMicrophoneRing {
 public:
  GuestMicrophoneRing(guest::Owner owner, guest::media::ClockSample clock);
  ~GuestMicrophoneRing();
  GuestMicrophoneRing(const GuestMicrophoneRing&) = delete;
  GuestMicrophoneRing& operator=(const GuestMicrophoneRing&) = delete;

  bool Configure(int channels);
  base::ScopedFD DuplicateRing() const;
  std::optional<GuestMicrophoneCredit> Write(MicrophonePacket packet);
  bool Release(GuestMicrophoneCredit credit);
  void Retire();

 private:
  bool Publish(GuestMicrophoneWatermark next);
  void Drop(MicrophonePacketGap gap);

  const guest::Owner owner_;
  const guest::media::ClockSample clock_;
  base::ScopedFD fd_;
  GuestMicrophoneStorage* storage_ = nullptr;
  GuestMicrophoneWatermark committed_;
  MicrophonePacketGap pending_gap_;
  std::array<uint32_t, kGuestMicrophoneSlots> held_{};
  uint64_t last_time_ = 0;
  int channels_ = 0;
  bool retired_ = false;
};

// The browser only reads. Sample time is recovered from the exchange on the
// session clock; receipt time never replaces the app's capture timestamp.
class GuestMicrophoneReader {
 public:
  GuestMicrophoneReader(guest::Owner owner, int channels);
  ~GuestMicrophoneReader();
  GuestMicrophoneReader(const GuestMicrophoneReader&) = delete;
  GuestMicrophoneReader& operator=(const GuestMicrophoneReader&) = delete;

  bool Map(const base::ScopedFD& fd);
  std::optional<GuestMicrophoneWatermark> Snapshot();
  std::optional<MicrophonePacket> Read(GuestMicrophoneCredit credit,
                                       const guest::media::SessionClock& clock,
                                       GuestMicrophoneWatermark limit);
  bool mapped() const { return storage_ != nullptr; }
  bool invalid() const { return invalid_; }
  GuestMicrophoneWatermark received() const { return received_; }

 private:
  const guest::Owner owner_;
  const int channels_;
  const GuestMicrophoneStorage* storage_ = nullptr;
  GuestMicrophoneWatermark observed_;
  GuestMicrophoneWatermark received_;
  uint64_t last_time_ = 0;
  bool invalid_ = false;
};

}  // namespace alloy::capture
#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_MICROPHONE_RING_H_
