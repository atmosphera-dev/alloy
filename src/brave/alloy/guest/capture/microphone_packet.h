// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_H_

#include <cstddef>
#include <vector>

#include "base/time/time.h"

namespace alloy::capture {

// The audio capacity when the app names none, in 10 ms packets (v3 4.2).
inline constexpr size_t kDefaultAudioCapacity = 8;

// One planar 10 ms packet of microphone or display audio.
struct MicrophonePacket {
  std::vector<float> planar_pcm;
  // In the browser TimeTicks domain. The transport maps source time once, if
  // necessary; the broker never substitutes arrival time.
  base::TimeTicks first_sample;
  base::TimeDelta gap_duration;
  unsigned int gap_count = 0;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_H_
