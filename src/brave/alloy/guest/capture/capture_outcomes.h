// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_

#include <cstdint>

#include "base/functional/callback.h"
#include "base/unguessable_token.h"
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

// The capture kinds as mask bits, the public alloy_capture_kind_t values
// (v3 section 3, row 1; section 2, row 5).
inline constexpr uint32_t kCaptureKindMicrophone = 1u << 0;
inline constexpr uint32_t kCaptureKindCamera = 1u << 1;
inline constexpr uint32_t kCaptureKindDisplayVideo = 1u << 2;
inline constexpr uint32_t kCaptureKindDisplayAudio = 1u << 3;
inline constexpr uint32_t kAllCaptureKinds =
    kCaptureKindMicrophone | kCaptureKindCamera | kCaptureKindDisplayVideo |
    kCaptureKindDisplayAudio;
// A non-empty mask of known kinds; unknown bits are rejected (v3 section 1,
// row 7).
bool IsValidCaptureKinds(uint32_t kinds);

enum class CaptureRequestOutcome { kAdmitted, kDenied, kCancelled, kFailed };

// Why a provider refused a start (v3 section 4, row 2).
enum class CaptureStartFailure { kBusy, kNotFound, kNotAllowed, kError };

// How a kind broker reports one stream of a request to the request phase:
// |live| once the page may get the stream, then |ended| exactly once, in a
// later task, when it retires (whether or not it was live).
struct CaptureStreamObserver {
  base::OnceCallback<void(base::UnguessableToken)> live;
  base::OnceCallback<void(CaptureEndReason, CaptureStartFailure)> ended;
};

// How a renderer-side stop ends a capture stream. Without a page reason the
// renderer side went away (crash, kill, lost pipe), so its document ended.
// A page stop before the stream is live abandons the pending start.
CaptureEndReason StreamEndForPageStop(CaptureStopReason reason, bool live);
// The same for a request that is still waiting for consent.
CaptureEndReason RequestCancelForPageStop(CaptureStopReason reason);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_OUTCOMES_H_
