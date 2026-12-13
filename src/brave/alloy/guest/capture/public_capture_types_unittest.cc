// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/public_capture_types.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

// Every internal reason has its own public value; none maps to NONE, which
// only means "no cancel reason".
TEST(PublicCaptureTypesTest, EveryEndReasonHasItsOwnPublicValue) {
  const CaptureEndReason all[] = {
      CaptureEndReason::kPageAborted,   CaptureEndReason::kTrackStopped,
      CaptureEndReason::kDocumentEnded, CaptureEndReason::kRevoked,
      CaptureEndReason::kDeviceRemoved, CaptureEndReason::kUnbound,
      CaptureEndReason::kViewClosed,    CaptureEndReason::kDisconnected,
      CaptureEndReason::kStartFailed,   CaptureEndReason::kDeviceError,
      CaptureEndReason::kReconfigure,   CaptureEndReason::kProtocolFault};
  int expected = ALLOY_CAPTURE_END_PAGE_ABORTED;
  for (const auto reason : all) {
    EXPECT_EQ(expected++, ToPublicEndReason(reason));
  }
  EXPECT_EQ(ALLOY_CAPTURE_END_PROTOCOL_FAULT + 1, expected);
  EXPECT_EQ(ALLOY_CAPTURE_END_UNBOUND,
            ToPublicEndReason(CaptureEndReason::kUnbound));
}

TEST(PublicCaptureTypesTest, OutcomesAndWriteResultsMapOneToOne) {
  EXPECT_EQ(ALLOY_CAPTURE_REQUEST_ADMITTED,
            ToPublicRequestOutcome(CaptureRequestOutcome::kAdmitted));
  EXPECT_EQ(ALLOY_CAPTURE_REQUEST_DENIED,
            ToPublicRequestOutcome(CaptureRequestOutcome::kDenied));
  EXPECT_EQ(ALLOY_CAPTURE_REQUEST_CANCELLED,
            ToPublicRequestOutcome(CaptureRequestOutcome::kCancelled));
  EXPECT_EQ(ALLOY_CAPTURE_REQUEST_FAILED,
            ToPublicRequestOutcome(CaptureRequestOutcome::kFailed));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_ACCEPTED,
            ToPublicWriteResult(AudioWriteResult::kAccepted));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_FULL,
            ToPublicWriteResult(AudioWriteResult::kFull));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_INVALID,
            ToPublicWriteResult(AudioWriteResult::kInvalid));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_ENDED,
            ToPublicWriteResult(AudioWriteResult::kEnded));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_ACCEPTED,
            ToPublicWriteResult(VideoFramePool::SubmitResult::kAccepted));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_INVALID,
            ToPublicWriteResult(VideoFramePool::SubmitResult::kInvalid));
  EXPECT_EQ(ALLOY_CAPTURE_WRITE_ENDED,
            ToPublicWriteResult(VideoFramePool::SubmitResult::kEnded));
}

// v3 section 1, row 7: unknown input values are rejected.
TEST(PublicCaptureTypesTest, UnknownInputValuesAreRejected) {
  EXPECT_EQ(CaptureStartFailure::kBusy,
            ToInternalStartFailure(ALLOY_CAPTURE_START_BUSY));
  EXPECT_EQ(CaptureStartFailure::kNotFound,
            ToInternalStartFailure(ALLOY_CAPTURE_START_NOT_FOUND));
  EXPECT_EQ(CaptureStartFailure::kNotAllowed,
            ToInternalStartFailure(ALLOY_CAPTURE_START_NOT_ALLOWED));
  EXPECT_EQ(CaptureStartFailure::kError,
            ToInternalStartFailure(ALLOY_CAPTURE_START_ERROR));
  EXPECT_FALSE(ToInternalStartFailure(
      static_cast<alloy_capture_start_failure_t>(4)));

  EXPECT_FALSE(ToInternalPixelFormat(ALLOY_CAPTURE_PIXEL_FORMAT_NONE));
  EXPECT_FALSE(
      ToInternalPixelFormat(static_cast<alloy_capture_pixel_format_t>(4)));
  for (const auto format : {VideoPixelFormat::kArgb8888,
                            VideoPixelFormat::kNv12, VideoPixelFormat::kYuy2}) {
    EXPECT_EQ(format, ToInternalPixelFormat(ToPublicPixelFormat(format)));
  }
  EXPECT_EQ(ALLOY_CAPTURE_PIXEL_FORMAT_NONE, ToPublicPixelFormat(std::nullopt));

  EXPECT_EQ(VideoColorSpace::kBt709Limited,
            ToInternalColorSpace(ALLOY_CAPTURE_COLOR_SPACE_BT709_LIMITED));
  EXPECT_EQ(VideoColorSpace::kBt709Full,
            ToInternalColorSpace(ALLOY_CAPTURE_COLOR_SPACE_BT709_FULL));
  EXPECT_EQ(VideoColorSpace::kBt601Limited,
            ToInternalColorSpace(ALLOY_CAPTURE_COLOR_SPACE_BT601_LIMITED));
  EXPECT_EQ(VideoColorSpace::kBt601Full,
            ToInternalColorSpace(ALLOY_CAPTURE_COLOR_SPACE_BT601_FULL));
  EXPECT_FALSE(
      ToInternalColorSpace(static_cast<alloy_capture_color_space_t>(4)));

  EXPECT_FALSE(ToInternalDisplaySurface(ALLOY_CAPTURE_DISPLAY_SURFACE_NONE));
  EXPECT_FALSE(ToInternalDisplaySurface(
      static_cast<alloy_capture_display_surface_t>(4)));
  for (const auto surface : {DisplaySurface::kMonitor, DisplaySurface::kWindow,
                             DisplaySurface::kBrowser}) {
    EXPECT_EQ(surface,
              ToInternalDisplaySurface(ToPublicDisplaySurface(surface)));
  }
  EXPECT_EQ(ALLOY_CAPTURE_DISPLAY_SURFACE_NONE,
            ToPublicDisplaySurface(std::nullopt));
}

// OnCaptureRequestEnded carries a reason only for CANCELLED.
TEST(PublicCaptureTypesTest, OnlyCancelledRequestsCarryAReason) {
  EXPECT_EQ(ALLOY_CAPTURE_END_UNBOUND,
            ToPublicCancelReason(CaptureRequestOutcome::kCancelled,
                                 CaptureEndReason::kUnbound));
  EXPECT_EQ(ALLOY_CAPTURE_END_PAGE_ABORTED,
            ToPublicCancelReason(CaptureRequestOutcome::kCancelled,
                                 CaptureEndReason::kPageAborted));
  for (const auto outcome : {CaptureRequestOutcome::kAdmitted,
                             CaptureRequestOutcome::kDenied,
                             CaptureRequestOutcome::kFailed}) {
    EXPECT_EQ(ALLOY_CAPTURE_END_NONE,
              ToPublicCancelReason(outcome, CaptureEndReason::kDocumentEnded));
  }
}

// v3 section 1, row 5: app microphone times are TimeTicks of the same clock.
TEST(PublicCaptureTypesTest, AppTimesAreMonotonicTicks) {
  EXPECT_EQ(base::TimeTicks() + base::Microseconds(1234567),
            AppTimeToTicks(1234567));
  EXPECT_EQ(base::TimeTicks(), AppTimeToTicks(0));
  EXPECT_FALSE(AppTimeToTicks(UINT64_MAX));
  EXPECT_FALSE(AppTimeToTicks(uint64_t{1} << 63));
}

}  // namespace
}  // namespace alloy::capture
