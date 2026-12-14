// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/audio_stream_start.h"

#include <vector>

#include "base/functional/bind.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

TEST(AudioStreamStartTest, InvalidSettingsLeaveTheStartPending) {
  base::test::SingleThreadTaskEnvironment tasks;
  std::vector<AudioStreamStart::Result> results;
  auto start = base::MakeRefCounted<AudioStreamStart>(
      base::SequencedTaskRunner::GetCurrentDefault(),
      base::BindLambdaForTesting(
          [&](AudioStreamStart::Result result) { results.push_back(result); }));
  EXPECT_FALSE(start->Started(3, 8));
  EXPECT_FALSE(start->Started(2, 7));
  EXPECT_FALSE(start->Started(2, 65));
  tasks.RunUntilIdle();
  EXPECT_TRUE(results.empty());
  ASSERT_TRUE(start->Started(2, 64));
  EXPECT_FALSE(start->Fail(CaptureStartFailure::kBusy));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, results.size());
  EXPECT_EQ((AudioStartSettings{2, 64}), results[0].value());
}

TEST(AudioStreamStartTest, FailConsumesAndCancelRefusesLateAnswers) {
  base::test::SingleThreadTaskEnvironment tasks;
  std::vector<AudioStreamStart::Result> results;
  auto record = base::BindLambdaForTesting(
      [&](AudioStreamStart::Result result) { results.push_back(result); });
  auto failed = base::MakeRefCounted<AudioStreamStart>(
      base::SequencedTaskRunner::GetCurrentDefault(), record);
  ASSERT_TRUE(failed->Fail(CaptureStartFailure::kNotFound));
  EXPECT_FALSE(failed->Started(1, 8));
  auto cancelled = base::MakeRefCounted<AudioStreamStart>(
      base::SequencedTaskRunner::GetCurrentDefault(), record);
  cancelled->Cancel();
  EXPECT_FALSE(cancelled->Started(1, 8));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, results.size());
  EXPECT_EQ(CaptureStartFailure::kNotFound, results[0].error());
}

// Clarification 4: a microphone start must keep the device's channel count.
// A mismatch leaves the start pending, as any invalid Started does.
TEST(AudioStreamStartTest, RequiredChannelsMustMatch) {
  base::test::SingleThreadTaskEnvironment tasks;
  std::vector<AudioStreamStart::Result> results;
  auto start = base::MakeRefCounted<AudioStreamStart>(
      2, base::SequencedTaskRunner::GetCurrentDefault(),
      base::BindLambdaForTesting(
          [&](AudioStreamStart::Result result) { results.push_back(result); }));
  EXPECT_FALSE(start->Started(1, 8));
  tasks.RunUntilIdle();
  EXPECT_TRUE(results.empty());
  ASSERT_TRUE(start->Started(2, 16));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, results.size());
  EXPECT_EQ((AudioStartSettings{2, 16}), results[0].value());
}

}  // namespace
}  // namespace alloy::capture
