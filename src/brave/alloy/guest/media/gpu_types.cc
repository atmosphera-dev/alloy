// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_types.h"

#include <climits>
#include <string>
#include <utility>
#include <vector>

#include "brave/alloy/guest/session/extensions.h"

namespace alloy::guest::media {

bool PackGpuLayout(const GpuLayout& layout, std::string* payload) {
  std::vector<std::string> planes;
  for (auto plane : layout.planes) {
    planes.push_back(std::to_string(plane.stride));
    planes.push_back(std::to_string(plane.offset));
    planes.push_back(std::to_string(plane.size));
  }
  std::string packed;
  return PackFields(planes, &packed) &&
         PackFields({"dma-buf-ARGB8888-premultiplied-sRGB-full",
                     std::to_string(layout.adapter),
                     std::to_string(layout.format),
                     std::to_string(layout.modifier),
                     std::to_string(layout.planes.size()), packed},
                    payload);
}

bool UnpackGpuLayout(const std::string& payload, GpuLayout* layout) {
  std::vector<std::string> fields;
  std::vector<std::string> planes;
  uint64_t adapter = 0;
  uint64_t format = 0;
  uint64_t modifier = 0;
  uint64_t count = 0;
  if (!UnpackFields(payload, 6, &fields) ||
      fields[0] != "dma-buf-ARGB8888-premultiplied-sRGB-full" ||
      !ParseUnsigned(fields[1], &adapter) || !adapter ||
      !ParseUnsigned(fields[2], &format) || format != kGpuArgb8888 ||
      !ParseUnsigned(fields[3], &modifier) ||
      !ParseUnsigned(fields[4], &count) || !count || count > 4 ||
      !UnpackFields(fields[5], count * 3, &planes)) {
    return false;
  }
  GpuLayout result{adapter, static_cast<uint32_t>(format), modifier, {}};
  for (size_t i = 0; i < count; ++i) {
    uint64_t stride = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    if (!ParseUnsigned(planes[i * 3], &stride) || stride > INT_MAX ||
        !ParseUnsigned(planes[i * 3 + 1], &offset) ||
        !ParseUnsigned(planes[i * 3 + 2], &size)) {
      return false;
    }
    result.planes.push_back({static_cast<uint32_t>(stride), offset, size});
  }
  *layout = std::move(result);
  return true;
}

}  // namespace alloy::guest::media
