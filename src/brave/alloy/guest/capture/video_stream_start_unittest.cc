// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/video_stream_start.h"

#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr VideoStreamFormat kFirst{{640, 480, VideoPixelFormat::kArgb8888}, 30};
constexpr VideoStreamFormat kSecond{{320, 240, VideoPixelFormat::kNv12}, 15};

class VideoStreamStartTest : public testing::Test {
 protected:
  scoped_refptr<VideoStreamStart> MakeStart(
      std::optional<VideoStreamFormat> requested = kFirst) {
    return base::MakeRefCounted<VideoStreamStart>(
        requested,
        base::SequencedTaskRunner::GetCurrentDefault(),
        base::BindOnce(&VideoStreamStartTest::Record, base::Unretained(this)));
  }

  void Record(VideoStreamStart::Result result) {
    results_.push_back(std::move(result));
  }

  base::test::SingleThreadTaskEnvironment tasks_;
  std::vector<VideoStreamStart::Result> results_;
};

TEST_F(VideoStreamStartTest, InvalidStartedDoesNotConsumeStart) {
  auto stream = MakeStart();
  auto wrong_rate = kFirst;
  wrong_rate.frame_rate = 15;
  EXPECT_FALSE(stream->Started(wrong_rate, 2));
  // Chromium selected kFirst, even though the device also advertises kSecond.
  EXPECT_FALSE(stream->Started(kSecond, 2));
  EXPECT_FALSE(stream->Started(kFirst, 1));
  EXPECT_FALSE(stream->Started(kFirst, 9));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(results_.empty());

  ASSERT_TRUE(stream->Started(kFirst, 8));
  EXPECT_FALSE(stream->Started(kFirst, 2));
  EXPECT_FALSE(stream->Fail(CaptureStartFailure::kBusy));
  EXPECT_TRUE(results_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(results_.size(), 1u);
  ASSERT_TRUE(results_[0].has_value());
  EXPECT_EQ(results_[0].value(), (VideoStartSettings{kFirst, 8}));
}

TEST_F(VideoStreamStartTest, DisplayStartAcceptsAnyValidFormatOnce) {
  auto stream = MakeStart(std::nullopt);
  EXPECT_FALSE(stream->Started({{0, 480, VideoPixelFormat::kArgb8888}, 30}, 2));
  EXPECT_FALSE(stream->Started({{640, 480, VideoPixelFormat::kArgb8888}, 0}, 2));
  EXPECT_FALSE(stream->Started(kSecond, 9));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(results_.empty());
  ASSERT_TRUE(stream->Started(kSecond, 4));
  EXPECT_FALSE(stream->Started(kFirst, 4));
  tasks_.RunUntilIdle();
  ASSERT_EQ(1u, results_.size());
  EXPECT_EQ((VideoStartSettings{kSecond, 4}), results_[0].value());
}

TEST_F(VideoStreamStartTest, FailConsumesPendingStartAndPreservesReason) {
  for (auto reason : {CaptureStartFailure::kBusy, CaptureStartFailure::kNotFound,
                      CaptureStartFailure::kNotAllowed,
                      CaptureStartFailure::kError}) {
    auto stream = MakeStart();
    EXPECT_FALSE(stream->Started(kFirst, 0));
    ASSERT_TRUE(stream->Fail(reason));
    EXPECT_FALSE(stream->Fail(reason));
    EXPECT_FALSE(stream->Started(kFirst, 2));
    EXPECT_TRUE(results_.empty());
    tasks_.RunUntilIdle();
    ASSERT_EQ(results_.size(), 1u);
    ASSERT_FALSE(results_[0].has_value());
    EXPECT_EQ(results_[0].error(), reason);
    results_.clear();
  }
}

TEST_F(VideoStreamStartTest, CancelRefusesLateAndQueuedAnswers) {
  auto pending = MakeStart();
  pending->Cancel();
  pending->Cancel();
  EXPECT_FALSE(pending->Started(kFirst, 2));
  EXPECT_FALSE(pending->Fail(CaptureStartFailure::kError));

  auto queued = MakeStart();
  ASSERT_TRUE(queued->Started(kFirst, 2));
  queued->Cancel();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(results_.empty());
}

// Gap 5: a valid Started creates the attached front's pool before the answer
// is posted, so the app can acquire at once; invalid arguments don't. A pool
// that can't be created answers ERROR.
TEST_F(VideoStreamStartTest, StartedConfiguresTheFrontBeforeTheAnswer) {
  const auto front_for = [](std::optional<VideoStreamFormat> format) {
    std::optional<std::vector<VideoFrameFormat>> formats;
    if (format) {
      formats.emplace({format->frame});
    }
    return base::MakeRefCounted<VideoStreamFront>(
        base::SequencedTaskRunner::GetCurrentDefault(),
        guest::Owner{1, 2, 3, 4}, std::move(formats),
        base::DoNothingAs<void(scoped_refptr<VideoStreamFront>,
                               SubmittedVideoFrame)>());
  };
  auto stream = MakeStart();
  auto front = front_for(kFirst);
  stream->AttachFront(front);
  EXPECT_EQ(front, stream->front());
  EXPECT_FALSE(stream->Started(kFirst, 9));
  EXPECT_FALSE(front->configured());
  ASSERT_TRUE(stream->Started(kFirst, 2));
  EXPECT_TRUE(front->configured());
  EXPECT_TRUE(front->Acquire(kFirst.frame));
  EXPECT_TRUE(results_.empty());

  auto refused = MakeStart(std::nullopt);
  auto ended = front_for(std::nullopt);
  ended->End();
  refused->AttachFront(ended);
  ASSERT_TRUE(refused->Started(kSecond, 2));
  tasks_.RunUntilIdle();
  ASSERT_EQ(2u, results_.size());
  EXPECT_TRUE(results_[0].has_value());
  ASSERT_FALSE(results_[1].has_value());
  EXPECT_EQ(CaptureStartFailure::kError, results_[1].error());
}

}  // namespace
}  // namespace alloy::capture
