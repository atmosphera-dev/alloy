// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_frame_pool.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <memory>
#include <vector>

#include "base/check.h"
#include "base/check_op.h"
#include "base/compiler_specific.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{1, 2, 3, 4};
constexpr VideoFrameFormat kArgb{4, 2, VideoPixelFormat::kArgb8888};
constexpr VideoFrameFormat kNv12{6, 4, VideoPixelFormat::kNv12};
constexpr VideoFrameFormat kYuy2{4, 2, VideoPixelFormat::kYuy2};
constexpr VideoFrameFormat kFormats[] = {kArgb, kNv12, kYuy2};

TEST(VideoFramePoolTest, LimitsCreditsAndReturnsOnlyOriginalLease) {
  EXPECT_FALSE(VideoFramePool::Create(kOwner, 1, kFormats));
  EXPECT_FALSE(VideoFramePool::Create(kOwner, 9, kFormats));
  for (size_t capacity = 2; capacity <= 8; ++capacity) {
    auto pool = VideoFramePool::Create(kOwner, capacity, kFormats);
    ASSERT_TRUE(pool);
    std::vector<VideoFrameCredit> holds;
    for (size_t i = 0; i < capacity; ++i) {
      auto slot = pool->Acquire(kArgb);
      ASSERT_TRUE(slot);
      holds.push_back(slot->credit);
    }
    EXPECT_FALSE(pool->Acquire(kNv12));
    EXPECT_EQ(1u, pool->dropped());
    auto wrong_owner = holds.front();
    ++wrong_owner.owner.generation;
    EXPECT_FALSE(pool->Abandon(wrong_owner));
    EXPECT_FALSE(pool->Release(holds.front()));
    EXPECT_TRUE(pool->Abandon(holds.front()));
    auto replacement = pool->Acquire(kNv12);
    ASSERT_TRUE(replacement);
    EXPECT_EQ(kNv12, replacement->format);
    EXPECT_EQ(holds.front().slot, replacement->credit.slot);
    EXPECT_NE(holds.front().token, replacement->credit.token);
    EXPECT_FALSE(pool->Abandon(holds.front()));
  }
}

TEST(VideoFramePoolTest, CopiesStridedPlanesAndDoesNotExposeWritableMemory) {
  auto pool = VideoFramePool::Create(kOwner, 2, kFormats);
  ASSERT_TRUE(pool);
  const auto slot = pool->Acquire(kNv12);
  ASSERT_TRUE(slot);
  const auto layout = VideoFrameLayout::ForFormat(slot->format);
  ASSERT_TRUE(layout);
  ASSERT_EQ(2u, layout->plane_count);
  constexpr uint8_t kY[] = {1,  2,  3,  4,  5,  6,  0, 0,
                            7,  8,  9, 10, 11, 12,  0, 0,
                           13, 14, 15, 16, 17, 18,  0, 0,
                           19, 20, 21, 22, 23, 24};
  constexpr uint8_t kUv[] = {31, 32, 33, 34, 35, 36,
                            37, 38, 39, 40, 41, 42};
  EXPECT_FALSE(pool->WritePlane(slot->credit, 0, kY, 8, 5, 4));
  EXPECT_FALSE(pool->WritePlane(slot->credit, 0, kY, 9, 6, 4));
  EXPECT_TRUE(pool->WritePlane(slot->credit, 0, kY, 8, 6, 4));
  EXPECT_TRUE(pool->WritePlane(slot->credit, 1, kUv, 6, 6, 2));
  EXPECT_TRUE(pool->Read(slot->credit).empty());
  EXPECT_FALSE(pool->DuplicateHandle(slot->credit).is_valid());
  EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted, pool->Submit(slot->credit));
  EXPECT_EQ(VideoFramePool::SubmitResult::kInvalid, pool->Submit(slot->credit));
  EXPECT_FALSE(pool->WritePlane(slot->credit, 0, kY, 8, 6, 4));
  auto bytes = pool->Read(slot->credit);
  ASSERT_EQ(36u, bytes.size());
  for (size_t i = 0; i < 24; ++i) {
    EXPECT_EQ(i + 1, bytes[i]);
  }
  EXPECT_EQ(base::span(kUv), bytes.subspan(24u));
  auto fd = pool->DuplicateHandle(slot->credit);
  ASSERT_TRUE(fd.is_valid());
  EXPECT_EQ(MAP_FAILED, mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd.get(), 0));
  uint8_t last_byte = 0;
  ASSERT_EQ(1, pread(fd.get(), &last_byte, 1, 35));
  EXPECT_EQ(42u, last_byte);
  EXPECT_FALSE(pool->Abandon(slot->credit));
  EXPECT_TRUE(pool->Release(slot->credit));
  EXPECT_FALSE(pool->Release(slot->credit));
}

