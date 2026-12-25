// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/stream/capture_policy.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::stream {
TEST(GuestOsrCapture, NoBackendStartsBeforeBrowserAssociation) {
  for (bool gpu : {false, true}) {
    for (bool cpu : {false, true}) {
      EXPECT_FALSE(CanStartOsrCapture(false, gpu, cpu));
    }
  }
}

TEST(GuestOsrCapture, AssociatedBrowserStillRequiresACaptureBackend) {
  EXPECT_FALSE(CanStartOsrCapture(true, false, false));
  EXPECT_TRUE(CanStartOsrCapture(true, true, false));
  EXPECT_TRUE(CanStartOsrCapture(true, false, true));
  EXPECT_TRUE(CanStartOsrCapture(true, true, true));
}

TEST(OsrPaintRoute, ResolvesEveryInputCombination) {
  struct Case {
    bool shared_texture, guest, bound;
    bool recovery_managed, cpu_reference, direct_display;
  };
  constexpr Case kCases[] = {
      {false, false, false, false, false, true},
      {false, false, true, false, true, false},
      {false, true, false, false, true, false},
      {false, true, true, false, true, false},
      {true, false, false, false, false, true},
      {true, false, true, true, false, false},
      {true, true, false, true, false, false},
      {true, true, true, true, false, false},
  };
  for (const auto& c : kCases) {
    SCOPED_TRACE(testing::Message() << "shared_texture=" << c.shared_texture
                                    << " guest=" << c.guest
                                    << " bound=" << c.bound);
    const auto route = ResolveOsrPaintRoute(c.shared_texture, c.guest, c.bound);
    EXPECT_EQ(c.shared_texture, route.shared_texture);
    EXPECT_EQ(c.recovery_managed, route.recovery_managed);
    EXPECT_EQ(c.cpu_reference, route.cpu_reference);
    EXPECT_EQ(c.direct_display, route.direct_display);
  }
}

TEST(OsrPaintRoute, UnbindAfterFallbackIsAChangeBackToTheOriginalRoute) {
  for (bool preference : {false, true}) {
    SCOPED_TRACE(preference);
    const auto original = ResolveOsrPaintRoute(preference, false, false);
    const auto bound = ResolveOsrPaintRoute(true, false, true);
    const auto fallback = ResolveOsrPaintRoute(false, false, true);
    const auto unbound = ResolveOsrPaintRoute(preference, false, false);
    EXPECT_FALSE(original == bound);
    EXPECT_FALSE(bound == fallback);
    EXPECT_FALSE(fallback == unbound);
    EXPECT_TRUE(unbound == original);
    EXPECT_TRUE(unbound.direct_display);
  }
}

TEST(OsrPaintRoute, BindingWithoutGpuIsAChange) {
  EXPECT_FALSE(ResolveOsrPaintRoute(false, false, false) ==
               ResolveOsrPaintRoute(false, false, true));
}

TEST(OsrPaintRoute, GuestRouteFollowsOnlyThePreference) {
  for (bool preference : {false, true}) {
    EXPECT_TRUE(ResolveOsrPaintRoute(preference, true, false) ==
                ResolveOsrPaintRoute(preference, true, true));
  }
  EXPECT_FALSE(ResolveOsrPaintRoute(false, true, false) ==
               ResolveOsrPaintRoute(true, true, false));
}
}  // namespace alloy::guest::stream
