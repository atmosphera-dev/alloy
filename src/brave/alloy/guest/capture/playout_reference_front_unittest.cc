// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/playout_reference_front.h"

#include <string>
#include <utility>
#include <vector>

#include "base/synchronization/waitable_event.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/threading/thread.h"
#include "brave/alloy/guest/capture/playout_reference.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {
using enum AudioWriteResult;

class PlayoutReferenceFrontTest : public testing::Test {
 protected:
  bool Attach(PlayoutReferenceFront& front) {
    return front.Attach(
        tasks_.GetMainThreadTaskRunner(),
        base::BindLambdaForTesting([this](PlayoutDelivery delivery) {
          if (delivery.restart) {
            events_.push_back("restart");
          }
          if (delivery.discontinuity) {
            events_.push_back("discontinuity");
          }
          for (auto& packet : delivery.packets) {
            delivered_.push_back(std::move(packet));
            events_.push_back("packet");
          }
        }));
  }

  // Mono frames numbered from |first|, heard |first| frames after kStart.
  AudioWriteResult Write(PlayoutReferenceFront& front,
                         int first,
                         size_t frames,
                         uint32_t flags = 0) {
    std::vector<float> pcm;
    for (size_t i = 0; i < frames; ++i) {
      pcm.push_back(first + static_cast<float>(i));
    }
    return front.Write(pcm.data(), frames,
                       kStart + base::Microseconds(first * 1000000LL / 48000),
                       flags);
  }

  static constexpr base::TimeTicks kStart = base::TimeTicks() + base::Seconds(2);
  base::test::TaskEnvironment tasks_;
  std::vector<MicrophonePacket> delivered_;
  std::vector<std::string> events_;
};

// v3 section 5: only 48 kHz with 1 or 2 channels makes a reference.
TEST_F(PlayoutReferenceFrontTest, CreateTakes48kHzMonoOrStereo) {
  EXPECT_FALSE(PlayoutReferenceFront::Create(44100, 2));
  EXPECT_FALSE(PlayoutReferenceFront::Create(48000, 0));
  EXPECT_FALSE(PlayoutReferenceFront::Create(48000, 3));
  ASSERT_TRUE(PlayoutReferenceFront::Create(48000, 1));
  EXPECT_EQ(2, PlayoutReferenceFront::Create(48000, 2)->channels());
}

// Without a consumer whole packets have no room (FULL); once attached the
// consumer's free slots bound the writes, and packets reach its sequence in
// a later task, in write order, timed by when they're heard.
TEST_F(PlayoutReferenceFrontTest, WritesNeedAConsumerAndItsFreeSlots) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  EXPECT_EQ(kFull, Write(*front, 0, 480));
  ASSERT_TRUE(Attach(*front));
  EXPECT_FALSE(Attach(*front));
  EXPECT_EQ(kFull, Write(*front, 480, 480));
  front->AddFreeSlots(2);
  EXPECT_EQ(kAccepted, Write(*front, 960, 720));
  EXPECT_EQ(kAccepted, Write(*front, 1680, 240));
  EXPECT_EQ(kFull, Write(*front, 1920, 480));
  EXPECT_TRUE(delivered_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(2u, delivered_.size());
  EXPECT_EQ(960.0f, delivered_[0].planar_pcm[0]);
  EXPECT_EQ(1440.0f, delivered_[1].planar_pcm[0]);
  EXPECT_EQ(kStart + base::Milliseconds(20), delivered_[0].first_sample);
  front->AddFreeSlots(1);
  EXPECT_EQ(kAccepted, Write(*front, 2400, 480));
}

// The playout rules are the reference's: unknown flags and time going
// backwards are INVALID; a discontinuity or Reset starts a new timeline.
TEST_F(PlayoutReferenceFrontTest, FlagsAndResetFollowTheReferenceRules) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(Attach(*front));
  front->AddFreeSlots(8);
  EXPECT_EQ(kInvalid, Write(*front, 0, 480, 1u << 5));
  EXPECT_EQ(kInvalid, Write(*front, 0, 0));
  ASSERT_EQ(kAccepted, Write(*front, 4800, 480));
  EXPECT_EQ(kInvalid, Write(*front, 0, 480));
  EXPECT_EQ(kAccepted, Write(*front, 0, 480, PlayoutReference::kDiscontinuity));
  front->Reset();
  EXPECT_EQ(kAccepted, Write(*front, 0, 480));
  tasks_.RunUntilIdle();
  EXPECT_EQ(3u, delivered_.size());
  // Phase 2C: the marks reach the consumer in their place.
  EXPECT_EQ((std::vector<std::string>{"packet", "discontinuity", "packet",
                                      "restart", "packet"}),
            events_);
}

// After End writes are ENDED and nothing more is delivered.
TEST_F(PlayoutReferenceFrontTest, EndedFrontTakesNothing) {
  auto front = PlayoutReferenceFront::Create(48000, 2);
  ASSERT_TRUE(Attach(*front));
  front->AddFreeSlots(8);
  EXPECT_FALSE(front->ended());
  front->End();
  EXPECT_TRUE(front->ended());
  EXPECT_EQ(kEnded, Write(*front, 0, 480));
  EXPECT_FALSE(Attach(*front));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(delivered_.empty());
}

// v3 section 1, row 6: a producer thread writes without the consumer's
// sequence, which still gets the packets.
TEST_F(PlayoutReferenceFrontTest, WritesFromAnyThread) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(Attach(*front));
  front->AddFreeSlots(4);
  base::Thread producer("producer");
  ASSERT_TRUE(producer.Start());
  AudioWriteResult result = kEnded;
  base::WaitableEvent written;
  producer.task_runner()->PostTask(
      FROM_HERE, base::BindLambdaForTesting([&] {
        result = Write(*front, 0, 960);
        written.Signal();
      }));
  written.Wait();
  EXPECT_EQ(kAccepted, result);
  tasks_.RunUntilIdle();
  EXPECT_EQ(2u, delivered_.size());
}

}  // namespace
}  // namespace alloy::capture
