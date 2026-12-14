// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "third_party/blink/renderer/modules/mediastream/alloy_requested_devices.h"

#include "third_party/blink/public/common/mediastream/media_device_id.h"

namespace blink {

AlloyRequestedDevices AlloyRequestedDevicesFor(
    const std::vector<std::string>& exact,
    const std::vector<std::string>& ideal) {
  AlloyRequestedDevices requested;
  requested.exact = !exact.empty();
  for (const auto& id : requested.exact ? exact : ideal) {
    if (requested.ids.size() == kAlloyMaxRequestedDeviceIds) {
      break;
    }
    if (IsValidMediaDeviceId(id)) {
      requested.ids.push_back(id);
    }
  }
  return requested;
}

}  // namespace blink
