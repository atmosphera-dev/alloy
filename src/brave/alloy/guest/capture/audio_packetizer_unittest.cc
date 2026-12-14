// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_packetizer.h"

#include <limits>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr auto kStart = base::TimeTicks() + base::Seconds(5);
using enum AudioWriteResult;

base::TimeDelta Frames(int64_t frames) {
  return base::Microseconds(frames * 1000000 / kAudioSampleRate);
}

// Stereo frames numbered from |first|: left = n, right = -n.
std::vector<float> Stereo(int first, size_t frames) {
  std::vector<float> pcm;
  for (size_t i = 0; i < frames; ++i) {
    pcm.push_back(first + i);
    pcm.push_back(-(first + static_cast<float>(i)));
  }
  return pcm;
}

TEST(AudioPacketizerTest, InterleavedWritesBecomePlanarTenMillisecondPackets) {
  AudioPacketizer packetizer(2);
  std::vector<MicrophonePacket> packets;
  auto pcm = Stereo(0, 1000);
  ASSERT_EQ(kAccepted,
            packetizer.Write(pcm.data(), 1000, kStart, 0, 8, &packets));
  ASSERT_EQ(2u, packets.size());  // 40 frames wait for the next write.
  EXPECT_EQ(kStart, packets[0].first_sample);
  EXPECT_EQ(kStart + Frames(480), packets[1].first_sample);
  // Planar: the left plane, then the right plane.
  EXPECT_EQ(480.0f, packets[1].planar_pcm[0]);
  EXPECT_EQ(959.0f, packets[1].planar_pcm[479]);
  EXPECT_EQ(-480.0f, packets[1].planar_pcm[480]);
  EXPECT_EQ(0u, packets[1].gap_count);

  packets.clear();
  pcm = Stereo(1000, 440);
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 440, kStart + Frames(1000),
                                        0, 8, &packets));
  ASSERT_EQ(1u, packets.size());
  // The waiting frames lead, with their own capture time.
  EXPECT_EQ(kStart + Frames(960), packets[0].first_sample);
  EXPECT_EQ(960.0f, packets[0].planar_pcm[0]);
  EXPECT_EQ(1000.0f, packets[0].planar_pcm[40]);
  EXPECT_EQ(1439.0f, packets[0].planar_pcm[479]);
}

TEST(AudioPacketizerTest, AWriteIsAllOrNothingAgainstFreeSlots) {
  AudioPacketizer packetizer(1);
  std::vector<MicrophonePacket> packets;
  std::vector<float> pcm(kMaxAudioWriteFrames, 0.25f);
  // 8192 frames make 17 whole packets.
  EXPECT_EQ(kFull, packetizer.Write(pcm.data(), kMaxAudioWriteFrames, kStart, 0,
                                    16, &packets));
  EXPECT_TRUE(packets.empty());
  EXPECT_EQ(Frames(kMaxAudioWriteFrames), packetizer.pending_gap().duration);
  EXPECT_EQ(1u, packetizer.pending_gap().count);

  const auto next = kStart + Frames(kMaxAudioWriteFrames);
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), kMaxAudioWriteFrames, next,
                                        0, 17, &packets));
  ASSERT_EQ(17u, packets.size());
  // The dropped write travels as a gap on the next packet.
  EXPECT_EQ(Frames(kMaxAudioWriteFrames), packets[0].gap_duration);
  EXPECT_EQ(1u, packets[0].gap_count);
  EXPECT_EQ(0u, packets[1].gap_count);
  EXPECT_EQ(0u, packetizer.pending_gap().count);
}

TEST(AudioPacketizerTest, AFullWriteAlsoDropsTheWaitingFrames) {
  AudioPacketizer packetizer(1);
  std::vector<MicrophonePacket> packets;
  std::vector<float> pcm(500, 0.5f);
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 500, kStart, 0, 1, &packets));
  ASSERT_EQ(1u, packets.size());  // 20 frames wait.
  EXPECT_EQ(kFull, packetizer.Write(pcm.data(), 500, kStart + Frames(500), 0, 0,
                                    &packets));
  EXPECT_EQ(Frames(520), packetizer.pending_gap().duration);
  packets.clear();
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 480, kStart + Frames(1000),
                                        0, 1, &packets));
  ASSERT_EQ(1u, packets.size());
  // Nothing from before the gap is joined to the new frames.
  EXPECT_EQ(kStart + Frames(1000), packets[0].first_sample);
  EXPECT_EQ(Frames(520), packets[0].gap_duration);
}

