// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_ring.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <atomic>
#include <new>

#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {
constexpr guest::Owner kOwner{1, 2, 3, 4};
constexpr guest::Owner kSuccessor{1, 2, 5, 6};
constexpr guest::media::ClockSample kMapping{-1000, 2, 1};
constexpr auto kOrigin = base::TimeTicks() + base::Microseconds(2000);

MicrophonePacket Packet(int number) {
  return {std::vector<float>(kMicrophonePacketFrames, number),
          base::TimeTicks() + base::Microseconds(1100 + number), {}, 0};
}

TEST(GuestMicrophoneRingTest, CreditsAreExactAndReuseDoesNotChangeHeldPcm) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
  for (int i = 1; i <= 8; ++i) {
    auto credit = ring.Write(Packet(i));
    ASSERT_TRUE(credit);
    EXPECT_EQ(static_cast<uint32_t>(i), credit->index);
  }
  EXPECT_FALSE(ring.Write(Packet(9)));
  EXPECT_FALSE(ring.Release({kSuccessor, 1}));
  EXPECT_FALSE(ring.Write(Packet(10)));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  EXPECT_EQ((GuestMicrophoneWatermark{8, 2}), *limit);
  const guest::media::SessionClock clock(kOrigin);
  EXPECT_FALSE(reader.Read({kSuccessor, 1}, clock, *limit));
  const auto first = reader.Read({kOwner, 1}, clock, *limit);
  ASSERT_TRUE(first);
  EXPECT_EQ(Packet(1).planar_pcm, first->planar_pcm);
  EXPECT_TRUE(ring.Release({kOwner, 1}));
  EXPECT_FALSE(ring.Release({kOwner, 1}));
  ASSERT_TRUE(ring.Write(Packet(11)));
  const auto next = reader.Snapshot();
  ASSERT_TRUE(next);
  for (int i = 2; i <= 9; ++i) {
    auto packet = reader.Read({kOwner, static_cast<uint32_t>(i)}, clock, *next);
    ASSERT_TRUE(packet);
    EXPECT_EQ(Packet(i < 9 ? i : 11).planar_pcm, packet->planar_pcm);
    EXPECT_EQ(i < 9 ? 0u : 2u, packet->gap_count);
  }
  ring.Retire();
  EXPECT_TRUE(ring.Release({kOwner, 2}));
  EXPECT_FALSE(ring.Write(Packet(12)));
}

TEST(GuestMicrophoneRingTest, MapOnceThenReadOriginalTimeAndGap) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  auto fd = ring.DuplicateRing();
  ASSERT_TRUE(reader.Map(fd));
  EXPECT_FALSE(reader.Map(fd));
  EXPECT_EQ(MAP_FAILED, mmap(nullptr, 4096, PROT_WRITE, MAP_SHARED, fd.get(), 0));
  fd.reset();

  MicrophonePacket input = Packet(1);
  input.gap_count = 2;
  input.gap_duration = base::Milliseconds(18);
  const auto credit = ring.Write(input);
  ASSERT_TRUE(credit);
  std::string wire;
  ASSERT_TRUE(PackGuestMicrophoneCredit(*credit, &wire));
  const auto decoded = UnpackGuestMicrophoneCredit(wire);
  ASSERT_TRUE(decoded);
  EXPECT_FALSE(UnpackGuestMicrophoneCredit(wire + "unframed"));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  auto output = reader.Read(*decoded, guest::media::SessionClock(kOrigin), *limit);
  ASSERT_TRUE(output);
  EXPECT_EQ(kOrigin + base::Microseconds(101), output->first_sample);
  EXPECT_EQ(input.planar_pcm, output->planar_pcm);
  EXPECT_EQ(input.gap_count, output->gap_count);
  EXPECT_EQ(input.gap_duration, output->gap_duration);
}

TEST(GuestMicrophoneRingTest, InvalidInputCommitsGapWithoutCredit) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
  auto invalid = Packet(1);
  invalid.first_sample = {};
  EXPECT_FALSE(ring.Write(invalid));
  invalid = Packet(2);
  invalid.planar_pcm.pop_back();
  EXPECT_FALSE(ring.Write(invalid));
  ASSERT_EQ((GuestMicrophoneWatermark{0, 2}), reader.Snapshot());
  const auto credit = ring.Write(Packet(3));
  ASSERT_TRUE(credit);
  EXPECT_EQ(1u, credit->index);
  EXPECT_FALSE(ring.Write(Packet(2)));  // Out-of-order is another gap.
  EXPECT_EQ((GuestMicrophoneWatermark{1, 3}), reader.Snapshot());
}

