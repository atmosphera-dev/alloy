// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_

#include <algorithm>
#include <limits>
#include <utility>

#include "base/functional/callback.h"
#include "base/time/time.h"

namespace alloy::capture {

struct MicrophonePacketGap {
  base::TimeDelta duration;
  unsigned int count = 0;

  bool IsValid() const {
    return !duration.is_negative() && !duration.is_max() &&
           (duration.is_zero() == (count == 0));
  }

  void Accumulate(MicrophonePacketGap gap) {
    if (gap.IsValid()) {
      duration = std::min(duration + gap.duration, base::TimeDelta::FiniteMax());
      count += std::min(gap.count, std::numeric_limits<unsigned int>::max() -
                                       count);
    }
  }
};

// The browser owns gaps for packets lost before utility admission. After
// admission, Chromium accounts for any downstream loss.
class MicrophonePacketDelivery {
 public:
  MicrophonePacketDelivery(base::TimeDelta packet_duration,
                           base::OnceClosure ended)
      : packet_duration_(packet_duration), ended_(std::move(ended)) {}

  MicrophonePacketGap Begin(MicrophonePacketGap gap) {
    if (gap.IsValid()) {
      gap.Accumulate(std::exchange(pending_, {}));
    }
    return sent_ = gap;
  }

  void Drop(MicrophonePacketGap gap) {
    pending_.Accumulate(gap);
    pending_.Accumulate({packet_duration_, 1});
  }

  void Finish(bool accepted) {
    if (!accepted) {
      Drop(sent_);
    }
    sent_ = {};
  }

  void End() {
    if (ended_) {
      auto ended = std::move(ended_);
      std::move(ended).Run();
    }
  }

 private:
  base::TimeDelta packet_duration_;
  base::OnceClosure ended_;
  MicrophonePacketGap pending_;
  MicrophonePacketGap sent_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_
