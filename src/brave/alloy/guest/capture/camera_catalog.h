// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_CATALOG_H_
#define BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_CATALOG_H_

#include <optional>
#include <string>
#include <vector>

#include "base/containers/span.h"
#include "brave/alloy/guest/capture/video_stream_start.h"
#include "media/capture/video_capture_types.h"
#include "ui/gfx/color_space.h"

namespace alloy::capture {

struct CameraCatalogEntry {
  std::string id;
  std::string label;
  std::string group_id;
  std::vector<VideoStreamFormat> formats;
};

std::optional<media::VideoCaptureFormat> ToChromiumCameraFormat(
    const VideoStreamFormat& format);

// The Chromium colour space of an app frame: sRGB for ARGB, else |space|.
gfx::ColorSpace ToChromiumColorSpace(VideoPixelFormat format,
                                     VideoColorSpace space);

bool IsValidCameraCatalog(base::span<const CameraCatalogEntry> catalog);

// v3 section 2, row 4: the IDs of |before| that |after| no longer lists, in
// |before|'s order. Their streams end DEVICE_REMOVED and their grants drop; a
// device that stays keeps streaming even if its formats changed.
std::vector<std::string> RemovedCameraIds(
    base::span<const CameraCatalogEntry> before,
    base::span<const CameraCatalogEntry> after);

// Clarification 9: true when the page-visible camera list changed (device
// added, removed, reordered, label or group ID changed). Format-only changes
// return false so they don't trigger spurious devicechange events.
bool HasVisibleCameraCatalogChanged(
    base::span<const CameraCatalogEntry> before,
    base::span<const CameraCatalogEntry> after);

// The device format Chromium's |requested| format names, if any.
std::optional<VideoStreamFormat> FindCameraFormat(
    base::span<const VideoStreamFormat> formats,
    const media::VideoCaptureFormat& requested);

// The candidate ID is already unsalted. Return a catalog-owned value rather
// than using any field in the renderer's format as authority.
std::optional<VideoStreamFormat> ResolveCameraFormat(
    base::span<const CameraCatalogEntry> catalog,
    const std::string& id,
    const media::VideoCaptureFormat& selected_format);

struct CameraCandidate {
  std::string id;
  VideoStreamFormat format;
};

// Validate the entire aligned selection against the live catalog. A stale
// candidate must never cause the following format to shift to a different ID.
std::optional<std::vector<CameraCandidate>> ResolveCameraCandidates(
    base::span<const CameraCatalogEntry> catalog,
    base::span<const std::string> ids,
    base::span<const media::VideoCaptureFormat> selected_formats);

}  // namespace alloy::capture

#endif  // BRAVE_ALLOY_GUEST_CAPTURE_CAMERA_CATALOG_H_
