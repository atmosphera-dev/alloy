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
}  // namespace alloy::guest::stream
