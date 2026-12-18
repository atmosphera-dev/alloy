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

size_t Slot(uint32_t index, size_t capacity) {
  return (index - 1) % capacity;
}

uint64_t EncodeWatermark(GuestMicrophoneWatermark value) {
  return (static_cast<uint64_t>(value.packets) << 32) | value.gaps;
}

GuestMicrophoneWatermark DecodeWatermark(uint64_t value) {
  return {static_cast<uint32_t>(value >> 32), static_cast<uint32_t>(value)};
}

bool ValidWatermark(GuestMicrophoneWatermark value,
                    GuestMicrophoneWatermark observed,
                    GuestMicrophoneWatermark received,
                    size_t capacity) {
  return value.packets >= observed.packets && value.gaps >= observed.gaps &&
         value.packets - received.packets <= capacity &&
         value.packets != kInvalidCount && value.gaps != kInvalidCount;
}
}  // namespace

// The shared header; |capacity| slot records follow it in the same mapping.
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

  SlotRecord& slot(size_t i) { return reinterpret_cast<SlotRecord*>(this + 1)[i]; }
  const SlotRecord& slot(size_t i) const {
    return reinterpret_cast<const SlotRecord*>(this + 1)[i];
  }
};
static_assert(sizeof(GuestMicrophoneStorage) %
                  alignof(GuestMicrophoneStorage::SlotRecord) == 0);

size_t GuestMicrophoneRingBytes(size_t capacity) {
  return sizeof(GuestMicrophoneStorage) +
         capacity * sizeof(GuestMicrophoneStorage::SlotRecord);
}

bool PackGuestMicrophoneCredit(GuestMicrophoneCredit credit, std::string* out) {
  return credit.index && credit.owner.view && credit.owner.document &&
         credit.owner.request && credit.owner.generation &&
         PackCaptureControl(credit.owner, {std::to_string(credit.index)}, out);
}

std::optional<GuestMicrophoneCredit> UnpackGuestMicrophoneCredit(
    const std::string& payload) {
  std::vector<std::string> fields;
  auto owner = UnpackCaptureControl(payload, 1, &fields);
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
    munmap(storage_, GuestMicrophoneRingBytes(held_.size()));
  }
}

