// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include "base/functional/callback.h"
#include "base/time/time.h"

namespace alloy::capture {

struct MicrophoneIngressAccounting {
  uint64_t dropped_packets = 0;  // Does not include gaps attached by the app.
  bool downstream_results_final = true;
};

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
    sent_ = gap;
    return gap;
  }

  void Drop(MicrophonePacketGap gap) {
    if (retired_) return;
    ++dropped_packets_;
    pending_.Accumulate(gap);
    pending_.Accumulate({packet_duration_, 1});
  }

  void Finish(bool accepted) {
    if (retired_ || !sent_) return;
    if (!accepted) {
      Drop(*sent_);
    }
    sent_.reset();
  }

  MicrophoneIngressAccounting Accounting() const {
    return {dropped_packets_, !sent_};
  }

  void End() {
    retired_ = true;
    if (ended_) {
      auto ended = std::move(ended_);
      std::move(ended).Run();
    }
  }

 private:
  base::TimeDelta packet_duration_;
  base::OnceClosure ended_;
  MicrophonePacketGap pending_;
  std::optional<MicrophonePacketGap> sent_;
  uint64_t dropped_packets_ = 0;
  bool retired_ = false;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_MICROPHONE_PACKET_DELIVERY_H_