TEST(GuestMicrophoneRingTest, TheStartedCapacitySizesTheRing) {
  EXPECT_FALSE(GuestMicrophoneRing(kOwner, kMapping).Configure(1, 7));
  EXPECT_FALSE(GuestMicrophoneRing(kOwner, kMapping).Configure(1, 65));
  GuestMicrophoneRing ring(kOwner, kMapping);
  ASSERT_TRUE(ring.Configure(1, 40));
  // The guest maps only a ring of the Started capacity.
  GuestMicrophoneReader smaller(kOwner, 1, kDefaultAudioCapacity);
  EXPECT_FALSE(smaller.Map(ring.DuplicateRing()));
  GuestMicrophoneReader reader(kOwner, 1, 40);
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
  for (int i = 1; i <= 40; ++i) {
    ASSERT_TRUE(ring.Write(Packet(i))) << i;
  }
  EXPECT_FALSE(ring.Write(Packet(41)));  // Full: a gap, no credit.
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  EXPECT_EQ((GuestMicrophoneWatermark{40, 1}), *limit);
  const guest::media::SessionClock clock(kOrigin);
  for (uint32_t i = 1; i <= 40; ++i) {
    auto packet = reader.Read({kOwner, i}, clock, *limit);
    ASSERT_TRUE(packet) << i;
    EXPECT_EQ(Packet(i).planar_pcm, packet->planar_pcm);
  }
  EXPECT_TRUE(ring.Release({kOwner, 1}));
  EXPECT_TRUE(ring.Write(Packet(42)));
}

// Free slots are the ones the next writes reach in order: a slot the guest
// still holds stops the count even when later slots are free.
TEST(GuestMicrophoneRingTest, FreeSlotsCountInOrderUpToAHeldSlot) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  EXPECT_EQ(0u, ring.FreeSlots());  // Not configured.
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  EXPECT_EQ(kDefaultAudioCapacity, ring.FreeSlots());
  for (int i = 1; i <= 3; ++i) {
    ASSERT_TRUE(ring.Write(Packet(i)));
  }
  EXPECT_EQ(kDefaultAudioCapacity - 3, ring.FreeSlots());
  for (int i = 4; i <= 8; ++i) {
    ASSERT_TRUE(ring.Write(Packet(i)));
  }
  EXPECT_EQ(0u, ring.FreeSlots());
  // Slot 2 comes back before slot 1: the next write still needs slot 1.
  ASSERT_TRUE(ring.Release({kOwner, 2}));
  EXPECT_EQ(0u, ring.FreeSlots());
  ASSERT_TRUE(ring.Release({kOwner, 1}));
  EXPECT_EQ(2u, ring.FreeSlots());
  ring.Retire();
  EXPECT_EQ(0u, ring.FreeSlots());
}

// Decision (k): loss the app detected is on the watermark at once, so a stop
// before the next packet counts it; the next packet still carries it.
TEST(GuestMicrophoneRingTest, CommittedGapIsPublishedAtOnceAndCarriedOnce) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
  ring.CommitGap({});  // Nothing lost: nothing published.
  EXPECT_EQ((GuestMicrophoneWatermark{0, 0}), reader.Snapshot());
  ring.CommitGap({base::Milliseconds(25), 2});
  EXPECT_EQ((GuestMicrophoneWatermark{0, 2}), reader.Snapshot());
  ASSERT_TRUE(ring.Write(Packet(1)));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  EXPECT_EQ((GuestMicrophoneWatermark{1, 2}), *limit);
  const auto packet = reader.Read({kOwner, 1}, guest::media::SessionClock(kOrigin),
                                  *limit);
  ASSERT_TRUE(packet);
  EXPECT_EQ(2u, packet->gap_count);
  EXPECT_EQ(base::Milliseconds(25), packet->gap_duration);
}

// 2A (k), (o): a clean end drains to the watermark; a closed or
// disconnected view counts only what was received and is incomplete.
TEST(GuestMicrophoneRingTest, AudioStreamTerminalDrainsOnlyOnACleanEnd) {
  for (auto reason : {CaptureEndReason::kTrackStopped,
                      CaptureEndReason::kViewClosed,
                      CaptureEndReason::kDisconnected}) {
    GuestMicrophoneRing ring(kOwner, kMapping);
    GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
    ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
    ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
    ring.CommitGap({base::Milliseconds(10), 1});
    ASSERT_TRUE(ring.Write(Packet(1)));
    const auto record = AudioStreamTerminal(
        kOwner, reader, {3, false}, reason, guest::media::SessionClock(kOrigin));
    const bool clean = reason == CaptureEndReason::kTrackStopped;
    EXPECT_EQ(kOwner, record.owner);
    EXPECT_EQ(clean ? 1u : 0u, record.app_packets);
    EXPECT_EQ(clean ? 1u : 0u, record.app_gaps);
    EXPECT_EQ(3u, record.ingress_dropped_packets);
    EXPECT_FALSE(record.downstream_results_final);
    EXPECT_EQ(!clean, record.accounting_incomplete);
    EXPECT_FALSE(record.accounting_invalid);
  }
}

