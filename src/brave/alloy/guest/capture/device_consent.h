// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "brave/alloy/guest/capture/capture_outcomes.h"
#include "brave/alloy/guest/protocol/session.h"

namespace alloy::capture {

// One microphone and/or camera request (v3 section 3, row 1). Each list holds
// the app's device IDs the page may get for that kind, the page's choice
// first; a kind the page didn't ask for (or already holds a grant for) has an
// empty list.
struct DeviceRequestInfo {
  guest::Owner owner;
  std::string origin;
  std::string embedding_origin;
  bool main_frame = false;
  bool user_gesture = false;
  std::vector<std::string> microphones;
  std::vector<std::string> cameras;
};

// The app's choice: one device for every kind the request asks for, none
// for the others.
struct DeviceSelection {
  std::string microphone;
  std::string camera;
  bool operator==(const DeviceSelection&) const = default;
};

// v3 section 3, row 3: getUserMedia grants every requested kind or none.
bool IsValidDeviceSelection(const std::vector<std::string>& microphones,
                            const std::vector<std::string>& cameras,
                            const DeviceSelection& selection);

// The app's one-shot answer to a device request. The internal adapter keeps
// this handle on the binding sequence. An invalid selection returns false
// and doesn't consume the answer. Dropping an unanswered handle denies the
// request; the answer is always delivered later.
class DeviceConsent {
 public:
  using Answer = base::OnceCallback<void(std::optional<DeviceSelection>)>;
  DeviceConsent(std::vector<std::string> microphones,
                std::vector<std::string> cameras,
                Answer answer);
  ~DeviceConsent();
  bool Allow(const DeviceSelection& selection);
  void Deny();
  void Cancel();

 private:
  const std::vector<std::string> microphones_;
  const std::vector<std::string> cameras_;
  Answer answer_;
};

// The request half of the microphone and camera providers. A request that
// combines kinds is asked once, of the microphone's provider (one provider
// object serves every kind once the public binder lands).
class DeviceRequestProvider {
 public:
  virtual ~DeviceRequestProvider() = default;
  virtual void OnCaptureRequest(const DeviceRequestInfo& info,
                                std::shared_ptr<DeviceConsent> consent) = 0;
  virtual void OnCaptureRequestEnded(uint64_t request_id,
                                     CaptureRequestOutcome outcome,
                                     CaptureEndReason cancel_reason) = 0;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_
