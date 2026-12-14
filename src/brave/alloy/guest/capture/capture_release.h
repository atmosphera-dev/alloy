// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_RELEASE_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_RELEASE_H_

#include <utility>

#include "base/functional/callback.h"

namespace alloy::capture {

// Why the renderer side stopped one capture endpoint. kUnspecified means no
// page reason was recorded: the renderer side went away.
enum class CaptureStopReason {
  kUnspecified,
  kTrackStopped,
  kDocumentEnded,
  kDeviceError,
  kViewClosed,
};

// Decision (e): a teardown without a page reason (no track stop and no
// document-teardown stop) ends the capture as DOCUMENT_ENDED. No app-facing
// ending is ever "unspecified".
constexpr CaptureStopReason ResolvePageStopReason(CaptureStopReason reason) {
  return reason == CaptureStopReason::kUnspecified
             ? CaptureStopReason::kDocumentEnded
             : reason;
}

// The UI request holds the release for exactly one admitted capture endpoint.
// A renderer stop can consume it with a reason; other request cleanup still
// releases it on destruction. Neither path can retire an entire document.
class CaptureRelease {
 public:
  CaptureRelease() = default;
  explicit CaptureRelease(base::OnceCallback<void(CaptureStopReason)> release)
      : release_(std::move(release)) {}
  CaptureRelease(CaptureRelease&&) = default;
  CaptureRelease& operator=(CaptureRelease&& other) {
    if (this != &other) {
      RunAndReset();
      release_ = std::move(other.release_);
    }
    return *this;
  }
  ~CaptureRelease() { RunAndReset(); }

  void RunAndReset(CaptureStopReason reason = CaptureStopReason::kUnspecified) {
    if (release_) {
      std::move(release_).Run(reason);
    }
  }

 private:
  base::OnceCallback<void(CaptureStopReason)> release_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAPTURE_RELEASE_H_
