// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_packet_queue.h"

#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

MicrophonePacket Numbered(int number) {
  return {std::vector<float>(480, number),
          base::TimeTicks() + base::Milliseconds(10 * number), {}, 0};
}

TEST(AudioPacketQueueTest, CapacityCountsTheInFlightPacket) {
  AudioPacketQueue queue(16);
  for (int i = 1; i <= 16; ++i) {
    EXPECT_TRUE(queue.Add(Numbered(i))) << i;
  }
  EXPECT_FALSE(queue.Add(Numbered(17)));
  EXPECT_EQ(0u, queue.free());

  auto first = queue.Send();
  ASSERT_TRUE(first);
  EXPECT_EQ(1.0f, first->planar_pcm.front());
  // In flight still holds its slot, and nothing else leaves until the reply.
  EXPECT_FALSE(queue.Add(Numbered(17)));
  EXPECT_FALSE(queue.Send());
  queue.Sent();
  EXPECT_EQ(1u, queue.free());
  EXPECT_TRUE(queue.Add(Numbered(17)));
}

TEST(AudioPacketQueueTest, PacketsLeaveInOrderAndWaitingCanBeTaken) {
  AudioPacketQueue queue(8);
  for (int i = 1; i <= 4; ++i) {
    ASSERT_TRUE(queue.Add(Numbered(i)));
  }
  std::vector<float> sent;
  for (int i = 0; i < 2; ++i) {
    auto packet = queue.Send();
    ASSERT_TRUE(packet);
    sent.push_back(packet->planar_pcm.front());
    queue.Sent();
  }
  EXPECT_EQ((std::vector<float>{1, 2}), sent);
  ASSERT_TRUE(queue.Send());
  const auto waiting = queue.TakeWaiting();
  ASSERT_EQ(1u, waiting.size());
  EXPECT_EQ(4.0f, waiting.front().planar_pcm.front());
  EXPECT_EQ(7u, queue.free());
}

}  // namespace
}  // namespace alloy::capture
