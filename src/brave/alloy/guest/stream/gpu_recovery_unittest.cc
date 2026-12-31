// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/gpu_recovery.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::stream {
namespace {
const base::TimeTicks kStart = base::TimeTicks() + base::Seconds(1);
constexpr GpuRecovery::Service kHardware{1, 1, true};
constexpr GpuRecovery::Service kReplacement{2, 1, true};
constexpr GpuRecovery::Service kSoftware{3, 2, false};
constexpr GpuRecovery::Budget kHardwareBudget{3, base::Minutes(5)};
constexpr GpuRecovery::Budget kDisplayBudget{3, base::Minutes(10)};

TEST(GuestGpuRecovery, ResetNeedsReplacementAndCpuProgress) {
  GpuRecovery recovery(true);
  recovery.ProcessCrashed(kHardware, kHardwareBudget, kStart);
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kCpu);
  EXPECT_FALSE(recovery.BeginRetry(kReplacement, kStart, false));
  EXPECT_FALSE(recovery.BeginRetry({}, kStart, true));
  EXPECT_FALSE(recovery.BeginRetry(kHardware, kStart, true));
  EXPECT_FALSE(recovery.BeginRetry(kSoftware, kStart, true));
  ASSERT_TRUE(recovery.BeginRetry(kReplacement, kStart, true));
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kTryingGpu);
  recovery.GpuPicture();
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kGpu);
}

TEST(GuestGpuRecovery, CopyBackoffAndRepeatedFailuresLatchForSession) {
  GpuRecovery recovery(true);
  auto now = kStart;
  for (int i = 0; i < kHardwareBudget.limit; ++i) {
    recovery.PictureFailed(kHardware, kHardwareBudget, now);
    if (i + 1 == kHardwareBudget.limit) break;
    EXPECT_FALSE(recovery.BeginRetry(kHardware, now, true));
    now += base::Milliseconds(100 * (1 << i));
    ASSERT_TRUE(recovery.BeginRetry(kHardware, now, true));
    // A real successful retry does not forgive the previous failure.
    recovery.GpuPicture();
  }
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kCpuOnly);
  EXPECT_FALSE(recovery.BeginRetry(kReplacement, now + base::Hours(1), true));
}

TEST(GuestGpuRecovery, ForgivesOnePerIntervalAndResetsOnModeChange) {
  GpuRecovery recovery(true);
  recovery.ProcessCrashed(kHardware, kHardwareBudget, kStart);
  recovery.ProcessCrashed(kReplacement, kHardwareBudget, kStart);
  constexpr GpuRecovery::Service kAnotherHardware{3, 1, true};
  auto now = kStart + kHardwareBudget.forgiveness;
  recovery.ProcessCrashed(kAnotherHardware, kHardwareBudget, now);
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kCpu);
  auto display = kSoftware;
  display.id = 4;
  recovery.ProcessCrashed(display, kDisplayBudget, now);
  ++display.id;
  recovery.ProcessCrashed(display, kDisplayBudget, now);
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kCpu);
  ++display.id;
  now += kDisplayBudget.forgiveness - base::Milliseconds(1);
  recovery.ProcessCrashed(display, kDisplayBudget, now);
  EXPECT_EQ(recovery.state(), GpuRecovery::State::kCpuOnly);
}

TEST(GuestGpuRecovery, StartupCpuNeverRetriesAndRejectedTrialDoesNotReportGpu) {
  GpuRecovery cpu(false);
  cpu.ProcessCrashed(kHardware, kHardwareBudget, kStart);
  EXPECT_EQ(cpu.state(), GpuRecovery::State::kCpuOnly);
  EXPECT_FALSE(cpu.BeginRetry(kReplacement, kStart, true));

  GpuRecovery retry(true);
  retry.PictureFailed(kHardware, kHardwareBudget, kStart);
  auto now = kStart + base::Milliseconds(100);
  ASSERT_TRUE(retry.BeginRetry(kHardware, now, true));
  retry.PictureFailed(kHardware, kHardwareBudget, now);
  EXPECT_EQ(retry.state(), GpuRecovery::State::kCpu);
}

// A sleeping host sets its alarm by this.
TEST(GuestGpuRecovery, TellsTheTimeThatARetryWaitsForAndOnlyThen) {
  GpuRecovery recovery(true);
  EXPECT_TRUE(recovery.RetryTime().is_null());
  recovery.PictureFailed(kHardware, kHardwareBudget, kStart);
  const auto when = recovery.RetryTime();
  EXPECT_EQ(when, kStart + base::Milliseconds(100));
  EXPECT_FALSE(recovery.BeginRetry(kHardware, when - base::Microseconds(1), true));
  ASSERT_TRUE(recovery.BeginRetry(kHardware, when, true));
  EXPECT_TRUE(recovery.RetryTime().is_null());
}
}  // namespace
}  // namespace alloy::guest::stream
