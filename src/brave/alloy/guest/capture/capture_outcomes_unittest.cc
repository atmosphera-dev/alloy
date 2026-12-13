// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_outcomes.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

TEST(CapturePageStopReasonTest, MapsEveryRendererReason) {
  using Stop = CaptureStopReason;
  using End = CaptureEndReason;
  EXPECT_EQ(End::kDocumentEnded, StreamEndForPageStop(Stop::kUnspecified, true));
  EXPECT_EQ(End::kDocumentEnded, StreamEndForPageStop(Stop::kUnspecified, false));
  EXPECT_EQ(End::kTrackStopped, StreamEndForPageStop(Stop::kTrackStopped, true));
  EXPECT_EQ(End::kPageAborted, StreamEndForPageStop(Stop::kTrackStopped, false));
  EXPECT_EQ(End::kDocumentEnded, StreamEndForPageStop(Stop::kDocumentEnded, true));
  EXPECT_EQ(End::kDeviceError, StreamEndForPageStop(Stop::kDeviceError, true));
  EXPECT_EQ(End::kViewClosed, StreamEndForPageStop(Stop::kViewClosed, true));
  EXPECT_EQ(End::kDocumentEnded, RequestCancelForPageStop(Stop::kUnspecified));
  EXPECT_EQ(End::kDocumentEnded, RequestCancelForPageStop(Stop::kDocumentEnded));
  EXPECT_EQ(End::kViewClosed, RequestCancelForPageStop(Stop::kViewClosed));
  EXPECT_EQ(End::kPageAborted, RequestCancelForPageStop(Stop::kTrackStopped));
  EXPECT_EQ(End::kPageAborted, RequestCancelForPageStop(Stop::kDeviceError));
}

}  // namespace
}  // namespace alloy::capture