TEST(VideoFramePoolTest, RefusesMissingPlanesAndRetiresWithoutStealingCredits) {
  auto pool = VideoFramePool::Create(kOwner, 2, kFormats);
  ASSERT_TRUE(pool);
  EXPECT_FALSE(pool->Acquire({2, 2, VideoPixelFormat::kArgb8888}));
  const auto incomplete = pool->Acquire(kNv12);
  ASSERT_TRUE(incomplete);
  EXPECT_EQ(VideoFramePool::SubmitResult::kInvalid,
            pool->Submit(incomplete->credit));
  EXPECT_FALSE(pool->WritePlane(incomplete->credit, 0, {}, 0, 0, 0));
  EXPECT_FALSE(pool->Release(incomplete->credit));
  EXPECT_TRUE(pool->Abandon(incomplete->credit));
  const auto submitted = pool->Acquire(kYuy2);
  ASSERT_TRUE(submitted);
  constexpr uint8_t kPacked[16] = {};
  EXPECT_TRUE(pool->WritePlane(submitted->credit, 0, kPacked, 8, 8, 2));
  EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool->Submit(submitted->credit));
  const auto pending = pool->Acquire(kArgb);
  ASSERT_TRUE(pending);
  pool->Retire();
  EXPECT_TRUE(pool->ended());
  EXPECT_FALSE(pool->Acquire(kArgb));
  EXPECT_EQ(VideoFramePool::SubmitResult::kEnded, pool->Submit(pending->credit));
  EXPECT_TRUE(pool->Abandon(pending->credit));
  EXPECT_EQ(16u, pool->Read(submitted->credit).size());
  EXPECT_TRUE(pool->Release(submitted->credit));
}

TEST(VideoFramePoolTest, DropsAndCountsMutedSubmissionsWithoutHoldingCredit) {
  auto pool = VideoFramePool::Create(kOwner, 2, kFormats);
  ASSERT_TRUE(pool);
  const auto held = pool->Acquire(kArgb);
  ASSERT_TRUE(held);
  constexpr uint8_t kPicture[32] = {};
  ASSERT_TRUE(pool->WritePlane(held->credit, 0, kPicture, 16, 16, 2));

  EXPECT_TRUE(pool->SetMuted(true));
  EXPECT_FALSE(pool->SetMuted(true));
  EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted, pool->Submit(held->credit));
  EXPECT_EQ(1u, pool->dropped());
  EXPECT_TRUE(pool->Read(held->credit).empty());
  EXPECT_FALSE(pool->DuplicateHandle(held->credit).is_valid());
  EXPECT_EQ(VideoFramePool::SubmitResult::kInvalid, pool->Submit(held->credit));
  EXPECT_EQ(1u, pool->dropped());

  EXPECT_TRUE(pool->SetMuted(false));
  EXPECT_FALSE(pool->SetMuted(false));
  const auto fresh = pool->Acquire(kArgb);
  ASSERT_TRUE(fresh);
  EXPECT_EQ(held->credit.slot, fresh->credit.slot);
  EXPECT_NE(held->credit.token, fresh->credit.token);
  ASSERT_TRUE(pool->WritePlane(fresh->credit, 0, kPicture, 16, 16, 2));
  EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool->Submit(fresh->credit));
  EXPECT_EQ(base::span(kPicture), pool->Read(fresh->credit));
  EXPECT_TRUE(pool->Release(fresh->credit));

  pool->Retire();
  EXPECT_FALSE(pool->SetMuted(true));
}

