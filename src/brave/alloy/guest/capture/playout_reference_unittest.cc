// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/playout_reference.h"

#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/test/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

class Transport final : public PlayoutReferenceTransport {
 public:
  struct Log {
    std::vector<int> registered;
    std::vector<MicrophonePacket> packets;
    // "packet", "discontinuity" and "restart", in arrival order.
    std::vector<std::string> events;
    int revoked = 0;
    size_t free = 8;
    base::RepeatingClosure freed;
  };
  explicit Transport(Log* log) : log_(log) {}
  void Register(base::UnguessableToken, int channels) override {
    log_->registered.push_back(channels);
  }
  void Push(base::UnguessableToken, MicrophonePacket packet) override {
    log_->packets.push_back(std::move(packet));
    log_->events.push_back("packet");
  }
  void Mark(base::UnguessableToken, bool restart) override {
    log_->events.push_back(restart ? "restart" : "discontinuity");
  }
  size_t FreeSlots(base::UnguessableToken) const override { return log_->free; }
  void Revoke(base::UnguessableToken) override { ++log_->revoked; }
  void ObserveFreed(base::RepeatingClosure freed) override {
    log_->freed = std::move(freed);
  }

 private:
  raw_ptr<Log> log_;
};

// v3 section 5: interleaved writes become 10 ms planar packets stamped with
// the time they are heard; the reference registers once and is revoked once.
TEST(PlayoutReferenceTest, WritesBecomeTimedPacketsUntilEnded) {
  Transport::Log log;
  EXPECT_FALSE(PlayoutReference::Create(3, std::make_unique<Transport>(&log)));
  auto reference = PlayoutReference::Create(2, std::make_unique<Transport>(&log));
  ASSERT_TRUE(reference);
  EXPECT_EQ(std::vector{2}, log.registered);
  std::vector<float> pcm(2 * 720);
  pcm[0] = 0.5f;  // Left, first frame.
  pcm[1] = -0.5f;  // Right, first frame.
  const auto heard = base::TimeTicks() + base::Seconds(1);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 720, heard, 0));
  ASSERT_EQ(1u, log.packets.size());  // 240 frames wait for the next write.
  EXPECT_EQ(heard, log.packets[0].first_sample);
  EXPECT_EQ(960u, log.packets[0].planar_pcm.size());
  EXPECT_EQ(0.5f, log.packets[0].planar_pcm[0]);
  EXPECT_EQ(-0.5f, log.packets[0].planar_pcm[480]);
  EXPECT_EQ(AudioWriteResult::kInvalid, reference->Write(pcm.data(), 0, heard, 0));
  EXPECT_EQ(AudioWriteResult::kInvalid,
            reference->Write(pcm.data(), 240, heard + base::Milliseconds(15), 4));
  log.free = 0;
  EXPECT_EQ(AudioWriteResult::kFull,
            reference->Write(pcm.data(), 480, heard + base::Milliseconds(15), 0));
  reference->End();
  EXPECT_EQ(AudioWriteResult::kEnded,
            reference->Write(pcm.data(), 480, heard + base::Milliseconds(30), 0));
  reference = nullptr;
  EXPECT_EQ(1, log.revoked);
}

// A discontinuity or a reset starts a new timeline: earlier times are valid
// again and the frames short of a packet are dropped.
TEST(PlayoutReferenceTest, DiscontinuityAndResetStartANewTimeline) {
  Transport::Log log;
  auto reference = PlayoutReference::Create(1, std::make_unique<Transport>(&log));
  ASSERT_TRUE(reference);
  std::vector<float> pcm(720, 0.1f);
  const auto heard = base::TimeTicks() + base::Seconds(5);
  ASSERT_EQ(AudioWriteResult::kAccepted, reference->Write(pcm.data(), 720, heard, 0));
  const auto earlier = heard - base::Seconds(1);
  EXPECT_EQ(AudioWriteResult::kInvalid, reference->Write(pcm.data(), 480, earlier, 0));
  EXPECT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 480, earlier,
                             PlayoutReference::kDiscontinuity));
  ASSERT_EQ(2u, log.packets.size());
  EXPECT_EQ(earlier, log.packets[1].first_sample);  // Not the dropped 240.
  reference->Reset();
  EXPECT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 480, earlier - base::Seconds(1), 0));
  EXPECT_EQ(3u, log.packets.size());
}

// A front's packets go to the transport as they are; the transport's free
// slots and freed events reach the front's consumer; nothing after End.
TEST(PlayoutReferenceTest, DeliversAFrontsPacketsUntilEnded) {
  Transport::Log log;
  log.free = 3;
  auto reference = PlayoutReference::Create(1, std::make_unique<Transport>(&log));
  ASSERT_TRUE(reference);
  EXPECT_EQ(3u, reference->FreeSlots());
  int freed = 0;
  reference->ObserveFreed(base::BindLambdaForTesting([&] { ++freed; }));
  ASSERT_TRUE(log.freed);
  log.freed.Run();
  EXPECT_EQ(1, freed);
  PlayoutDelivery delivery;
  delivery.packets.resize(2);
  delivery.packets[0].planar_pcm.assign(480, 0.25f);
  delivery.packets[1].planar_pcm.assign(480, 0.5f);
  reference->Deliver(std::move(delivery));
  ASSERT_EQ(2u, log.packets.size());
  EXPECT_EQ(0.5f, log.packets[1].planar_pcm[0]);
  reference->Deliver({.restart = true});
  PlayoutDelivery after_gap;
  after_gap.discontinuity = true;
  after_gap.packets.resize(1);
  reference->Deliver(std::move(after_gap));
  EXPECT_EQ((std::vector<std::string>{"packet", "packet", "restart",
                                      "discontinuity", "packet"}),
            log.events);
  reference->End();
  EXPECT_EQ(0u, reference->FreeSlots());
  reference->Deliver({.packets = std::vector<MicrophonePacket>(1)});
  EXPECT_EQ(3u, log.packets.size());
}

// v3 section 5, phase 2C: the DISCONTINUITY flag, a write after a dropped
// one, and Reset() reach the transport as marks, each in its place among
// the packets.
TEST(PlayoutReferenceTest, MarksKeepTheirPlaceAmongThePackets) {
  Transport::Log log;
  auto reference = PlayoutReference::Create(1, std::make_unique<Transport>(&log));
  ASSERT_TRUE(reference);
  std::vector<float> pcm(480, 0.1f);
  const auto heard = base::TimeTicks() + base::Seconds(5);
  ASSERT_EQ(AudioWriteResult::kAccepted, reference->Write(pcm.data(), 480, heard, 0));
  ASSERT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 480, heard + base::Milliseconds(50),
                             PlayoutReference::kDiscontinuity));
  log.free = 0;
  ASSERT_EQ(AudioWriteResult::kFull,
            reference->Write(pcm.data(), 480, heard + base::Milliseconds(60), 0));
  log.free = 8;
  ASSERT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 480, heard + base::Milliseconds(70), 0));
  reference->Reset();
  ASSERT_EQ(AudioWriteResult::kAccepted,
            reference->Write(pcm.data(), 480, heard, 0));
  EXPECT_EQ((std::vector<std::string>{"packet", "discontinuity", "packet",
                                      "discontinuity", "packet", "restart",
                                      "packet"}),
            log.events);
}

}  // namespace
}  // namespace alloy::capture
