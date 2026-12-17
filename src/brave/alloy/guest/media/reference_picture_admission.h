// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_ADMISSION_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_ADMISSION_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>

namespace alloy::reference {

// The reference consumer negotiates this many picture leases with the engine.
inline constexpr uint32_t kReferencePicturePoolSlots = 16;

// Called under the player lock. A recorder slot counts both pending readbacks
// and CPU snapshots waiting for the encoder.
class PictureAdmission {
 public:
  struct Decision { bool display, readback, record; };
  // Allow a full pool's worth of arrivals before either worker has run.
  // Pending GPU jobs retain engine leases; ready recorder snapshots do not.
  static constexpr size_t kRecorderCapacity = kReferencePicturePoolSlots;
  static constexpr size_t kReadbackCapacity = kReferencePicturePoolSlots;

  Decision AdmitPicture(bool needs_readback) {
    // Presentation owns an independent lease. An overflow loses recorder
    // bytes and decoded evidence, not the ability to present the picture.
    if (needs_readback && readbacks_ == kReadbackCapacity) return {true, false, false};
    if (needs_readback) ++readbacks_;
    const bool record = recorder_queued_ < kRecorderCapacity;
    if (record) ++recorder_queued_;
    return {true, needs_readback, record};
  }

  void ReadbackFinished() { --readbacks_; }
  void RecorderDequeued() { --recorder_queued_; }

 private:
  size_t readbacks_ = 0;
  size_t recorder_queued_ = 0;
};

// Accessed under the player lock, within PictureAdmission's recorder credits.
template <typename Picture>
class RecorderPictureQueue {
 public:
  using PicturePtr = std::shared_ptr<const Picture>;
  using Slot = std::shared_ptr<PicturePtr>;

  // Place a recorder credit in ingress order, not in readback finish order.
  Slot Reserve() {
    auto slot = std::make_shared<PicturePtr>();
    pictures_.push_back(slot);
    return slot;
  }

  void Complete(const Slot& slot, PicturePtr picture) {
    *slot = std::move(picture);
  }

  bool HasReadyPicture() const { return !pictures_.empty() && *pictures_.front(); }

  PicturePtr TakeReadyPicture() {
    auto picture = std::move(*pictures_.front());
    pictures_.pop_front();
    return picture;
  }

 private:
  std::deque<Slot> pictures_;
};

}  // namespace alloy::reference
#endif
