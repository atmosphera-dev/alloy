// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_stream_front.h"

#include <vector>

#include "base/synchronization/waitable_event.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/threading/thread.h"
#include "brave/alloy/guest/capture/camera_catalog.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {
using Submit = VideoFramePool::SubmitResult;
constexpr guest::Owner kOwner{1, 2, 3, 4};
constexpr VideoFrameFormat kArgb{4, 2, VideoPixelFormat::kArgb8888};
constexpr VideoFrameFormat kFormats[] = {kArgb};
constexpr auto kTime = base::TimeTicks() + base::Seconds(2);

class VideoStreamFrontTest : public testing::Test {
 protected:
  scoped_refptr<VideoStreamFront> MakeUnconfigured(
      std::optional<std::vector<VideoFrameFormat>> formats =
          std::vector<VideoFrameFormat>(std::begin(kFormats),
                                        std::end(kFormats))) {
    return base::MakeRefCounted<VideoStreamFront>(
        tasks_.GetMainThreadTaskRunner(), kOwner, std::move(formats),
        base::BindLambdaForTesting(
            [this](scoped_refptr<VideoStreamFront>, SubmittedVideoFrame frame) {
              delivered_.push_back(frame);
            }));
  }
  scoped_refptr<VideoStreamFront> Make(size_t capacity) {
    auto front = MakeUnconfigured();
    EXPECT_TRUE(front->Configure(capacity));
    return front;
  }

  // One whole ARGB frame filled with |value|, submitted at |time|.
  Submit Frame(VideoStreamFront& front, uint8_t value, base::TimeTicks time) {
    const auto slot = front.Acquire(kArgb);
    if (!slot) {
      return Submit::kEnded;
    }
    const std::vector<uint8_t> pixels(4 * 4 * 2, value);
    EXPECT_TRUE(front.WritePlane(slot->credit, 0, pixels, 16, 16, 2));
    return front.Submit(slot->credit, time, VideoColorSpace::kBt709Limited);
  }

  base::test::TaskEnvironment tasks_;
  std::vector<SubmittedVideoFrame> delivered_;
};

