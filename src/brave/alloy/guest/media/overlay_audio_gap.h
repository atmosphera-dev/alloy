// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_OVERLAY_AUDIO_GAP_H_
#define BRAVE_ALLOY_GUEST_MEDIA_OVERLAY_AUDIO_GAP_H_

#include <cstdint>

namespace alloy::reference {
// Owned by the test app; the guest never sees this fault. Its caller must
// serialize arming against intake and receipt publication.
class OverlayAudioGap {
 public:
  bool Arm(uint32_t packets) {
    if (!packets || remaining_) return false;
    remaining_ = packets;
    return true;
  }

  bool ShouldOmit() {
    if (!remaining_) return false;
    --remaining_;
    return true;
  }

 private:
  uint32_t remaining_ = 0;
};
}  // namespace alloy::reference

#endif  // BRAVE_ALLOY_GUEST_MEDIA_OVERLAY_AUDIO_GAP_H_
