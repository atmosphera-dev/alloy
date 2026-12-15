// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/overlay_audio_gap.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::reference {
TEST(OverlayAudioGapTest, OmitsOnlyTheRequestedPackets) {
  OverlayAudioGap gap;
  EXPECT_FALSE(gap.ShouldOmit());
  ASSERT_TRUE(gap.Arm(2));
  EXPECT_FALSE(gap.Arm(1));
  EXPECT_TRUE(gap.ShouldOmit());
  EXPECT_TRUE(gap.ShouldOmit());
  EXPECT_FALSE(gap.ShouldOmit());
  ASSERT_TRUE(gap.Arm(1));
  EXPECT_TRUE(gap.ShouldOmit());
  EXPECT_FALSE(gap.ShouldOmit());
}

TEST(OverlayAudioGapTest, RejectsEmptyInjection) {
  OverlayAudioGap gap;
  EXPECT_FALSE(gap.Arm(0));
  EXPECT_FALSE(gap.ShouldOmit());
}
}  // namespace alloy::reference
