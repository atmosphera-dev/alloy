// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/native_frame_clock.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::stream {
namespace {
struct ClockFixture {
  base::TimeTicks origin = base::TimeTicks::Now() - base::Seconds(10);
  bool mapping = true;
  unsigned applications = 0, clears = 0, reports = 0;
  std::optional<NativeFramePhase> applied;
  NativeFrameClock clock{60, 16,
      [this](base::TimeTicks time) -> std::optional<uint64_t> {
        if (!mapping || time < origin) return {};
        return (time - origin).InMicroseconds();
      },
      [this](uint64_t, bool, uint64_t, uint64_t, uint64_t) { ++reports; }};
  ClockFixture() {
    clock.Attach([this](std::optional<NativeFramePhase> value) {
      if (value) ++applications; else ++clears;
      applied = value;
    });
  }
  void Observe() { clock.BeginFrame(origin + base::Seconds(1), base::Microseconds(16667), false); }
  PresentationTiming Sample() const {
    return {1, 1016667, 1005000, 1008000, 1008100, 1010000, 1023000, 16666667, 1000};
  }
};
}  // namespace

TEST(GuestNativeFrameClock, NoFeedbackLeavesNativeCadenceUntouched) {
  ClockFixture fixture;
  for (unsigned index = 0; index < 120; ++index)
    fixture.clock.BeginFrame(fixture.origin + base::Microseconds(1000000 + index * 16667),
        base::Microseconds(16667), false);
  EXPECT_EQ(0u, fixture.applications);
  EXPECT_EQ(0u, fixture.clears);
  EXPECT_FALSE(fixture.applied);
}

TEST(GuestNativeFrameClock, AppliesMeasuredPhaseAndClearRestoresUnphasedCadence) {
  ClockFixture fixture;
  fixture.Observe();
  ASSERT_TRUE(fixture.clock.Update(fixture.Sample()));
  ASSERT_TRUE(fixture.applied);
  EXPECT_EQ(fixture.origin + base::Microseconds(1003900), fixture.applied->timebase);
  EXPECT_EQ(base::Microseconds(16667), fixture.applied->interval);
  PresentationTiming clear;
  clear.epoch = 2;
  EXPECT_TRUE(fixture.clock.Update(clear));
  EXPECT_FALSE(fixture.applied);
  EXPECT_EQ(1u, fixture.clears);
  EXPECT_FALSE(fixture.clock.Update(fixture.Sample()));
  EXPECT_EQ(1u, fixture.applications);
}

TEST(GuestNativeFrameClock, MappingLossRestoresUnphasedCadence) {
  ClockFixture fixture;
  fixture.Observe();
  ASSERT_TRUE(fixture.clock.Update(fixture.Sample()));
  ASSERT_TRUE(fixture.applied);
  fixture.mapping = false;
  fixture.Observe();
  EXPECT_FALSE(fixture.applied);
  EXPECT_EQ(1u, fixture.clears);
}

TEST(GuestNativeFrameClock, DetachedRecoveryCannotReuseProductionHistory) {
  ClockFixture fixture;
  fixture.Observe();
  ASSERT_TRUE(fixture.clock.Update(fixture.Sample()));
  fixture.clock.Detach();
  EXPECT_FALSE(fixture.clock.attached());
  fixture.applied.reset();
  fixture.clock.Attach([&fixture](std::optional<NativeFramePhase> value) { fixture.applied = value; });
  auto sample = fixture.Sample();
  sample.epoch = 2;
  EXPECT_TRUE(fixture.clock.Update(sample));
  EXPECT_FALSE(fixture.applied);
}

TEST(GuestNativeFrameClock, FeedbackDuringMappingLossCannotRetainPhase) {
  ClockFixture fixture;
  fixture.Observe();
  ASSERT_TRUE(fixture.clock.Update(fixture.Sample()));
  fixture.mapping = false;
  EXPECT_FALSE(fixture.clock.Update(fixture.Sample()));
  EXPECT_FALSE(fixture.applied);
  EXPECT_EQ(1u, fixture.clears);
}
}  // namespace alloy::guest::stream
