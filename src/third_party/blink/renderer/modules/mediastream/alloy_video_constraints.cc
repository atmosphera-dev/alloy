// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "third_party/blink/renderer/modules/mediastream/alloy_video_constraints.h"

namespace blink {

AlloyVideoConstraintsPath AlloyVideoConstraintsPathFor(
    mojom::MediaStreamType type) {
  return type == mojom::MediaStreamType::DEVICE_VIDEO_CAPTURE
             ? AlloyVideoConstraintsPath::kDeviceFormats
             : AlloyVideoConstraintsPath::kAdaptFrames;
}

bool IsAlloyDisplayVideoType(mojom::MediaStreamType type) {
  return type == mojom::MediaStreamType::DISPLAY_VIDEO_CAPTURE ||
         type == mojom::MediaStreamType::DISPLAY_VIDEO_CAPTURE_THIS_TAB;
}

}  // namespace blink
