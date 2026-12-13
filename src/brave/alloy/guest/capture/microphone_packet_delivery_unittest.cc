// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/microphone_packet_delivery.h"

#include <vector>

#include "base/functional/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

TEST(MicrophonePacketDeliveryTest, RejectionsAndBusySlotPreserveGaps) {
  std::vector<MicrophoneRecordingEnd> ended;
  MicrophonePacketDelivery delivery(
      base::Milliseconds(10),
      base::BindOnce(
          [](std::vector<MicrophoneRecordingEnd>* ended,
             MicrophoneRecordingEnd end) { ended->push_back(end); },
          &ended));
  delivery.Begin({base::Milliseconds(20), 2});
  delivery.Drop({base::Milliseconds(10), 1});  // Browser slot occupied.
  delivery.Finish(false);  // Utility FULL.
  delivery.Begin({base::Milliseconds(10), 0});  // Invalid metadata.
  delivery.Finish(false);  // Utility REJECTED_INVALID.
  EXPECT_TRUE(ended.empty());

  auto gap = delivery.Begin({base::Milliseconds(10), 1});
  EXPECT_EQ(gap.duration, base::Milliseconds(70));
  EXPECT_EQ(gap.count, 7u);
  delivery.Finish(true);
  gap = delivery.Begin({});
  EXPECT_TRUE(gap.duration.is_zero());
  EXPECT_EQ(gap.count, 0u);

  // ENDED, recording-end and lost-service notifications take this same path;
  // the first one names the cause.
  delivery.End(MicrophoneRecordingEnd::kStreamClosed);
  delivery.End(MicrophoneRecordingEnd::kServiceLost);
  EXPECT_EQ(std::vector{MicrophoneRecordingEnd::kStreamClosed}, ended);
}

}  // namespace
}  // namespace alloy::capture