TEST(AudioPacketizerTest, FramesLostBeforeAWriteDiscardTheWaitingFrames) {
  AudioPacketizer packetizer(1);
  std::vector<MicrophonePacket> packets;
  std::vector<float> pcm(500, 0.5f);
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 500, kStart, 0, 8, &packets));
  packets.clear();
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 480, kStart + Frames(600),
                                        100, 8, &packets));
  ASSERT_EQ(1u, packets.size());
  EXPECT_EQ(kStart + Frames(600), packets[0].first_sample);
  EXPECT_EQ(Frames(120), packets[0].gap_duration);  // 20 waiting + 100 lost.
  EXPECT_EQ(1u, packets[0].gap_count);
}

// A transport that records loss at once takes it; it isn't carried twice.
TEST(AudioPacketizerTest, TakenLossIsNotCarriedByTheNextPacket) {
  AudioPacketizer packetizer(1);
  std::vector<MicrophonePacket> packets;
  std::vector<float> pcm(960, 0.5f);
  ASSERT_EQ(kFull, packetizer.Write(pcm.data(), 960, kStart, 0, 1, &packets));
  const auto taken = packetizer.TakePendingGap();
  EXPECT_EQ(Frames(960), taken.duration);
  EXPECT_EQ(1u, taken.count);
  EXPECT_EQ(0u, packetizer.pending_gap().count);
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 480, kStart + Frames(960),
                                        0, 1, &packets));
  ASSERT_EQ(1u, packets.size());
  EXPECT_EQ(0u, packets[0].gap_count);
}

TEST(AudioPacketizerTest, InvalidWritesAreCountedAndTheStreamContinues) {
  AudioPacketizer packetizer(1);
  std::vector<MicrophonePacket> packets;
  std::vector<float> pcm(kMaxAudioWriteFrames + 1, 0.5f);
  EXPECT_EQ(kInvalid, packetizer.Write(nullptr, 480, kStart, 0, 8, &packets));
  EXPECT_EQ(kInvalid, packetizer.Write(pcm.data(), 0, kStart, 0, 8, &packets));
  EXPECT_EQ(kInvalid, packetizer.Write(pcm.data(), kMaxAudioWriteFrames + 1,
                                       kStart, 0, 8, &packets));
  EXPECT_EQ(kInvalid, packetizer.Write(pcm.data(), 480, base::TimeTicks(), 0, 8,
                                       &packets));
  ASSERT_EQ(kAccepted, packetizer.Write(pcm.data(), 480, kStart, 0, 8, &packets));
  // Time that doesn't move forward, and samples that aren't finite.
  EXPECT_EQ(kInvalid, packetizer.Write(pcm.data(), 480, kStart, 0, 8, &packets));
  pcm[3] = std::numeric_limits<float>::quiet_NaN();
  EXPECT_EQ(kInvalid, packetizer.Write(pcm.data(), 480, kStart + Frames(480), 0,
                                       8, &packets));
  EXPECT_EQ(6u, packetizer.invalid_writes());
  pcm[3] = 0.5f;
  EXPECT_EQ(kAccepted, packetizer.Write(pcm.data(), 480, kStart + Frames(480),
                                        0, 8, &packets));
  ASSERT_EQ(2u, packets.size());
  EXPECT_EQ(0u, packets[1].gap_count);  // An invalid write isn't a gap.
}

// Clarification 3: muted writes are accepted, dropped and counted; the next
// packet after unmuting carries them as one gap.
TEST(AudioPacketizerTest, MutedWritesAreDroppedCountedAndCarriedAsAGap) {
  AudioPacketizer packetizer(1);
  std::vector<float> pcm(kAudioPacketFrames, 0.5f);
  std::vector<MicrophonePacket> packets;
  const auto start = base::TimeTicks() + base::Seconds(1);
  packetizer.SetMuted(true);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            packetizer.Write(pcm.data(), pcm.size(), start, 0, 8, &packets));
  EXPECT_EQ(AudioWriteResult::kInvalid,
            packetizer.Write(nullptr, pcm.size(), start + base::Milliseconds(10),
                             0, 8, &packets));
  EXPECT_TRUE(packets.empty());
  EXPECT_EQ(kAudioPacketFrames, packetizer.muted_frames());
  EXPECT_EQ(1u, packetizer.pending_gap().count);
  packetizer.SetMuted(false);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            packetizer.Write(pcm.data(), pcm.size(),
                             start + base::Milliseconds(20), 0, 8, &packets));
  ASSERT_EQ(1u, packets.size());
  EXPECT_EQ(1u, packets[0].gap_count);
  EXPECT_EQ(base::Milliseconds(10), packets[0].gap_duration);
  EXPECT_EQ(kAudioPacketFrames, packetizer.muted_frames());
}

}  // namespace
}  // namespace alloy::capture
