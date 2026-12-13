// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef MEDIA_CAPTURE_VIDEO_ALLOY_CAMERA_ENDPOINT_H_
#define MEDIA_CAPTURE_VIDEO_ALLOY_CAMERA_ENDPOINT_H_

#include <string>
#include <string_view>

#include "base/unguessable_token.h"

namespace media {

// In the virtual-only service's endpoint namespace, not the page catalog.
inline constexpr char kAlloyCameraEndpointPrefix[] =
    "virtual-chromium-alloy-endpoint-";

inline bool IsAlloyCameraEndpoint(std::string_view id) {
  return id.starts_with(kAlloyCameraEndpointPrefix);
}

inline std::string AlloyCameraEndpointId(base::UnguessableToken endpoint) {
  return kAlloyCameraEndpointPrefix + endpoint.ToString();
}

}  // namespace media

#endif  // MEDIA_CAPTURE_VIDEO_ALLOY_CAMERA_ENDPOINT_H_
