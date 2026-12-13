// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_REQUESTED_DEVICES_H_
#define THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_REQUESTED_DEVICES_H_

#include <cstddef>
#include <string>
#include <vector>

namespace blink {

// The most requested device IDs sent to the browser, as for device_ids.
inline constexpr size_t kAlloyMaxRequestedDeviceIds = 100;

// The devices a page's deviceId constraint names, for the browser to report
// to the app (M8 decision (f)).
struct AlloyRequestedDevices {
  std::vector<std::string> ids;
  // True when the page requires one of |ids| exactly.
  bool exact = false;
  bool operator==(const AlloyRequestedDevices&) const = default;
};

// The constraint's exact values when it has any, else its ideal values;
// empty when unconstrained. Only valid media device IDs are kept (the
// browser rejects anything else), at most kAlloyMaxRequestedDeviceIds.
AlloyRequestedDevices AlloyRequestedDevicesFor(
    const std::vector<std::string>& exact,
    const std::vector<std::string>& ideal);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_REQUESTED_DEVICES_H_
