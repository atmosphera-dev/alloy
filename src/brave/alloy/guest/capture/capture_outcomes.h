// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_

#include "brave/alloy/guest/capture/capture_release.h"

namespace alloy::capture {

// Request and stream outcomes shared by every capture kind (v3 sections 3-4).
enum class CaptureEndReason {
  kPageAborted,
  kTrackStopped,
  kDocumentEnded,
  kRevoked,
  kDeviceRemoved,
  kUnbound,
  kViewClosed,
  kDisconnected,
  kStartFailed,
  kDeviceError,
  kReconfigure,
  kProtocolFault,
};

enum class CaptureRequestOutcome { kAdmitted, kDenied, kCancelled, kFailed };

// Why a provider refused a start (v3 section 4, row 2).
enum class CaptureStartFailure { kBusy, kNotFound, kNotAllowed, kError };

// How a renderer-side stop ends a capture stream. Without a page reason the
// renderer side went away (crash, kill, lost pipe), so its document ended.
// A page stop before the stream is live abandons the pending start.
CaptureEndReason StreamEndForPageStop(CaptureStopReason reason, bool live);
// The same for a request that is still waiting for consent.
CaptureEndReason RequestCancelForPageStop(CaptureStopReason reason);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_