bool GuestMicrophoneRing::Configure(int channels, size_t capacity) {
  base::AutoLock lock(lock_);
  if (storage_ || retired_ || !ValidChannels(channels) ||
      !IsValidAudioCapacity(capacity) || !clock_.generation) {
    return false;
  }
  const size_t bytes = GuestMicrophoneRingBytes(capacity);
  base::ScopedFD fd(memfd_create("alloy-microphone", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (!fd.is_valid() || ftruncate(fd.get(), bytes)) {
    return false;
  }
  void* map = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
  if (map == MAP_FAILED) {
    return false;
  }
  if (fcntl(fd.get(), F_ADD_SEALS, kSeals)) {
    munmap(map, bytes);
    return false;
  }
  // The fresh memfd is zero-filled, which is the slots' initial state.
  storage_ = new (map) GuestMicrophoneStorage();
  fd_ = std::move(fd);
  channels_ = channels;
  held_.assign(capacity, 0);
  return true;
}

base::ScopedFD GuestMicrophoneRing::DuplicateRing() const {
  return base::ScopedFD(fcntl(fd_.get(), F_DUPFD_CLOEXEC, 0));
}

bool GuestMicrophoneRing::Publish(GuestMicrophoneWatermark next) {
  storage_->commit.store(EncodeWatermark(next), std::memory_order_release);
  if (next.packets == kInvalidCount || next.gaps == kInvalidCount) {
    retired_ = true;
    return false;
  }
  committed_ = next;
  return true;
}

void GuestMicrophoneRing::AddWatermarkGaps(uint64_t count) {
  const uint64_t total = committed_.gaps + count;
  Publish({committed_.packets,
           static_cast<uint32_t>(std::min<uint64_t>(total, kInvalidCount))});
}

void GuestMicrophoneRing::Drop(MicrophonePacketGap gap) {
  pending_gap_.Accumulate(gap);
  pending_gap_.Accumulate({kPacketDuration, 1});
  AddWatermarkGaps((gap.IsValid() ? static_cast<uint64_t>(gap.count) : 0) + 1);
}

std::optional<GuestMicrophoneCredit> GuestMicrophoneRing::Write(
    MicrophonePacket packet) {
  base::AutoLock lock(lock_);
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
      packet.planar_pcm.size() != samples || held_[Slot(next, held_.size())]) {
    Drop(gap);
    return std::nullopt;
  }

  const uint64_t total = static_cast<uint64_t>(committed_.gaps) + gap.count;
  gap.Accumulate(std::exchange(pending_gap_, {}));
  auto& slot = storage_->slot(Slot(next, held_.size()));
  slot.index = next;
  slot.session_us = *session_us;
  slot.gap_us = gap.duration.InMicroseconds();
  slot.gaps = gap.count;
  std::ranges::copy(packet.planar_pcm, slot.pcm.begin());
  held_[Slot(next, held_.size())] = next;
  last_time_ = *session_us;
  if (!Publish({next, static_cast<uint32_t>(std::min<uint64_t>(total, kInvalidCount))})) {
    return std::nullopt;
  }
  return GuestMicrophoneCredit{owner_, next};
}

void GuestMicrophoneRing::CommitGap(MicrophonePacketGap gap) {
  if (RecordGap(gap)) {
    AttachRecordedGap(gap);
  }
}

bool GuestMicrophoneRing::RecordGap(MicrophonePacketGap gap) {
  base::AutoLock lock(lock_);
  if (retired_ || !storage_ || !gap.count || !gap.IsValid()) {
    return false;
  }
  AddWatermarkGaps(gap.count);
  return true;
}

void GuestMicrophoneRing::AttachRecordedGap(MicrophonePacketGap gap) {
  pending_gap_.Accumulate(gap);
}

void GuestMicrophoneRing::ResetTimeline() {
  last_time_ = 0;
}

size_t GuestMicrophoneRing::FreeSlots() const {
  base::AutoLock lock(lock_);
  if (retired_ || !storage_) {
    return 0;
  }
  size_t free = 0;
  while (free < held_.size() &&
         !held_[Slot(committed_.packets + 1 + static_cast<uint32_t>(free),
                     held_.size())]) {
    ++free;
  }
  return free;
}

bool GuestMicrophoneRing::Release(GuestMicrophoneCredit credit) {
  if (credit.owner != owner_ || !credit.index || held_.empty() ||
      held_[Slot(credit.index, held_.size())] != credit.index) {
    return false;
  }
  held_[Slot(credit.index, held_.size())] = 0;
  return true;
}

void GuestMicrophoneRing::Retire() {
  base::AutoLock lock(lock_);
  retired_ = true;
}

GuestMicrophoneReader::GuestMicrophoneReader(guest::Owner owner,
                                             int channels,
                                             size_t capacity)
    : owner_(owner), channels_(channels), capacity_(capacity) {}

GuestMicrophoneReader::~GuestMicrophoneReader() {
  if (storage_) {
    munmap(const_cast<GuestMicrophoneStorage*>(storage_),
           GuestMicrophoneRingBytes(capacity_));
  }
}

bool GuestMicrophoneReader::Map(const base::ScopedFD& fd) {
  if (storage_ || !ValidChannels(channels_) ||
      !IsValidAudioCapacity(capacity_) || !fd.is_valid()) {
    return false;
  }
  const size_t bytes = GuestMicrophoneRingBytes(capacity_);
  struct stat info;
  const int seals = fcntl(fd.get(), F_GET_SEALS);
  if (seals < 0 || (seals & kSeals) != kSeals || fstat(fd.get(), &info) ||
      !S_ISREG(info.st_mode) || static_cast<size_t>(info.st_size) != bytes) {
    return false;
  }
  const void* map = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd.get(), 0);
  if (map == MAP_FAILED) {
    return false;
  }
  storage_ = static_cast<const GuestMicrophoneStorage*>(map);
  // No packet can precede the mapping (the app gets slots only after it),
  // but loss the app saw before it can (Note (2), decision k): the next
  // Snapshot reads it like any later gap.
  if (DecodeWatermark(storage_->commit.load(std::memory_order_acquire)).packets) {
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
  if (!ValidWatermark(next, observed_, received_, capacity_)) {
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
  const auto& slot = storage_->slot(Slot(credit.index, capacity_));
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

void GuestMicrophoneReader::ResetTimeline() {
  last_time_ = 0;
}

GuestMicrophoneWatermark DrainGuestMicrophoneRing(
    guest::Owner owner,
    GuestMicrophoneReader& ring,
    const guest::media::SessionClock& clock) {
  if (ring.mapped() && !ring.invalid()) {
    if (const auto limit = ring.Snapshot()) {
      while (ring.received().packets < limit->packets) {
        if (!ring.Read({owner, ring.received().packets + 1}, clock, *limit)) {
          return ring.received();
        }
      }
      return *limit;  // Includes committed gaps with no following packet.
    }
  }
  return ring.received();
}

guest::ViewReferee::CaptureTerminal AudioStreamTerminal(
    guest::Owner owner,
    GuestMicrophoneReader& ring,
    const MicrophoneIngressAccounting& ingress,
    CaptureEndReason reason,
    const guest::media::SessionClock& clock) {
  const bool incomplete = reason == CaptureEndReason::kViewClosed ||
                          reason == CaptureEndReason::kDisconnected;
  const auto app = incomplete ? ring.received()
                              : DrainGuestMicrophoneRing(owner, ring, clock);
  return {owner, app.packets, app.gaps, ingress.dropped_packets,
          ingress.downstream_results_final, incomplete, ring.invalid()};
}

}  // namespace alloy::capture