// What a receiver sees in a slot that it was given once and kept mapped.
class KeptMapping {
 public:
  explicit KeptMapping(base::ScopedFD fd) {
    void* bytes = mmap(nullptr, kBytes, PROT_READ, MAP_SHARED, fd.get(), 0);
    CHECK_NE(MAP_FAILED, bytes);
    bytes_ = static_cast<const uint8_t*>(bytes);
  }
  ~KeptMapping() { munmap(const_cast<uint8_t*>(bytes_), kBytes); }
  std::vector<uint8_t> Now() const {
    // SAFETY: the constructor mapped kBytes.
    const auto bytes = UNSAFE_BUFFERS(base::span(bytes_, kBytes));
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
  }
  static constexpr size_t kBytes = 32;

 private:
  const uint8_t* bytes_;
};

class MutedFramePoolTest : public testing::Test {
 protected:
  void SetUp() override {
    pool_ = VideoFramePool::Create(kOwner, 2, kFormats);
    ASSERT_TRUE(pool_);
    const auto first = Acquire();
    ASSERT_TRUE(Write(first, 0x11));
    ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted, pool_->Submit(first));
    kept_ = std::make_unique<KeptMapping>(pool_->DuplicateHandle(first));
    ASSERT_TRUE(pool_->Release(first));
    ASSERT_EQ(Picture(0x11), kept_->Now());
  }
  // The next frame uses the slot that the receiver still sees.
  VideoFrameCredit Acquire() {
    const auto slot = pool_->Acquire(kArgb);
    CHECK(slot);
    EXPECT_EQ(0u, slot->credit.slot);
    return slot->credit;
  }
  static std::vector<uint8_t> Picture(uint8_t value) {
    return std::vector<uint8_t>(KeptMapping::kBytes, value);
  }
  bool Write(VideoFrameCredit credit, uint8_t value) {
    return pool_->WritePlane(credit, 0, Picture(value), 16, 16, 2);
  }
  void ExpectDropped(VideoFrameCredit credit) {
    const auto dropped = pool_->dropped();
    EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted, pool_->Submit(credit));
    EXPECT_EQ(dropped + 1, pool_->dropped());
    EXPECT_TRUE(pool_->Read(credit).empty());
    EXPECT_FALSE(pool_->DuplicateHandle(credit).is_valid());
  }
  std::unique_ptr<VideoFramePool> pool_;
  std::unique_ptr<KeptMapping> kept_;
};

TEST_F(MutedFramePoolTest, NoByteWrittenWhileMutedReachesAKeptMapping) {
  ASSERT_TRUE(pool_->SetMuted(true));
  const auto muted = Acquire();
  EXPECT_FALSE(pool_->WritePlane(muted, 0, Picture(0x22), 16, 15, 2));
  EXPECT_TRUE(Write(muted, 0x22));
  EXPECT_EQ(Picture(0x11), kept_->Now());
  ExpectDropped(muted);
  EXPECT_EQ(Picture(0x11), kept_->Now());
}

TEST_F(MutedFramePoolTest, AMuteWipesAndDropsTheFrameThatWasBegunBefore) {
  const auto begun = Acquire();
  ASSERT_TRUE(Write(begun, 0x22));
  ASSERT_EQ(Picture(0x22), kept_->Now());
  ASSERT_TRUE(pool_->SetMuted(true));
  EXPECT_EQ(Picture(0), kept_->Now());
  ASSERT_TRUE(pool_->SetMuted(false));
  EXPECT_TRUE(Write(begun, 0x33));
  EXPECT_EQ(Picture(0), kept_->Now());
  ExpectDropped(begun);
}

TEST_F(MutedFramePoolTest, AFrameWrittenDuringAMuteStaysDroppedAfterIt) {
  ASSERT_TRUE(pool_->SetMuted(true));
  const auto written = Acquire();
  const auto untouched = pool_->Acquire(kArgb);
  ASSERT_TRUE(untouched);
  EXPECT_TRUE(Write(written, 0x22));
  ASSERT_TRUE(pool_->SetMuted(false));
  ExpectDropped(written);
  EXPECT_EQ(Picture(0x11), kept_->Now());
  // Nothing of this one was written before the mute ended.
  EXPECT_TRUE(Write(untouched->credit, 0x33));
  EXPECT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool_->Submit(untouched->credit));
  EXPECT_EQ(base::span(Picture(0x33)), pool_->Read(untouched->credit));
}

