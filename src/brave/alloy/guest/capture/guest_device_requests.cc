// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_device_requests.h"

#include <utility>

#include "brave/alloy/guest/capture/guest_camera_control.h"

namespace alloy::capture {

GuestDeviceRequests::GuestDeviceRequests(Event event)
    : event_(std::move(event)) {}

GuestDeviceRequests::~GuestDeviceRequests() {
  for (auto& [id, request] : requests_) {
    if (request.consent) {
      request.consent->Cancel();
    }
  }
}

void GuestDeviceRequests::Forward(const DeviceRequestInfo& info,
                                  std::shared_ptr<DeviceConsent> consent) {
  std::string payload;
  if (!PackDeviceRequest(info, &payload) ||
      !event_(kDeviceRequest, std::move(payload))) {
    consent->Deny();
    return;
  }
  requests_.insert_or_assign(info.owner.request,
                             Request{info.owner, std::move(consent)});
}

bool GuestDeviceRequests::Consent(const std::string& payload) {
  const auto answer = UnpackDeviceConsent(payload);
  const auto found =
      answer ? requests_.find(answer->first.request) : requests_.end();
  if (found == requests_.end() || found->second.owner != answer->first ||
      !found->second.consent) {
    return false;
  }
  if (answer->second == DeviceSelection()) {
    // Keep the owner: the request still ends exactly once, after its answer.
    std::move(found->second.consent)->Deny();
    return true;
  }
  if (!found->second.consent->Allow(answer->second)) {
    return false;
  }
  found->second.consent.reset();
  return true;
}

void GuestDeviceRequests::Ended(uint64_t request_id,
                                CaptureRequestOutcome outcome,
                                CaptureEndReason reason) {
  const auto found = requests_.find(request_id);
  if (found == requests_.end()) {
    return;
  }
  const auto owner = found->second.owner;
  if (found->second.consent) {
    found->second.consent->Cancel();
  }
  requests_.erase(found);
  std::string payload;
  if (PackCameraRequestEnd({owner, outcome, reason}, &payload)) {
    event_(kDeviceRequestEnded, std::move(payload));
  }
}

}  // namespace alloy::capture
