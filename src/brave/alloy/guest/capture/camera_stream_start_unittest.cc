// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_stream_start.h"

#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr CameraFormat kFirst{{640, 480, VideoPixelFormat::kArgb8888}, 30};
constexpr CameraFormat kSecond{{320, 240, VideoPixelFormat::kNv12}, 15};

class CameraStreamStartTest : public testing::Test {
 protected:
  scoped_refptr<CameraStreamStart> MakeStart() {
    return base::MakeRefCounted<CameraStreamStart>(
        kFirst,
        base::SequencedTaskRunner::GetCurrentDefault(),
        base::BindOnce(&CameraStreamStartTest::Record, base::Unretained(this)));
  }

  void Record(CameraStreamStart::Result result) {
    results_.push_back(std::move(result));
  }

  base::test::SingleThreadTaskEnvironment tasks_;
  std::vector<CameraStreamStart::Result> results_;
};

TEST_F(CameraStreamStartTest, InvalidStartedDoesNotConsumeStart) {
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
  EXPECT_FALSE(stream->Fail(CameraStartFailure::kBusy));
  EXPECT_TRUE(results_.empty());
  tasks_.RunUntilIdle();
  ASSERT_EQ(results_.size(), 1u);
  ASSERT_TRUE(results_[0].has_value());
  EXPECT_EQ(results_[0].value(), (CameraStartSettings{kFirst, 8}));
}

TEST_F(CameraStreamStartTest, FailConsumesPendingStartAndPreservesReason) {
  for (auto reason : {CameraStartFailure::kBusy, CameraStartFailure::kNotFound,
                      CameraStartFailure::kNotAllowed,
                      CameraStartFailure::kError}) {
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

TEST_F(CameraStreamStartTest, CancelRefusesLateAndQueuedAnswers) {
  auto pending = MakeStart();
  pending->Cancel();
  pending->Cancel();
  EXPECT_FALSE(pending->Started(kFirst, 2));
  EXPECT_FALSE(pending->Fail(CameraStartFailure::kError));

  auto queued = MakeStart();
  ASSERT_TRUE(queued->Started(kFirst, 2));
  queued->Cancel();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(results_.empty());
}

}  // namespace
}  // namespace alloy::capture
