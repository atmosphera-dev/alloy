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

// One consumer's deliveries, as "restart", "discontinuity" and packets.
struct ConsumerLog {
  PlayoutReferenceFront::Deliver Deliver() {
    return base::BindLambdaForTesting([this](PlayoutDelivery delivery) {
      if (delivery.restart) {
        events.push_back("restart");
      }
      if (delivery.discontinuity) {
        events.push_back("discontinuity");
      }
      for (auto& packet : delivery.packets) {
        events.push_back("packet");
        packets.push_back(std::move(packet));
      }
    });
  }
  std::vector<MicrophonePacket> packets;
  std::vector<std::string> events;
  int ended = 0;
};

class PlayoutReferenceFrontTest : public testing::Test {
 protected:
  PlayoutReferenceFront::ConsumerId Attach(PlayoutReferenceFront& front,
                                           ConsumerLog& log) {
    return front.Attach(tasks_.GetMainThreadTaskRunner(), log.Deliver(),
                        base::BindLambdaForTesting([&log] { ++log.ended; }));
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
};

// v3 section 5: only 48 kHz with 1 or 2 channels makes a reference.
TEST_F(PlayoutReferenceFrontTest, CreateTakes48kHzMonoOrStereo) {
  EXPECT_FALSE(PlayoutReferenceFront::Create(44100, 2));
  EXPECT_FALSE(PlayoutReferenceFront::Create(48000, 0));
  EXPECT_FALSE(PlayoutReferenceFront::Create(48000, 3));
  ASSERT_TRUE(PlayoutReferenceFront::Create(48000, 1));
  EXPECT_EQ(2, PlayoutReferenceFront::Create(48000, 2)->channels());
}

// Without a consumer whole packets have no room (FULL). Once one is
// attached the write's result is the front's own (ACCEPTED); the consumer
// takes what fits its free slots, in a later task, in write order, timed by
// when it's heard, and a write it missed puts a discontinuity before its
// next packets.
TEST_F(PlayoutReferenceFrontTest, WritesNeedAConsumerAndItsFreeSlots) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ConsumerLog log;
  EXPECT_EQ(kFull, Write(*front, 0, 480));
  const auto consumer = Attach(*front, log);
  ASSERT_NE(0u, consumer);
  EXPECT_EQ(kAccepted, Write(*front, 480, 480));
  EXPECT_EQ(1u, front->missed(consumer));
  front->AddFreeSlots(consumer, 2);
  EXPECT_EQ(kAccepted, Write(*front, 960, 720));
  EXPECT_EQ(kAccepted, Write(*front, 1680, 240));
  EXPECT_EQ(kAccepted, Write(*front, 1920, 480));
  EXPECT_TRUE(log.packets.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(2u, log.packets.size());
  EXPECT_EQ(960.0f, log.packets[0].planar_pcm[0]);
  EXPECT_EQ(1440.0f, log.packets[1].planar_pcm[0]);
  EXPECT_EQ(kStart + base::Milliseconds(20), log.packets[0].first_sample);
  front->AddFreeSlots(consumer, 1);
  EXPECT_EQ(kAccepted, Write(*front, 2400, 480));
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"discontinuity", "packet", "packet",
                                      "discontinuity", "packet"}),
            log.events);
  EXPECT_EQ(2u, front->missed(consumer));
}

// Phase 2C fan-out: every consumer gets each write it has room for; a full
// one misses it without holding up the writer or the others, and a detached
// one gets nothing more.
TEST_F(PlayoutReferenceFrontTest, FansOutToEveryConsumer) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ConsumerLog fast, slow;
  const auto a = Attach(*front, fast);
  const auto b = Attach(*front, slow);
  ASSERT_NE(a, b);
  front->AddFreeSlots(a, 8);
  front->AddFreeSlots(b, 1);
  EXPECT_EQ(kAccepted, Write(*front, 0, 480));
  EXPECT_EQ(kAccepted, Write(*front, 480, 480));
  front->AddFreeSlots(b, 1);
  EXPECT_EQ(kAccepted, Write(*front, 960, 480));
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"packet", "packet", "packet"}),
            fast.events);
  EXPECT_EQ((std::vector<std::string>{"packet", "discontinuity", "packet"}),
            slow.events);
  EXPECT_EQ(960.0f, slow.packets[1].planar_pcm[0]);
  front->Detach(b);
  front->Detach(b);
  front->AddFreeSlots(b, 4);
  EXPECT_EQ(kAccepted, Write(*front, 1440, 480));
  front->Reset();
  tasks_.RunUntilIdle();
  EXPECT_EQ(2u, slow.packets.size());
  EXPECT_EQ((std::vector<std::string>{"packet", "packet", "packet", "packet",
                                      "restart"}),
            fast.events);
  front->Detach(a);
  EXPECT_EQ(kFull, Write(*front, 1920, 480));
}

// The playout rules are the reference's: unknown flags and time going
// backwards are INVALID; a discontinuity or Reset starts a new timeline, and
// the marks reach the consumer in their place.
TEST_F(PlayoutReferenceFrontTest, FlagsAndResetFollowTheReferenceRules) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ConsumerLog log;
  const auto consumer = Attach(*front, log);
  front->AddFreeSlots(consumer, 8);
  EXPECT_EQ(kInvalid, Write(*front, 0, 480, 1u << 5));
  EXPECT_EQ(kInvalid, Write(*front, 0, 0));
  ASSERT_EQ(kAccepted, Write(*front, 4800, 480));
  EXPECT_EQ(kInvalid, Write(*front, 0, 480));
  EXPECT_EQ(kAccepted, Write(*front, 0, 480, PlayoutReference::kDiscontinuity));
  front->Reset();
  EXPECT_EQ(kAccepted, Write(*front, 0, 480));
  tasks_.RunUntilIdle();
  EXPECT_EQ(3u, log.packets.size());
  EXPECT_EQ((std::vector<std::string>{"packet", "discontinuity", "packet",
                                      "restart", "packet"}),
            log.events);
}

// After End writes are ENDED, nothing more is delivered, each attached
// consumer hears of it once, and no consumer attaches.
TEST_F(PlayoutReferenceFrontTest, EndedFrontTakesNothing) {
  auto front = PlayoutReferenceFront::Create(48000, 2);
  ConsumerLog log;
  const auto consumer = Attach(*front, log);
  front->AddFreeSlots(consumer, 8);
  EXPECT_FALSE(front->ended());
  front->End();
  front->End();
  EXPECT_TRUE(front->ended());
  EXPECT_EQ(kEnded, Write(*front, 0, 480));
  EXPECT_EQ(0u, Attach(*front, log));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(log.packets.empty());
  EXPECT_EQ(1, log.ended);
}

// v3 section 1, row 6: a producer thread writes without the consumer's
// sequence, which still gets the packets.
TEST_F(PlayoutReferenceFrontTest, WritesFromAnyThread) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ConsumerLog log;
  const auto consumer = Attach(*front, log);
  front->AddFreeSlots(consumer, 4);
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
  EXPECT_EQ(2u, log.packets.size());
}

TEST_F(PlayoutReferenceFrontTest, EndSuppressesAlreadyQueuedDeliveries) {
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ConsumerLog log;
  const auto consumer = Attach(*front, log);
  front->AddFreeSlots(consumer, 8);
  ASSERT_EQ(kAccepted, Write(*front, 0, 480));
  front->Reset();
  front->End();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(log.packets.empty());
  EXPECT_TRUE(log.events.empty());
  EXPECT_EQ(1, log.ended);
}

}  // namespace
}  // namespace alloy::capture
