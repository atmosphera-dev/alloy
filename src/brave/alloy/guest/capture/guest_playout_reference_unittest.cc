// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_playout_reference.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "brave/alloy/guest/capture/audio_stream_start.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::media::ClockSample kMapping{-1000, 2, 1};
constexpr auto kOrigin = base::TimeTicks() + base::Microseconds(2000);

// The guest-side reference's transport: what reaches the AudioService.
class Transport final : public PlayoutReferenceTransport {
 public:
  explicit Transport(std::vector<std::string>* log) : log_(log) {}
  void Register(base::UnguessableToken, int) override {}
  void Push(base::UnguessableToken, MicrophonePacket packet) override {
    log_->push_back("packet " + std::to_string(int(packet.planar_pcm[0])));
  }
  void Mark(base::UnguessableToken, bool restart) override {
    log_->push_back(restart ? "restart" : "discontinuity");
  }
  size_t FreeSlots(base::UnguessableToken) const override { return 8; }
  void Revoke(base::UnguessableToken) override { log_->push_back("revoked"); }

 private:
  raw_ptr<std::vector<std::string>> log_;
};

MicrophonePacket Packet(int number) {
  return {std::vector<float>(kMicrophonePacketFrames, number),
          base::TimeTicks() + base::Microseconds(1100 + 10000 * number), {}, 0};
}

class GuestPlayoutReferenceHostTest : public testing::Test {
 protected:
  GuestPlayoutReferenceHost::Hooks Hooks() {
    return {[this](int channels) {
              return PlayoutReference::Create(
                  channels, std::make_unique<Transport>(&log));
            },
            [this](scoped_refptr<PlayoutReference> reference) {
              uses.push_back(reference ? "use" : "none");
              return use_succeeds;
            }};
  }

  // The app side of attachment |serial|: its ring and the ring payload.
  std::unique_ptr<GuestMicrophoneRing> AppRing(uint64_t serial,
                                               std::string* payload) {
    auto ring = std::make_unique<GuestMicrophoneRing>(
        PlayoutReferenceOwner(serial), kMapping);
    EXPECT_TRUE(ring->Configure(1, kPlayoutReferenceRingCapacity));
    EXPECT_TRUE(PackDisplayAudioRing(PlayoutReferenceOwner(serial),
                                     {1, kPlayoutReferenceRingCapacity},
                                     payload));
    return ring;
  }

  std::string Credit(GuestMicrophoneRing& ring, int number) {
    const auto credit = ring.Write(Packet(number));
    std::string payload;
    EXPECT_TRUE(credit && PackGuestMicrophoneCredit(*credit, &payload));
    return payload;
  }

  std::shared_ptr<const guest::media::SessionClock> clock =
      std::make_shared<guest::media::SessionClock>(kOrigin);
  std::vector<std::string> log;
  std::vector<std::string> uses;
  bool use_succeeds = true;
};

TEST(GuestPlayoutReferenceControlTest, PayloadsRoundTripAndRejectDamage) {
  EXPECT_EQ(uint64_t{7}, PlayoutReferenceSerial(PlayoutReferenceOwner(7)));
  EXPECT_FALSE(PlayoutReferenceSerial({7, 7, 7, 8}));
  EXPECT_FALSE(PlayoutReferenceSerial({}));
  std::string payload;
  ASSERT_TRUE(PackPlayoutReferenceMark(3, true, &payload));
  EXPECT_EQ(std::pair(uint64_t{3}, true), UnpackPlayoutReferenceMark(payload));
  ASSERT_TRUE(PackPlayoutReferenceMark(3, false, &payload));
  EXPECT_EQ(std::pair(uint64_t{3}, false), UnpackPlayoutReferenceMark(payload));
  EXPECT_FALSE(PackPlayoutReferenceMark(0, false, &payload));
  ASSERT_TRUE(PackPlayoutReferenceDetach(5, &payload));
  EXPECT_EQ(uint64_t{5}, UnpackPlayoutReferenceDetach(payload));
  EXPECT_FALSE(UnpackPlayoutReferenceMark(payload));
  EXPECT_FALSE(UnpackPlayoutReferenceDetach("garbage"));
}

// Phase 2C: the guest maps the app's ring, the view's microphone binding
// listens to a reference that feeds its AudioService, and packets and marks
// reach it in order; each credit comes back as the receipt.
TEST_F(GuestPlayoutReferenceHostTest, RingPacketsAndMarksReachTheReference) {
  GuestPlayoutReferenceHost host(clock, Hooks());
  std::string payload;
  auto ring = AppRing(1, &payload);
  ASSERT_TRUE(host.Attach(payload, ring->DuplicateRing()));
  EXPECT_EQ(uint64_t{1}, host.serial());
  EXPECT_EQ(std::vector<std::string>{"use"}, uses);
  std::string receipt;
  const auto first = Credit(*ring, 1);
  ASSERT_TRUE(host.Packet(first, &receipt));
  EXPECT_EQ(first, receipt);
  std::string mark;
  ASSERT_TRUE(PackPlayoutReferenceMark(1, false, &mark));
  ASSERT_TRUE(host.Mark(mark));
  ASSERT_TRUE(host.Packet(Credit(*ring, 2), &receipt));
  ASSERT_TRUE(PackPlayoutReferenceMark(1, true, &mark));
  ASSERT_TRUE(host.Mark(mark));
  ASSERT_TRUE(host.Packet(Credit(*ring, 3), &receipt));
  ASSERT_TRUE(PackPlayoutReferenceMark(2, true, &mark));
  EXPECT_FALSE(host.Mark(mark));  // Not this attachment.
  EXPECT_EQ((std::vector<std::string>{"packet 1", "discontinuity", "packet 2",
                                      "restart", "packet 3"}),
            log);
}