TEST(VideoFramePoolTest, DisplayFramesChangeSizeAndFormatPerFrame) {
  EXPECT_FALSE(VideoFramePool::CreateForDisplay(kOwner, 1));
  auto pool = VideoFramePool::CreateForDisplay(kOwner, 2);
  ASSERT_TRUE(pool);
  EXPECT_FALSE(pool->Acquire({0, 2, VideoPixelFormat::kArgb8888}));
  const std::vector<uint8_t> small(4 * 2 * 4, 7);
  auto first = pool->Acquire(kArgb);
  ASSERT_TRUE(first);
  ASSERT_TRUE(pool->WritePlane(first->credit, 0, small, 16, 16, 2));
  ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted, pool->Submit(first->credit));
  EXPECT_EQ(small, std::vector<uint8_t>(pool->Read(first->credit).begin(),
                                        pool->Read(first->credit).end()));
  // A larger frame in another format while the first is still held.
  constexpr VideoFrameFormat kLarge{64, 48, VideoPixelFormat::kNv12};
  auto second = pool->Acquire(kLarge);
  ASSERT_TRUE(second);
  const std::vector<uint8_t> luma(64 * 48, 9), chroma(64 * 24, 5);
  ASSERT_TRUE(pool->WritePlane(second->credit, 0, luma, 64, 64, 48));
  ASSERT_TRUE(pool->WritePlane(second->credit, 1, chroma, 64, 64, 24));
  ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool->Submit(second->credit));
  EXPECT_EQ(64u * 48 * 3 / 2, pool->Read(second->credit).size());
  // Both slots are held: the next frame is dropped and counted.
  EXPECT_FALSE(pool->Acquire(kArgb));
  EXPECT_EQ(1u, pool->dropped());
  // The first slot grows when reused for the larger frame; its old lease
  // stays invalid.
  ASSERT_TRUE(pool->Release(first->credit));
  auto grown = pool->Acquire(kLarge);
  ASSERT_TRUE(grown);
  EXPECT_EQ(first->credit.slot, grown->credit.slot);
  EXPECT_FALSE(pool->Release(first->credit));
  ASSERT_TRUE(pool->WritePlane(grown->credit, 0, luma, 64, 64, 48));
  ASSERT_TRUE(pool->WritePlane(grown->credit, 1, chroma, 64, 64, 24));
  ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted, pool->Submit(grown->credit));
  EXPECT_TRUE(pool->DuplicateHandle(grown->credit).is_valid());
}

TEST(VideoFramePoolTest, AcquirePrefersExistingFittingFreeSlotBeforeGrowing) {
  auto pool = VideoFramePool::CreateForDisplay(kOwner, 2);
  ASSERT_TRUE(pool);
  const std::vector<uint8_t> small(4 * 2 * 4, 7);
  auto first = pool->Acquire(kArgb);
  ASSERT_TRUE(first);
  ASSERT_TRUE(pool->WritePlane(first->credit, 0, small, 16, 16, 2));
  ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool->Submit(first->credit));

  constexpr VideoFrameFormat kLarge{64, 48, VideoPixelFormat::kNv12};
  const std::vector<uint8_t> luma(64 * 48, 9), chroma(64 * 24, 5);
  auto second = pool->Acquire(kLarge);
  ASSERT_TRUE(second);
  ASSERT_TRUE(pool->WritePlane(second->credit, 0, luma, 64, 64, 48));
  ASSERT_TRUE(pool->WritePlane(second->credit, 1, chroma, 64, 64, 24));
  ASSERT_EQ(VideoFramePool::SubmitResult::kAccepted,
            pool->Submit(second->credit));

  ASSERT_TRUE(pool->Release(first->credit));
  ASSERT_TRUE(pool->Release(second->credit));

  // Slot 1 already fits kLarge; Acquire must reuse it instead of growing slot 0.
  auto reused = pool->Acquire(kLarge);
  ASSERT_TRUE(reused);
  EXPECT_EQ(second->credit.slot, reused->credit.slot);
}

}  // namespace
}  // namespace alloy::capture
