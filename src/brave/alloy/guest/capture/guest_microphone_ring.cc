// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_ring.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <new>
#include <utility>

#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/native_audio_input.h"

namespace alloy::capture {
namespace {
constexpr int kSeals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE |
                       F_SEAL_SEAL;
constexpr auto kPacketDuration = base::Milliseconds(10);
constexpr uint32_t kInvalidCount = std::numeric_limits<uint32_t>::max();

bool ValidChannels(int channels) {
  return channels == 1 || channels == 2;
}

size_t Slot(uint32_t index) {
  return (index - 1) % kGuestMicrophoneSlots;
}

uint64_t EncodeWatermark(GuestMicrophoneWatermark value) {
  return (static_cast<uint64_t>(value.packets) << 32) | value.gaps;
}

GuestMicrophoneWatermark DecodeWatermark(uint64_t value) {
  return {static_cast<uint32_t>(value >> 32), static_cast<uint32_t>(value)};
}

bool ValidWatermark(GuestMicrophoneWatermark value,
                    GuestMicrophoneWatermark observed,
                    GuestMicrophoneWatermark received) {
  return value.packets >= observed.packets && value.gaps >= observed.gaps &&
         value.packets - received.packets <= kGuestMicrophoneSlots &&
         value.packets != kInvalidCount && value.gaps != kInvalidCount;
}
}  // namespace

struct GuestMicrophoneStorage {
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  std::atomic<uint64_t> commit{0};
  struct SlotRecord {
    uint32_t index = 0;
    uint32_t gaps = 0;
    uint64_t session_us = 0;
    int64_t gap_us = 0;
    std::array<float, 2 * kMicrophonePacketFrames> pcm{};
  };
  std::array<SlotRecord, kGuestMicrophoneSlots> slots;
};

bool PackGuestMicrophoneCredit(GuestMicrophoneCredit credit, std::string* out) {
  return credit.index && credit.owner.view && credit.owner.document &&
         credit.owner.request && credit.owner.generation &&
         PackMicrophoneControl(credit.owner, {std::to_string(credit.index)}, out);
}

std::optional<GuestMicrophoneCredit> UnpackGuestMicrophoneCredit(
    const std::string& payload) {
  std::vector<std::string> fields;
  auto owner = UnpackMicrophoneControl(payload, 1, &fields);
  unsigned index;
  if (!owner || !base::StringToUint(fields[4], &index) || !index) {
    return std::nullopt;
  }
  return GuestMicrophoneCredit{*owner, index};
}

GuestMicrophoneRing::GuestMicrophoneRing(guest::Owner owner,
                                         guest::media::ClockSample clock)
    : owner_(owner), clock_(clock) {}

GuestMicrophoneRing::~GuestMicrophoneRing() {
  if (storage_) {
    munmap(storage_, sizeof(*storage_));
  }
}

bool GuestMicrophoneRing::Configure(int channels) {
  if (storage_ || retired_ || !ValidChannels(channels) || !clock_.generation) {
    return false;
  }
  base::ScopedFD fd(memfd_create("alloy-microphone", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (!fd.is_valid() || ftruncate(fd.get(), sizeof(GuestMicrophoneStorage))) {
    return false;
  }
  void* map = mmap(nullptr, sizeof(GuestMicrophoneStorage), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd.get(), 0);
  if (map == MAP_FAILED) {
    return false;
  }
  if (fcntl(fd.get(), F_ADD_SEALS, kSeals)) {
    munmap(map, sizeof(GuestMicrophoneStorage));
    return false;
  }
  storage_ = new (map) GuestMicrophoneStorage();
  fd_ = std::move(fd);
  channels_ = channels;
  return true;
}

base::ScopedFD GuestMicrophoneRing::DuplicateRing() const {
  return base::ScopedFD(fcntl(fd_.get(), F_DUPFD_CLOEXEC, 0));
}

bool GuestMicrophoneRing::Publish(GuestMicrophoneWatermark next) {
  storage_->commit.store(EncodeWatermark(next), std::memory_order_release);
  if (next.packets == kInvalidCount || next.gaps == kInvalidCount) {
    Retire();
    return false;
  }
  committed_ = next;
  return true;
}

void GuestMicrophoneRing::Drop(MicrophonePacketGap gap) {
  pending_gap_.Accumulate(gap);
  pending_gap_.Accumulate({kPacketDuration, 1});
  const uint64_t total = static_cast<uint64_t>(committed_.gaps) +
                         (gap.IsValid() ? static_cast<uint64_t>(gap.count) : 0) + 1;
  Publish({committed_.packets, static_cast<uint32_t>(std::min<uint64_t>(total, kInvalidCount))});
}

std::optional<GuestMicrophoneCredit> GuestMicrophoneRing::Write(
    MicrophonePacket packet) {
  if (retired_ || !storage_) {
    return std::nullopt;
  }
  const auto app_us = packet.first_sample.since_origin().InMicroseconds();
  const auto session_us = app_us > 0 ? guest::media::MapAppTime(clock_, app_us)
                                     : std::nullopt;
  const size_t samples = channels_ * kMicrophonePacketFrames;
  const uint32_t next = committed_.packets + 1;
  MicrophonePacketGap gap{packet.gap_duration, packet.gap_count};
  if (!session_us || *session_us <= last_time_ || !gap.IsValid() ||
      packet.planar_pcm.size() != samples || held_[Slot(next)]) {
    Drop(gap);
    return std::nullopt;
  }

  const uint64_t total = static_cast<uint64_t>(committed_.gaps) + gap.count;
  gap.Accumulate(std::exchange(pending_gap_, {}));
  auto& slot = storage_->slots[Slot(next)];
  slot.index = next;
  slot.session_us = *session_us;
  slot.gap_us = gap.duration.InMicroseconds();
  slot.gaps = gap.count;
  std::ranges::copy(packet.planar_pcm, slot.pcm.begin());
  held_[Slot(next)] = next;
  last_time_ = *session_us;
  if (!Publish({next, static_cast<uint32_t>(std::min<uint64_t>(total, kInvalidCount))})) {
    return std::nullopt;
  }
  return GuestMicrophoneCredit{owner_, next};
}

bool GuestMicrophoneRing::Release(GuestMicrophoneCredit credit) {
  if (credit.owner != owner_ || !credit.index ||
      held_[Slot(credit.index)] != credit.index) {
    return false;
  }
  held_[Slot(credit.index)] = 0;
  return true;
}

void GuestMicrophoneRing::Retire() {
  retired_ = true;
}

GuestMicrophoneReader::GuestMicrophoneReader(guest::Owner owner, int channels)
    : owner_(owner), channels_(channels) {}

GuestMicrophoneReader::~GuestMicrophoneReader() {
  if (storage_) {
    munmap(const_cast<GuestMicrophoneStorage*>(storage_), sizeof(*storage_));
  }
}

bool GuestMicrophoneReader::Map(const base::ScopedFD& fd) {
  if (storage_ || !ValidChannels(channels_) || !fd.is_valid()) {
    return false;
  }
  struct stat info;
  const int seals = fcntl(fd.get(), F_GET_SEALS);
  if (seals < 0 || (seals & kSeals) != kSeals || fstat(fd.get(), &info) ||
      !S_ISREG(info.st_mode) || info.st_size != sizeof(GuestMicrophoneStorage)) {
    return false;
  }
  const void* map = mmap(nullptr, sizeof(GuestMicrophoneStorage), PROT_READ,
                         MAP_SHARED, fd.get(), 0);
  if (map == MAP_FAILED) {
    return false;
  }
  storage_ = static_cast<const GuestMicrophoneStorage*>(map);
  if (storage_->commit.load(std::memory_order_acquire) != 0) {
    invalid_ = true;
    return false;
  }
  return true;
}

std::optional<GuestMicrophoneWatermark> GuestMicrophoneReader::Snapshot() {
  if (invalid_ || !storage_) {
    return std::nullopt;
  }
  const auto next = DecodeWatermark(storage_->commit.load(std::memory_order_acquire));
  if (!ValidWatermark(next, observed_, received_)) {
    invalid_ = true;
    return std::nullopt;
  }
  observed_ = next;
  return next;
}

std::optional<MicrophonePacket> GuestMicrophoneReader::Read(
    GuestMicrophoneCredit credit,
    const guest::media::SessionClock& clock,
    GuestMicrophoneWatermark limit) {
  if (invalid_ || !storage_ || credit.owner != owner_ ||
      credit.index != received_.packets + 1 || credit.index > limit.packets ||
      limit.packets > observed_.packets || limit.gaps > observed_.gaps) {
    return std::nullopt;
  }
  const auto& slot = storage_->slots[Slot(credit.index)];
  const uint64_t session_us = slot.session_us;
  const auto time = clock.ToTimeTicks(session_us);
  const MicrophonePacketGap gap{base::Microseconds(slot.gap_us), slot.gaps};
  if (slot.index != credit.index || !time || session_us <= last_time_ ||
      !gap.IsValid() || limit.gaps < received_.gaps ||
      gap.count > limit.gaps - received_.gaps) {
    invalid_ = true;
    return std::nullopt;
  }
  MicrophonePacket packet{std::vector<float>(slot.pcm.begin(), slot.pcm.begin() +
                                                               channels_ * kMicrophonePacketFrames),
                           *time, gap.duration, gap.count};
  received_ = {credit.index, received_.gaps + gap.count};
  last_time_ = session_us;
  return packet;
}

}  // namespace alloy::capture
