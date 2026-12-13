// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/device_consent.h"

#include <algorithm>
#include <utility>

namespace alloy::capture {

DeviceConsent::DeviceConsent(std::vector<std::string> candidates, Answer answer)
    : candidates_(std::move(candidates)), answer_(std::move(answer)) {}

DeviceConsent::~DeviceConsent() { Deny(); }

bool DeviceConsent::Allow(const std::string& id) {
  if (!answer_ || !std::ranges::contains(candidates_, id)) {
    return false;
  }
  std::move(answer_).Run(id);
  return true;
}

void DeviceConsent::Deny() {
  if (answer_) {
    std::move(answer_).Run(std::nullopt);
  }
}

void DeviceConsent::Cancel() { answer_.Reset(); }

}  // namespace alloy::capture
