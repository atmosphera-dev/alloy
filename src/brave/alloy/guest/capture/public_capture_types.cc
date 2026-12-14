// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/public_capture_types.h"

namespace alloy::capture {

alloy_capture_end_reason_t ToPublicEndReason(CaptureEndReason reason) {
  switch (reason) {
    case CaptureEndReason::kPageAborted:
      return ALLOY_CAPTURE_END_PAGE_ABORTED;
    case CaptureEndReason::kTrackStopped:
      return ALLOY_CAPTURE_END_TRACK_STOPPED;
    case CaptureEndReason::kDocumentEnded:
      return ALLOY_CAPTURE_END_DOCUMENT_ENDED;
    case CaptureEndReason::kRevoked:
      return ALLOY_CAPTURE_END_REVOKED;
    case CaptureEndReason::kDeviceRemoved:
      return ALLOY_CAPTURE_END_DEVICE_REMOVED;
    case CaptureEndReason::kUnbound:
      return ALLOY_CAPTURE_END_UNBOUND;
    case CaptureEndReason::kViewClosed:
      return ALLOY_CAPTURE_END_VIEW_CLOSED;
    case CaptureEndReason::kDisconnected:
      return ALLOY_CAPTURE_END_DISCONNECTED;
    case CaptureEndReason::kStartFailed:
      return ALLOY_CAPTURE_END_START_FAILED;
    case CaptureEndReason::kDeviceError:
      return ALLOY_CAPTURE_END_DEVICE_ERROR;
    case CaptureEndReason::kReconfigure:
      return ALLOY_CAPTURE_END_RECONFIGURE;
    case CaptureEndReason::kProtocolFault:
      return ALLOY_CAPTURE_END_PROTOCOL_FAULT;
  }
  return ALLOY_CAPTURE_END_DOCUMENT_ENDED;
}

alloy_capture_request_outcome_t ToPublicRequestOutcome(
    CaptureRequestOutcome outcome) {
  switch (outcome) {
    case CaptureRequestOutcome::kAdmitted:
      return ALLOY_CAPTURE_REQUEST_ADMITTED;
    case CaptureRequestOutcome::kDenied:
      return ALLOY_CAPTURE_REQUEST_DENIED;
    case CaptureRequestOutcome::kCancelled:
      return ALLOY_CAPTURE_REQUEST_CANCELLED;
    case CaptureRequestOutcome::kFailed:
      return ALLOY_CAPTURE_REQUEST_FAILED;
  }
  return ALLOY_CAPTURE_REQUEST_FAILED;
}

alloy_capture_end_reason_t ToPublicCancelReason(CaptureRequestOutcome outcome,
                                                CaptureEndReason reason) {
  return outcome == CaptureRequestOutcome::kCancelled ? ToPublicEndReason(reason)
                                                      : ALLOY_CAPTURE_END_NONE;
}

std::optional<base::TimeTicks> AppTimeToTicks(uint64_t time_us) {
  if (time_us > static_cast<uint64_t>(base::TimeDelta::Max().InMicroseconds() -
                                      1)) {
    return std::nullopt;
  }
  return base::TimeTicks() + base::Microseconds(static_cast<int64_t>(time_us));
}

alloy_capture_write_result_t ToPublicWriteResult(AudioWriteResult result) {
  switch (result) {
    case AudioWriteResult::kAccepted:
      return ALLOY_CAPTURE_WRITE_ACCEPTED;
    case AudioWriteResult::kFull:
      return ALLOY_CAPTURE_WRITE_FULL;
    case AudioWriteResult::kInvalid:
      return ALLOY_CAPTURE_WRITE_INVALID;
    case AudioWriteResult::kEnded:
      return ALLOY_CAPTURE_WRITE_ENDED;
  }
  return ALLOY_CAPTURE_WRITE_ENDED;
}

alloy_capture_write_result_t ToPublicWriteResult(
    VideoFramePool::SubmitResult result) {
  switch (result) {
    case VideoFramePool::SubmitResult::kAccepted:
      return ALLOY_CAPTURE_WRITE_ACCEPTED;
    case VideoFramePool::SubmitResult::kInvalid:
      return ALLOY_CAPTURE_WRITE_INVALID;
    case VideoFramePool::SubmitResult::kEnded:
      return ALLOY_CAPTURE_WRITE_ENDED;
  }
  return ALLOY_CAPTURE_WRITE_ENDED;
}

alloy_capture_display_surface_t ToPublicDisplaySurface(
    std::optional<DisplaySurface> surface) {
  if (!surface) {
    return ALLOY_CAPTURE_DISPLAY_SURFACE_NONE;
  }
  switch (*surface) {
    case DisplaySurface::kMonitor:
      return ALLOY_CAPTURE_DISPLAY_SURFACE_MONITOR;
    case DisplaySurface::kWindow:
      return ALLOY_CAPTURE_DISPLAY_SURFACE_WINDOW;
    case DisplaySurface::kBrowser:
      return ALLOY_CAPTURE_DISPLAY_SURFACE_BROWSER;
  }
  return ALLOY_CAPTURE_DISPLAY_SURFACE_NONE;
}

alloy_capture_pixel_format_t ToPublicPixelFormat(
    std::optional<VideoPixelFormat> format) {
  if (!format) {
    return ALLOY_CAPTURE_PIXEL_FORMAT_NONE;
  }
  switch (*format) {
    case VideoPixelFormat::kArgb8888:
      return ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888;
    case VideoPixelFormat::kNv12:
      return ALLOY_CAPTURE_PIXEL_FORMAT_NV12;
    case VideoPixelFormat::kYuy2:
      return ALLOY_CAPTURE_PIXEL_FORMAT_YUY2;
  }
  return ALLOY_CAPTURE_PIXEL_FORMAT_NONE;
}

std::optional<CaptureStartFailure> ToInternalStartFailure(
    alloy_capture_start_failure_t reason) {
  switch (reason) {
    case ALLOY_CAPTURE_START_BUSY:
      return CaptureStartFailure::kBusy;
    case ALLOY_CAPTURE_START_NOT_FOUND:
      return CaptureStartFailure::kNotFound;
    case ALLOY_CAPTURE_START_NOT_ALLOWED:
      return CaptureStartFailure::kNotAllowed;
    case ALLOY_CAPTURE_START_ERROR:
      return CaptureStartFailure::kError;
  }
  return std::nullopt;
}

std::optional<VideoPixelFormat> ToInternalPixelFormat(
    alloy_capture_pixel_format_t format) {
  switch (format) {
    case ALLOY_CAPTURE_PIXEL_FORMAT_ARGB8888:
      return VideoPixelFormat::kArgb8888;
    case ALLOY_CAPTURE_PIXEL_FORMAT_NV12:
      return VideoPixelFormat::kNv12;
    case ALLOY_CAPTURE_PIXEL_FORMAT_YUY2:
      return VideoPixelFormat::kYuy2;
    case ALLOY_CAPTURE_PIXEL_FORMAT_NONE:
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<VideoColorSpace> ToInternalColorSpace(
    alloy_capture_color_space_t color_space) {
  switch (color_space) {
    case ALLOY_CAPTURE_COLOR_SPACE_BT709_LIMITED:
      return VideoColorSpace::kBt709Limited;
    case ALLOY_CAPTURE_COLOR_SPACE_BT709_FULL:
      return VideoColorSpace::kBt709Full;
    case ALLOY_CAPTURE_COLOR_SPACE_BT601_LIMITED:
      return VideoColorSpace::kBt601Limited;
    case ALLOY_CAPTURE_COLOR_SPACE_BT601_FULL:
      return VideoColorSpace::kBt601Full;
  }
  return std::nullopt;
}

std::optional<DisplaySurface> ToInternalDisplaySurface(
    alloy_capture_display_surface_t surface) {
  switch (surface) {
    case ALLOY_CAPTURE_DISPLAY_SURFACE_MONITOR:
      return DisplaySurface::kMonitor;
    case ALLOY_CAPTURE_DISPLAY_SURFACE_WINDOW:
      return DisplaySurface::kWindow;
    case ALLOY_CAPTURE_DISPLAY_SURFACE_BROWSER:
      return DisplaySurface::kBrowser;
    case ALLOY_CAPTURE_DISPLAY_SURFACE_NONE:
      return std::nullopt;
  }
  return std::nullopt;
}

}  // namespace alloy::capture
