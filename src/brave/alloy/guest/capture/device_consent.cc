// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/device_consent.h"

#include <algorithm>
#include <utility>

namespace alloy::capture {
namespace {

// A requested kind needs one of its candidates; an unrequested kind none.
bool IsValidKindChoice(const std::vector<std::string>& candidates,
                       const std::string& choice) {
  return candidates.empty() ? choice.empty()
                            : std::ranges::contains(candidates, choice);
}

}  // namespace

bool IsValidDeviceSelection(const std::vector<std::string>& microphones,
                            const std::vector<std::string>& cameras,
                            const DeviceSelection& selection) {
  return (!microphones.empty() || !cameras.empty()) &&
         IsValidKindChoice(microphones, selection.microphone) &&
         IsValidKindChoice(cameras, selection.camera);
}

DeviceConsent::DeviceConsent(std::vector<std::string> microphones,
                             std::vector<std::string> cameras,
                             Answer answer)
    : microphones_(std::move(microphones)),
      cameras_(std::move(cameras)),
      answer_(std::move(answer)) {}

DeviceConsent::~DeviceConsent() { Deny(); }

bool DeviceConsent::Allow(const DeviceSelection& selection) {
  base::AutoLock lock(lock_);
  if (!answer_ || !IsValidDeviceSelection(microphones_, cameras_, selection)) {
    return false;
  }
  std::move(answer_).Run(selection);
  return true;
}

void DeviceConsent::Deny() {
  base::AutoLock lock(lock_);
  if (answer_) {
    std::move(answer_).Run(std::nullopt);
  }
}

void DeviceConsent::Cancel() {
  base::AutoLock lock(lock_);
  answer_.Reset();
}

}  // namespace alloy::capture