// Frames submitted on another thread reach the sequence in submit order,
// and no producer call waits for it. Busy slots are counted drops.
TEST_F(VideoStreamFrontTest, AnyThreadFramesArriveInOrderWithoutWaiting) {
  auto front = Make(2);
  base::Thread producer("producer");
  ASSERT_TRUE(producer.Start());
  std::vector<Submit> results;
  bool third_busy = false;
  base::WaitableEvent done;
  producer.task_runner()->PostTask(
      FROM_HERE, base::BindLambdaForTesting([&] {
        results.push_back(Frame(*front, 1, kTime));
        results.push_back(Frame(*front, 2, kTime + base::Milliseconds(1)));
        third_busy = !front->Acquire(kArgb) && !front->ended();
        done.Signal();
      }));
  done.Wait();
  EXPECT_EQ((std::vector{Submit::kAccepted, Submit::kAccepted}), results);
  EXPECT_TRUE(third_busy);
  EXPECT_EQ(1u, front->busy_drops());
  EXPECT_TRUE(delivered_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(2u, delivered_.size());
  EXPECT_EQ(1, front->Read(delivered_[0].slot.credit)[0]);
  EXPECT_EQ(2, front->Read(delivered_[1].slot.credit)[0]);
  EXPECT_EQ(kArgb, delivered_[1].slot.format);
  EXPECT_TRUE(front->ReleaseSlot(delivered_[0].slot.credit));
  EXPECT_TRUE(front->Acquire(kArgb));
}

// A capture time before the last frame's is INVALID and returns the slot.
TEST_F(VideoStreamFrontTest, ATimeGoingBackwardsIsInvalid) {
  auto front = Make(2);
  EXPECT_EQ(Submit::kAccepted, Frame(*front, 1, kTime));
  EXPECT_EQ(Submit::kInvalid, Frame(*front, 2, kTime - base::Milliseconds(1)));
  EXPECT_TRUE(front->Acquire(kArgb));
  tasks_.RunUntilIdle();
  EXPECT_EQ(1u, delivered_.size());
}

// Clarification 3 and the end: a muted frame is accepted but not
// delivered; after End, Acquire is null with ended() and held slots can
// still be released.
TEST_F(VideoStreamFrontTest, MutedFramesAreNotDeliveredAndEndedRefuses) {
  auto front = Make(2);
  ASSERT_TRUE(front->SetMuted(true));
  EXPECT_EQ(Submit::kAccepted, Frame(*front, 1, kTime));
  ASSERT_TRUE(front->SetMuted(false));
  const auto held = front->Acquire(kArgb);
  ASSERT_TRUE(held);
  front->End();
  EXPECT_TRUE(front->ended());
  EXPECT_FALSE(front->Acquire(kArgb));
  EXPECT_EQ(0u, front->busy_drops());
  EXPECT_EQ(Submit::kEnded,
            front->Submit(held->credit, kTime, VideoColorSpace::kBt709Limited));
  front->Abandon(held->credit);
  tasks_.RunUntilIdle();
  EXPECT_TRUE(delivered_.empty());
}

// Before Configure nothing can be acquired and nothing counts as a drop;
// Configure creates the pool once (camera formats or any display format),
// and an ended front can't be configured.
TEST_F(VideoStreamFrontTest, ConfigureCreatesThePoolOnce) {
  auto front = MakeUnconfigured();
  EXPECT_FALSE(front->configured());
  EXPECT_FALSE(front->Acquire(kArgb));
  EXPECT_FALSE(front->ended());
  EXPECT_EQ(0u, front->busy_drops());
  EXPECT_FALSE(front->Configure(1));  // Below the video capacity range.
  ASSERT_TRUE(front->Configure(2));
  EXPECT_FALSE(front->Configure(8));  // Once.
  EXPECT_TRUE(front->Acquire(kArgb));
  EXPECT_FALSE(front->Acquire({8, 8, VideoPixelFormat::kArgb8888}));

  auto display = MakeUnconfigured(std::nullopt);
  ASSERT_TRUE(display->Configure(2));
  EXPECT_TRUE(display->Acquire({8, 8, VideoPixelFormat::kNv12}));

  auto ended = MakeUnconfigured();
  ended->End();
  EXPECT_FALSE(ended->Configure(2));
  EXPECT_TRUE(ended->ended());
}

// A mute set before Configure holds for the pool it creates.
TEST_F(VideoStreamFrontTest, MuteBeforeConfigureHolds) {
  auto front = MakeUnconfigured();
  EXPECT_TRUE(front->SetMuted(true));
  EXPECT_FALSE(front->SetMuted(true));
  ASSERT_TRUE(front->Configure(2));
  EXPECT_EQ(Submit::kAccepted, Frame(*front, 1, kTime));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(delivered_.empty());
}

// WriteVideoFrame copies every plane and submits; a wrong plane count or a
// short plane returns the slot.
TEST_F(VideoStreamFrontTest, WriteVideoFrameCopiesAndSubmits) {
  auto front = Make(2);
  const std::vector<uint8_t> pixels(4 * 4 * 2, 7);
  const VideoPlaneCopy plane{pixels, 16};
  EXPECT_FALSE(WriteVideoFrame(*front, kArgb, {}, kTime,
                               VideoColorSpace::kBt709Limited));
  const VideoPlaneCopy short_plane{base::span(pixels).first(8u), 16};
  EXPECT_FALSE(WriteVideoFrame(*front, kArgb, base::span(&short_plane, 1u),
                               kTime, VideoColorSpace::kBt709Limited));
  EXPECT_TRUE(WriteVideoFrame(*front, kArgb, base::span(&plane, 1u), kTime,
                              VideoColorSpace::kBt601Full));
  EXPECT_TRUE(front->Acquire(kArgb));  // The short write's slot came back.
  tasks_.RunUntilIdle();
  ASSERT_EQ(1u, delivered_.size());
  EXPECT_EQ(7, front->Read(delivered_[0].slot.credit)[0]);
  EXPECT_EQ(VideoColorSpace::kBt601Full, delivered_[0].color_space);
}

TEST_F(VideoStreamFrontTest, IncompletePlaneSubmitAbandonsLeaseAndPreservesCapacity) {
  constexpr VideoFrameFormat kNv12{4, 4, VideoPixelFormat::kNv12};
  auto front = MakeUnconfigured(std::vector<VideoFrameFormat>{kNv12});
  ASSERT_TRUE(front->Configure(2));
  const std::vector<uint8_t> luma(4 * 4, 1);
  const std::vector<uint8_t> chroma(4 * 2, 2);
  // Submit twice without writing the chroma plane: neither should leak a slot.
  for (int i = 0; i < 3; ++i) {
    auto slot = front->Acquire(kNv12);
    ASSERT_TRUE(slot) << i;
    ASSERT_TRUE(front->WritePlane(slot->credit, 0, luma, 4, 4, 4));
    EXPECT_EQ(Submit::kInvalid,
              front->Submit(slot->credit, kTime + base::Milliseconds(i),
                            VideoColorSpace::kBt709Limited));
  }
  auto valid = front->Acquire(kNv12);
  ASSERT_TRUE(valid);
  ASSERT_TRUE(front->WritePlane(valid->credit, 0, luma, 4, 4, 4));
  ASSERT_TRUE(front->WritePlane(valid->credit, 1, chroma, 4, 4, 2));
  EXPECT_EQ(Submit::kAccepted,
            front->Submit(valid->credit, kTime + base::Milliseconds(10),
                          VideoColorSpace::kBt709Limited));
}

TEST(VideoColorSpaceTest, ArgbIsSrgbAndYuvFollowsTheFrame) {
  EXPECT_EQ(gfx::ColorSpace::CreateSRGB(),
            ToChromiumColorSpace(VideoPixelFormat::kArgb8888,
                                 VideoColorSpace::kBt601Full));
  EXPECT_EQ(gfx::ColorSpace::CreateREC709(),
            ToChromiumColorSpace(VideoPixelFormat::kNv12,
                                 VideoColorSpace::kBt709Limited));
  EXPECT_EQ(gfx::ColorSpace::CreateREC601(),
            ToChromiumColorSpace(VideoPixelFormat::kYuy2,
                                 VideoColorSpace::kBt601Limited));
  EXPECT_EQ(gfx::ColorSpace::CreateJpeg(),
            ToChromiumColorSpace(VideoPixelFormat::kNv12,
                                 VideoColorSpace::kBt601Full));
  EXPECT_EQ(gfx::ColorSpace::RangeID::FULL,
            ToChromiumColorSpace(VideoPixelFormat::kNv12,
                                 VideoColorSpace::kBt709Full)
                .GetRangeID());
}

}  // namespace
}  // namespace alloy::capture
