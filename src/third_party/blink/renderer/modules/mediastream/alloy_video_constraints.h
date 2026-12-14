// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_VIDEO_CONSTRAINTS_H_
#define THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_VIDEO_CONSTRAINTS_H_

#include "third_party/blink/public/mojom/mediastream/media_stream.mojom-shared.h"

namespace blink {

// How applyConstraints meets a video track's new constraints in Alloy, where
// every capture source is app-backed.
enum class AlloyVideoConstraintsPath {
  // A camera may restart in another of its catalog formats: the app's stream
  // ends RECONFIGURE and a new one starts on the same endpoint.
  kDeviceFormats,
  // Displays and every other source keep running; the track adapts frames
  // (scaling and frame-rate dropping). A display endpoint is one-shot, so it
  // never restarts.
  kAdaptFrames,
};

AlloyVideoConstraintsPath AlloyVideoConstraintsPathFor(
    mojom::MediaStreamType type);

// Whether |type| is a getDisplayMedia video stream routed through Alloy's
// display provider (including preferCurrentTab: true).
bool IsAlloyDisplayVideoType(mojom::MediaStreamType type);

}  // namespace blink

#endif  // THIRD_PARTY_BLINK_RENDERER_MODULES_MEDIASTREAM_ALLOY_VIDEO_CONSTRAINTS_H_
