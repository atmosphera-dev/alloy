// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_ADMISSION_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PICTURE_ADMISSION_H_

#include <cstddef>

namespace alloy::reference {

// Called under the player lock. A recorder slot counts both pending readbacks
// and CPU snapshots waiting for the encoder.
class PictureAdmission {
 public:
  struct Decision { bool display, readback, record; };
  static constexpr size_t kRecorderCapacity = 8;
  // Keep the existing upper bound on native leases held by the readback
  // lane, including its current job. Encoder backlog holds CPU data only.
  static constexpr size_t kReadbackCapacity = 8;

  Decision AdmitPicture(bool needs_readback) {
    // Never offer the presenter a native frame whose identity cannot be
    // resolved. Recorder saturation alone does not prevent that resolution.
    if (needs_readback && readbacks_ == kReadbackCapacity) return {};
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

}  // namespace alloy::reference
#endif
