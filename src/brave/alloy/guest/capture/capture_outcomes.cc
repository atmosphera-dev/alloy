// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/capture_outcomes.h"

#include "base/notreached.h"

namespace alloy::capture {

bool IsValidCaptureKinds(uint32_t kinds) {
  return kinds != 0 && (kinds & ~kAllCaptureKinds) == 0;
}

CaptureEndReason StreamEndForPageStop(CaptureStopReason reason, bool live) {
  switch (ResolvePageStopReason(reason)) {
    case CaptureStopReason::kTrackStopped:
      return live ? CaptureEndReason::kTrackStopped
                  : CaptureEndReason::kPageAborted;
    case CaptureStopReason::kDeviceError:
      return CaptureEndReason::kDeviceError;
    case CaptureStopReason::kViewClosed:
      return CaptureEndReason::kViewClosed;
    case CaptureStopReason::kUnspecified:
    case CaptureStopReason::kDocumentEnded:
      return CaptureEndReason::kDocumentEnded;
  }
  NOTREACHED();
}

CaptureEndReason RequestCancelForPageStop(CaptureStopReason reason) {
  switch (ResolvePageStopReason(reason)) {
    case CaptureStopReason::kUnspecified:
    case CaptureStopReason::kDocumentEnded:
      return CaptureEndReason::kDocumentEnded;
    case CaptureStopReason::kViewClosed:
      return CaptureEndReason::kViewClosed;
    case CaptureStopReason::kTrackStopped:
    case CaptureStopReason::kDeviceError:
      return CaptureEndReason::kPageAborted;
  }
  NOTREACHED();
}

}  // namespace alloy::capture
