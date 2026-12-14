// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_catalog.h"

#include <algorithm>
#include <cmath>

#include "base/containers/flat_set.h"
#include "base/notreached.h"

namespace alloy::capture {

std::optional<media::VideoCaptureFormat> ToChromiumCameraFormat(
    const VideoStreamFormat& format) {
  if (!VideoFrameLayout::ForFormat(format.frame) ||
      !std::isfinite(format.frame_rate) || format.frame_rate <= 0) {
    return std::nullopt;
  }
  auto pixel_format = media::PIXEL_FORMAT_UNKNOWN;
  switch (format.frame.pixel_format) {
    case VideoPixelFormat::kArgb8888:
      pixel_format = media::PIXEL_FORMAT_ARGB;
      break;
    case VideoPixelFormat::kNv12:
      pixel_format = media::PIXEL_FORMAT_NV12;
      break;
    case VideoPixelFormat::kYuy2:
      pixel_format = media::PIXEL_FORMAT_YUY2;
      break;
  }
  media::VideoCaptureFormat native(
      gfx::Size(format.frame.width, format.frame.height), format.frame_rate,
      pixel_format);
  return native.IsValid() ? std::optional(native) : std::nullopt;
}

gfx::ColorSpace ToChromiumColorSpace(VideoPixelFormat format,
                                     VideoColorSpace space) {
  using Matrix = gfx::ColorSpace::MatrixID;
  using Range = gfx::ColorSpace::RangeID;
  if (format == VideoPixelFormat::kArgb8888) {
    return gfx::ColorSpace::CreateSRGB();
  }
  switch (space) {
    case VideoColorSpace::kBt709Limited:
      return gfx::ColorSpace::CreateREC709();
    case VideoColorSpace::kBt709Full:
      return gfx::ColorSpace::CreateREC709().GetWithMatrixAndRange(
          Matrix::BT709, Range::FULL);
    case VideoColorSpace::kBt601Limited:
      return gfx::ColorSpace::CreateREC601();
    case VideoColorSpace::kBt601Full:
      return gfx::ColorSpace::CreateJpeg();
  }
  NOTREACHED();
}

bool IsValidCameraCatalog(base::span<const CameraCatalogEntry> catalog) {
  base::flat_set<std::string> ids;
  for (const auto& entry : catalog) {
    if (entry.id.empty() || !ids.insert(entry.id).second ||
        !std::ranges::all_of(entry.formats, [](const auto& format) {
          return ToChromiumCameraFormat(format).has_value();
        })) {
      return false;
    }
  }
  return true;
}

std::vector<std::string> RemovedCameraIds(
    base::span<const CameraCatalogEntry> before,
    base::span<const CameraCatalogEntry> after) {
  std::vector<std::string> removed;
  for (const auto& entry : before) {
    if (std::ranges::find(after, entry.id, &CameraCatalogEntry::id) ==
        after.end()) {
      removed.push_back(entry.id);
    }
  }
  return removed;
}

bool HasVisibleCameraCatalogChanged(
    base::span<const CameraCatalogEntry> before,
    base::span<const CameraCatalogEntry> after) {
  return !std::ranges::equal(
      before, after, [](const CameraCatalogEntry& a, const CameraCatalogEntry& b) {
        return a.id == b.id && a.label == b.label && a.group_id == b.group_id;
      });
}

std::optional<VideoStreamFormat> FindCameraFormat(
    base::span<const VideoStreamFormat> formats,
    const media::VideoCaptureFormat& requested) {
  for (const auto& format : formats) {
    if (ToChromiumCameraFormat(format) == requested) {
      return format;
    }
  }
  return std::nullopt;
}

std::optional<VideoStreamFormat> ResolveCameraFormat(
    base::span<const CameraCatalogEntry> catalog,
    const std::string& id,
    const media::VideoCaptureFormat& selected_format) {
  auto device = std::ranges::find(catalog, id, &CameraCatalogEntry::id);
  return device == catalog.end()
             ? std::nullopt
             : FindCameraFormat(device->formats, selected_format);
}

std::optional<std::vector<CameraCandidate>> ResolveCameraCandidates(
    base::span<const CameraCatalogEntry> catalog,
    base::span<const std::string> ids,
    base::span<const media::VideoCaptureFormat> selected_formats) {
  if (ids.empty() || ids.size() != selected_formats.size()) {
    return std::nullopt;
  }
  std::vector<CameraCandidate> candidates;
  candidates.reserve(ids.size());
  for (size_t i = 0; i < ids.size(); ++i) {
    auto format = ResolveCameraFormat(catalog, ids[i], selected_formats[i]);
    if (!format) {
      return std::nullopt;
    }
    candidates.push_back({ids[i], *format});
  }
  return candidates;
}

}  // namespace alloy::capture
