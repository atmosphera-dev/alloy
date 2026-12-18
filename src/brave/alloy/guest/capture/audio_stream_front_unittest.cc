// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_stream_front.h"

#include <algorithm>
#include <vector>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/synchronization/waitable_event.h"
#include "base/threading/thread.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {
using enum AudioWriteResult;

class AudioStreamFrontTest : public testing::Test {
 protected:
  scoped_refptr<AudioStreamFront> Make(bool publish_gaps) {
    auto front = base::MakeRefCounted<AudioStreamFront>(
        tasks_.GetMainThreadTaskRunner(),
        base::BindLambdaForTesting(
            [this](std::vector<MicrophonePacket> packets, MicrophonePacketGap gap) {
              for (auto& packet : packets) {
                delivered_.push_back(std::move(packet));
              }
              published_.push_back(gap);
            }));
    if (publish_gaps) {
      front->SetGapPublisher(base::BindLambdaForTesting(
          [this](MicrophonePacketGap gap) { recorded_.push_back(gap); }));
    }
    return front;
  }

  // Mono frames numbered from |first|, written |ms| after the stream start.
  AudioWriteResult Write(AudioStreamFront& front, int first, size_t frames) {
    std::vector<float> pcm;
    for (size_t i = 0; i < frames; ++i) {
      pcm.push_back(first + static_cast<float>(i));
    }
    return front.Write(pcm.data(), frames,
                       kStart + base::Microseconds(first * 1000000LL / 48000), 0);
  }

  static constexpr base::TimeTicks kStart = base::TimeTicks() + base::Seconds(3);
  base::test::TaskEnvironment tasks_;
  std::vector<MicrophonePacket> delivered_;
  std::vector<MicrophonePacketGap> published_;
  std::vector<MicrophonePacketGap> recorded_;
};

// Before Started a write is invalid; until the sink adds slots it's FULL.
TEST_F(AudioStreamFrontTest, WritesNeedStartedThenFreeSlots) {
  auto front = Make(/*publish_gaps=*/false);
  EXPECT_EQ(kInvalid, Write(*front, 0, 480));
  front->Start(1);
  EXPECT_EQ(kFull, Write(*front, 0, 480));
  front->AddFreeSlots(2);
  EXPECT_EQ(kAccepted, Write(*front, 480, 960));
  EXPECT_TRUE(delivered_.empty());  // Delivered on the sequence, in a task.
  tasks_.RunUntilIdle();
  ASSERT_EQ(2u, delivered_.size());
  EXPECT_EQ(480.0f, delivered_[0].planar_pcm[0]);
  EXPECT_EQ(1u, delivered_[0].gap_count);  // The FULL write before it.
  EXPECT_EQ(kFull, Write(*front, 1440, 480));
  front->AddFreeSlots(1);
  EXPECT_EQ(kAccepted, Write(*front, 1920, 480));
  tasks_.RunUntilIdle();
  EXPECT_EQ(3u, delivered_.size());
}

// Writes from another thread reach the sequence in write order, and none
// waits for the sequence: they're all answered before it runs a task.
TEST_F(AudioStreamFrontTest, AnyThreadWritesArriveInOrderWithoutWaiting) {
  auto front = Make(/*publish_gaps=*/false);
  front->Start(1);
  front->AddFreeSlots(8);
  base::Thread producer("producer");
  ASSERT_TRUE(producer.Start());
  std::vector<AudioWriteResult> results;
  base::WaitableEvent done;
  producer.task_runner()->PostTask(
      FROM_HERE, base::BindLambdaForTesting([&] {
        for (int i = 0; i < 9; ++i) {
          results.push_back(Write(*front, i * 480, 480));
        }
        done.Signal();
      }));
  done.Wait();
  EXPECT_EQ(9u, results.size());
  EXPECT_EQ(8, std::ranges::count(results, kAccepted));
  EXPECT_EQ(kFull, results.back());
  EXPECT_TRUE(delivered_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(8u, delivered_.size());
  for (size_t i = 0; i < delivered_.size(); ++i) {
    EXPECT_EQ(i * 480.0f, delivered_[i].planar_pcm[0]);
  }
}

// A ring transport publishes loss at once (2A (k)); otherwise it waits for
// the next packet or the end accounting.
TEST_F(AudioStreamFrontTest, LossIsPublishedAtOnceOnlyForRings) {
  auto ring = Make(/*publish_gaps=*/true);
  ring->Start(1);
  EXPECT_EQ(kFull, Write(*ring, 0, 480));
  ASSERT_EQ(1u, recorded_.size());
  EXPECT_EQ(1u, recorded_[0].count);
  EXPECT_TRUE(published_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(1u, published_.size());
  EXPECT_EQ(1u, published_[0].count);
  EXPECT_EQ(0u, ring->pending_gap().count);
  published_.clear();
  auto queue = Make(/*publish_gaps=*/false);
  queue->Start(1);
  EXPECT_EQ(kFull, Write(*queue, 0, 480));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(published_.empty());
  EXPECT_EQ(1u, queue->pending_gap().count);
}

// Clarification 3, and the end: muted writes are accepted and dropped;
// after End every write is ENDED and nothing more is delivered.
TEST_F(AudioStreamFrontTest, MutedWritesAreDroppedAndEndedWritesRefused) {
  auto front = Make(/*publish_gaps=*/false);
  front->SetMuted(true);
  front->Start(1);
  front->AddFreeSlots(4);
  EXPECT_EQ(kAccepted, Write(*front, 0, 480));
  front->SetMuted(false);
  EXPECT_EQ(kAccepted, Write(*front, 480, 480));
  EXPECT_FALSE(front->ended());
  front->End();
  EXPECT_TRUE(front->ended());
  EXPECT_EQ(kEnded, Write(*front, 960, 480));
  tasks_.RunUntilIdle();
  ASSERT_EQ(1u, delivered_.size());
  EXPECT_EQ(480.0f, delivered_[0].planar_pcm[0]);
}

}  // namespace
}  // namespace alloy::capture
