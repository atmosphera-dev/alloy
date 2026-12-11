// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_READBACK_ORDER_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_READBACK_ORDER_H_

#include <climits>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace alloy::reference {

struct ReadbackLayout { size_t pitch, extent; };

inline std::optional<ReadbackLayout> CachedReadbackLayout(int width, int height, uint32_t page) {
  constexpr uint64_t kPitchAlignment = 64;
  if (width <= 0 || height <= 0 || !page || (page & (page - 1))) return {};
  const auto pitch = (uint64_t(width) * 4 + kPitchAlignment - 1) & ~(kPitchAlignment - 1);
  if (pitch > INT_MAX) return {};
  const auto extent = (pitch * height + page - 1) & ~(uint64_t(page) - 1);
  if (extent > SIZE_MAX) return {};
  return ReadbackLayout{size_t(pitch), size_t(extent)};
}

// One producer and one FIFO consumer, both under the Player queue lock.
// Taking a job for completion does not release its staging slot.
class ReadbackSlots {
 public:
  static constexpr size_t kCapacity = 2;
  bool CanReserve() const { return in_flight_ < kCapacity; }
  size_t InFlight() const { return in_flight_; }
  std::optional<size_t> Reserve() {
    if (!CanReserve()) return {};
    return (oldest_ + in_flight_++) % kCapacity;
  }
  std::optional<size_t> ReleaseOldest() {
    if (!in_flight_) return {};
    const auto slot = oldest_;
    oldest_ = (oldest_ + 1) % kCapacity;
    --in_flight_;
    return slot;
  }
 private:
  size_t oldest_ = 0, in_flight_ = 0;
};

enum class ReadbackSubmission { kFailed, kFenceOnly, kPixels };

// Once a blit is attempted, even an error must submit a completion fence.
// If that fence cannot be registered, retain a separate source lease until
// the producer closes. Never map on any uncertain completion path.
template <typename Operations>
ReadbackSubmission SubmitReadbackInOrder(Operations& ops) {
  if (!ops.WaitAcquire()) return ReadbackSubmission::kFailed;
  const bool blitted = ops.Blit();
  if (!ops.ExportAndRegisterFence()) {
    ops.QuarantineSource();
    return ReadbackSubmission::kFailed;
  }
  return blitted ? ReadbackSubmission::kPixels : ReadbackSubmission::kFenceOnly;
}

template <typename Operations>
bool CompleteReadbackInOrder(Operations& ops, ReadbackSubmission submission) {
  if (submission == ReadbackSubmission::kFailed || !ops.WaitRelease() ||
      submission != ReadbackSubmission::kPixels || !ops.BeginCpuRead()) return false;
  const bool copied = ops.CopyRows();
  const bool ended = ops.EndCpuRead();
  return copied && ended;
}

}  // namespace alloy::reference
#endif
