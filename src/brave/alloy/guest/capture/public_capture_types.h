// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_TYPES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_TYPES_H_

#include <cstdint>
#include <optional>

#include "base/time/time.h"

#include "brave/alloy/guest/capture/audio_packetizer.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/capture/display_broker.h"
#include "brave/alloy/guest/capture/video_frame_pool.h"
#include "include/internal/cef_types.h"

// The public capture API's C enums (alloy_capture.h, CEF patch 0217) and
// the internal types, both ways. Public input values outside the known set
// are rejected (v3 section 1, row 7): those mappings return nullopt.
namespace alloy::capture {

// Internal reasons start at PAGE_ABORTED; the public NONE (0) means "no
// cancel reason" and has no internal value.
alloy_capture_end_reason_t ToPublicEndReason(CaptureEndReason reason);
alloy_capture_request_outcome_t ToPublicRequestOutcome(
    CaptureRequestOutcome outcome);
// OnCaptureRequestEnded's |cancel_reason|: the reason for CANCELLED, NONE
// for every other outcome.
alloy_capture_end_reason_t ToPublicCancelReason(CaptureRequestOutcome outcome,
                                                CaptureEndReason reason);
alloy_capture_write_result_t ToPublicWriteResult(AudioWriteResult result);
alloy_capture_write_result_t ToPublicWriteResult(
    VideoFramePool::SubmitResult result);
alloy_capture_display_surface_t ToPublicDisplaySurface(
    std::optional<DisplaySurface> surface);
// NONE for an unset format (display streams).
alloy_capture_pixel_format_t ToPublicPixelFormat(
    std::optional<VideoPixelFormat> format);

// An app time (CLOCK_MONOTONIC microseconds, v3 section 1, row 5) as a
// TimeTicks of the same clock; nullopt past TimeTicks' range.
std::optional<base::TimeTicks> AppTimeToTicks(uint64_t time_us);

std::optional<CaptureStartFailure> ToInternalStartFailure(
    alloy_capture_start_failure_t reason);
// NONE is not a format.
std::optional<VideoPixelFormat> ToInternalPixelFormat(
    alloy_capture_pixel_format_t format);
std::optional<VideoColorSpace> ToInternalColorSpace(
    alloy_capture_color_space_t color_space);
// NONE is not a surface a selection can name.
std::optional<DisplaySurface> ToInternalDisplaySurface(
    alloy_capture_display_surface_t surface);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_PUBLIC_CAPTURE_TYPES_H_