// Each attachment ends once (detach, a replacing attachment, unbind or
// close), and the view goes back to no reference; nothing reaches an ended
// attachment.
TEST_F(GuestPlayoutReferenceHostTest, EachAttachmentEndsOnce) {
  GuestPlayoutReferenceHost host(clock, Hooks());
  std::string payload;
  auto first = AppRing(1, &payload);
  ASSERT_TRUE(host.Attach(payload, first->DuplicateRing()));
  EXPECT_FALSE(host.Attach(payload, first->DuplicateRing()));  // Not newer.
  std::string detach;
  ASSERT_TRUE(PackPlayoutReferenceDetach(1, &detach));
  ASSERT_TRUE(host.Detach(detach));
  EXPECT_FALSE(host.Detach(detach));
  EXPECT_EQ(1u, host.detached());
  std::string receipt;
  EXPECT_FALSE(host.Packet(Credit(*first, 1), &receipt));

  auto second = AppRing(2, &payload);
  ASSERT_TRUE(host.Attach(payload, second->DuplicateRing()));
  auto third = AppRing(3, &payload);
  ASSERT_TRUE(host.Attach(payload, third->DuplicateRing()));  // Replaces 2.
  EXPECT_EQ(2u, host.detached());
  EXPECT_FALSE(host.Packet(Credit(*second, 1), &receipt));
  host.Retire();
  host.Retire();
  EXPECT_EQ(3u, host.detached());
  EXPECT_EQ(0u, host.serial());
  EXPECT_EQ((std::vector<std::string>{"use", "none", "use", "none", "use",
                                      "none"}),
            uses);
  EXPECT_EQ((std::vector<std::string>{"revoked", "revoked", "revoked"}), log);
}

// Without a microphone binding in the view the attachment is refused and
// its reference never feeds anything.
TEST_F(GuestPlayoutReferenceHostTest, RefusedWithoutAMicrophoneBinding) {
  GuestPlayoutReferenceHost host(clock, Hooks());
  use_succeeds = false;
  std::string payload;
  auto ring = AppRing(1, &payload);
  EXPECT_FALSE(host.Attach(payload, ring->DuplicateRing()));
  EXPECT_EQ(0u, host.serial());
  EXPECT_EQ(0u, host.detached());
  EXPECT_EQ(std::vector<std::string>{"revoked"}, log);
  std::string bad;
  ASSERT_TRUE(PackDisplayAudioRing({1, 2, 3, 4}, {1, 8}, &bad));
  use_succeeds = true;
  EXPECT_FALSE(host.Attach(bad, ring->DuplicateRing()));  // Not a reference.
}

TEST_F(GuestPlayoutReferenceHostTest,
       MarkResetsReaderTimelineForEarlierFutureAudibleTime) {
  GuestPlayoutReferenceHost host(clock, Hooks());
  std::string payload;
  auto ring = AppRing(1, &payload);
  ASSERT_TRUE(host.Attach(payload, ring->DuplicateRing()));

  // First packet at +1000ms.
  auto c1 = ring->Write({std::vector<float>(480, 1.0f),
                         base::TimeTicks() + base::Seconds(11), {}, 0});
  ASSERT_TRUE(c1);
  std::string credit1, receipt;
  ASSERT_TRUE(PackGuestMicrophoneCredit(*c1, &credit1));
  ASSERT_TRUE(host.Packet(credit1, &receipt));

  // Ordered restart mark resets both ends' timeline; earlier future packet (+100ms) succeeds.
  std::string mark;
  ASSERT_TRUE(PackPlayoutReferenceMark(1, true, &mark));
  ASSERT_TRUE(host.Mark(mark));
  ring->ResetTimeline();
  auto c2 = ring->Write({std::vector<float>(480, 2.0f),
                         base::TimeTicks() + base::Seconds(10) +
                             base::Milliseconds(100),
                         {},
                         0});
  ASSERT_TRUE(c2);
  std::string credit2;
  ASSERT_TRUE(PackGuestMicrophoneCredit(*c2, &credit2));
  ASSERT_TRUE(host.Packet(credit2, &receipt));
  EXPECT_EQ(credit2, receipt);
  EXPECT_EQ((std::vector<std::string>{"packet 1", "restart", "packet 2"}), log);
}

}  // namespace
}  // namespace alloy::capture
