// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DEVICE_REQUESTS_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DEVICE_REQUESTS_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "brave/alloy/guest/capture/device_consent.h"

namespace alloy::capture {

// The guest browser's half of one view's device request phase, shared by
// its microphone and camera hosts: it forwards each request to the app
// (kDeviceRequest) and answers it from the app's consent (kDeviceConsent).
// Each request ends exactly once (kDeviceRequestEnded), after its answer.
class GuestDeviceRequests {
 public:
  using Event = std::function<bool(std::string, std::string)>;

  explicit GuestDeviceRequests(Event event);
  ~GuestDeviceRequests();

  void Forward(const DeviceRequestInfo& info,
               std::shared_ptr<DeviceConsent> consent);
  // False for a stale owner, a second answer or an invalid selection; an
  // invalid selection leaves the request pending, as for the app's Allow.
  bool Consent(const std::string& payload);
  void Ended(uint64_t request_id,
             CaptureRequestOutcome outcome,
             CaptureEndReason reason);

 private:
  struct Request {
    guest::Owner owner;
    std::shared_ptr<DeviceConsent> consent;
  };

  const Event event_;
  std::map<uint64_t, Request> requests_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_GUEST_DEVICE_REQUESTS_H_