// Loss the app saw before the guest mapped the ring is already on the
// watermark (decision k); the guest maps that ring and the next packet
// carries the gap (Note (2)). A ring with a committed packet isn't mapped.
TEST(GuestMicrophoneRingTest, LossBeforeTheReaderMappedIsOnTheWatermark) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  ring.CommitGap({base::Milliseconds(10), 1});
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));
  EXPECT_EQ((GuestMicrophoneWatermark{0, 1}), reader.Snapshot());
  ASSERT_TRUE(ring.Write(Packet(1)));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  EXPECT_EQ((GuestMicrophoneWatermark{1, 1}), *limit);
  const auto packet =
      reader.Read({kOwner, 1}, guest::media::SessionClock(kOrigin), *limit);
  ASSERT_TRUE(packet);
  EXPECT_EQ(1u, packet->gap_count);
  EXPECT_EQ(base::Milliseconds(10), packet->gap_duration);

  GuestMicrophoneRing written(kOwner, kMapping);
  ASSERT_TRUE(written.Configure(1, kDefaultAudioCapacity));
  ASSERT_TRUE(written.Write(Packet(1)));
  GuestMicrophoneReader late(kOwner, 1, kDefaultAudioCapacity);
  EXPECT_FALSE(late.Map(written.DuplicateRing()));
  EXPECT_TRUE(late.invalid());
}

TEST(GuestMicrophoneRingTest, RejectsInvalidSharedWatermark) {
  GuestMicrophoneRing ring(kOwner, kMapping);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  struct stat stat;
  ASSERT_EQ(0, fstat(ring.DuplicateRing().get(), &stat));
  const base::ScopedFD fd(memfd_create("test-header", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(fd.is_valid());
  ASSERT_EQ(0, ftruncate(fd.get(), stat.st_size));
  void* map = mmap(nullptr, stat.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
  ASSERT_NE(MAP_FAILED, map);
  auto* header = new (map) std::atomic<uint64_t>{0};
  GuestMicrophoneReader backwards(kOwner, 1, kDefaultAudioCapacity);
  GuestMicrophoneReader overflow(kOwner, 1, kDefaultAudioCapacity);
  EXPECT_FALSE(backwards.Map(fd));
  ASSERT_EQ(0, fcntl(fd.get(), F_ADD_SEALS,
                     F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  ASSERT_TRUE(backwards.Map(fd));
  ASSERT_TRUE(overflow.Map(fd));
  header->store(2, std::memory_order_release);
  EXPECT_EQ((GuestMicrophoneWatermark{0, 2}), backwards.Snapshot());
  header->store(1, std::memory_order_release);
  EXPECT_FALSE(backwards.Snapshot());
  EXPECT_TRUE(backwards.invalid());
  header->store(uint64_t{9} << 32, std::memory_order_release);
  EXPECT_FALSE(overflow.Snapshot());
  EXPECT_TRUE(overflow.invalid());
  EXPECT_EQ(0, munmap(map, stat.st_size));
}

TEST(GuestMicrophoneRingTest,
     ResetTimelineAllowsEarlierTimestampWhileDefaultStaysStrict) {
  const guest::media::SessionClock clock(kOrigin);
  GuestMicrophoneRing ring(kOwner, kMapping);
  ASSERT_TRUE(ring.Configure(1, kDefaultAudioCapacity));
  GuestMicrophoneReader reader(kOwner, 1, kDefaultAudioCapacity);
  ASSERT_TRUE(reader.Map(ring.DuplicateRing()));

  const auto t_late = base::TimeTicks() + base::Seconds(5);
  const auto t_early = base::TimeTicks() + base::Seconds(2);
  auto c1 = ring.Write({std::vector<float>(480, 1.0f), t_late, {}, 0});
  ASSERT_TRUE(c1);
  auto l1 = reader.Snapshot();
  ASSERT_TRUE(l1);
  ASSERT_TRUE(reader.Read(*c1, clock, *l1));
  ASSERT_TRUE(ring.Release(*c1));

  // Without ResetTimeline, an earlier timestamp is rejected by the ring.
  EXPECT_FALSE(ring.Write({std::vector<float>(480, 2.0f), t_early, {}, 0}));

  // With ResetTimeline on both ends, the earlier timestamp is accepted.
  ring.ResetTimeline();
  reader.ResetTimeline();
  auto c2 = ring.Write({std::vector<float>(480, 3.0f), t_early, {}, 0});
  ASSERT_TRUE(c2);
  auto l2 = reader.Snapshot();
  ASSERT_TRUE(l2);
  auto p2 = reader.Read(*c2, clock, *l2);
  ASSERT_TRUE(p2);
  EXPECT_EQ(3.0f, p2->planar_pcm[0]);
}

}  // namespace
}  // namespace alloy::capture
