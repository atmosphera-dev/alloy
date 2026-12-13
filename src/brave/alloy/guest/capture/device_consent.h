// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_

#include <optional>
#include <string>
#include <vector>

#include "base/functional/callback.h"

namespace alloy::capture {

// The app's one-shot answer to a microphone or camera request: one of the
// request's candidate devices, or a denial. The internal adapter keeps this
// handle on the binding sequence. Dropping an unanswered handle denies the
// request; the answer is always delivered later.
class DeviceConsent {
 public:
  using Answer = base::OnceCallback<void(std::optional<std::string>)>;
  DeviceConsent(std::vector<std::string> candidates, Answer answer);
  ~DeviceConsent();
  bool Allow(const std::string& id);
  void Deny();
  void Cancel();

 private:
  const std::vector<std::string> candidates_;
  Answer answer_;
};

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_DEVICE_CONSENT_H_
