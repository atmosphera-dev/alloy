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

TEST(AudioPacketQueueTest, FullLossFollowsPacketsAlreadyQueued) {
  MicrophonePacketDelivery delivery(base::Milliseconds(10), {});
  AudioPacketQueue queue(2);
  ASSERT_TRUE(queue.Add(Numbered(1)));
  ASSERT_TRUE(queue.Add(Numbered(2)));
  ASSERT_TRUE(queue.Send());
  delivery.Begin({});
  auto lost = Numbered(3);
  lost.gap_duration = base::Milliseconds(4);
  lost.gap_count = 1;
  EXPECT_FALSE(queue.Add(std::move(lost)));
  EXPECT_EQ(2u, SnapshotMicrophoneIngress(delivery, queue).dropped_packets);

  queue.Sent();
  delivery.Finish(false);  // A head delivery failure precedes packet 2.
  auto second = queue.Send();
  ASSERT_TRUE(second);
  EXPECT_EQ(2.0f, second->planar_pcm.front());
  const auto earlier = delivery.Begin({second->gap_duration, second->gap_count});
  EXPECT_EQ(1u, earlier.count);
  EXPECT_EQ(base::Milliseconds(10), earlier.duration);
  ASSERT_TRUE(queue.Add(Numbered(4)));
  queue.Sent();
  delivery.Finish(true);

  auto fourth = queue.Send();
  ASSERT_TRUE(fourth);
  EXPECT_EQ(4.0f, fourth->planar_pcm.front());
  const auto later = delivery.Begin({fourth->gap_duration, fourth->gap_count});
  EXPECT_EQ(2u, later.count);
  EXPECT_EQ(base::Milliseconds(14), later.duration);
  EXPECT_EQ(2u, SnapshotMicrophoneIngress(delivery, queue).dropped_packets);
}

TEST(AudioPacketQueueTest, SnapshotCountsWaitingPacketsWithoutDoubleCounting) {
  MicrophonePacketDelivery delivery(base::Milliseconds(10), {});
  AudioPacketQueue queue(8);
  ASSERT_TRUE(queue.Add(Numbered(1)));
  ASSERT_TRUE(queue.Add(Numbered(2)));
  ASSERT_TRUE(queue.Add(Numbered(3)));
  ASSERT_TRUE(queue.Send());
  delivery.Begin({});
  // 1 in flight (non-final), 2 waiting in queue.
  auto snap = SnapshotMicrophoneIngress(delivery, queue);
  EXPECT_EQ(2u, snap.dropped_packets);
  EXPECT_FALSE(snap.downstream_results_final);
  // After End() drains waiting into delivery, Snapshot does not double-count.
  for (const auto& packet : queue.TakeWaiting()) {
    delivery.Drop({packet.gap_duration, packet.gap_count});
  }
  auto after = SnapshotMicrophoneIngress(delivery, queue);
  EXPECT_EQ(2u, after.dropped_packets);
  EXPECT_FALSE(after.downstream_results_final);
}

}  // namespace
}  // namespace alloy::capture
