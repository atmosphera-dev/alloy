// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_types.h"
#include "brave/alloy/guest/media/gpu_sync.h"
#include "brave/alloy/guest/session/extensions.h"
#include <algorithm>
#include <climits>
#include <limits>
#include <sys/ioctl.h>
#include <unistd.h>
namespace alloy::guest::media {
bool GpuAdapterPath(const std::string& path) {
  constexpr char prefix[] = "/dev/dri/renderD";
  return path.starts_with(prefix) && path.size() > sizeof(prefix) - 1 &&
      path.size() <= sizeof(prefix) + 9 &&
      std::all_of(path.begin() + sizeof(prefix) - 1, path.end(), [](char c) { return c >= '0' && c <= '9'; });
}
bool ValidateGpuSource(const GpuSource& source) {
  const int width = source.coded_width ? source.coded_width : source.width;
  const int height = source.coded_height ? source.coded_height : source.height;
  if (source.width <= 0 || source.height <= 0 || source.x < 0 || source.y < 0 ||
      source.x > width || source.y > height || source.width > width - source.x ||
      source.height > height - source.y || source.planes.empty() || source.planes.size() > 4 ||
      source.handles.size() != source.planes.size() ||
      (source.format != kGpuArgb8888 && source.format != kGpuAbgr8888)) return false;
  for (size_t i = 0; i < source.planes.size(); ++i)
    if (source.handles[i] < 0 || !source.planes[i].stride || source.planes[i].stride > INT_MAX ||
        source.planes[i].offset > INT_MAX) return false;
  return true;
}
bool GpuLayoutBytes(const GpuLayout& layout, int width, int height, uint64_t* bytes) {
  if (!bytes || width <= 0 || height <= 0 || !layout.adapter ||
      layout.format != kGpuArgb8888 || layout.planes.empty() || layout.planes.size() > 4) return false;
  uint64_t total = 0;
  for (const auto& plane : layout.planes) {
    if (!plane.stride || plane.stride > INT_MAX || plane.offset > INT_MAX ||
        !plane.size || plane.size > uint64_t(std::numeric_limits<off_t>::max()) ||
        plane.offset >= plane.size || plane.stride > plane.size - plane.offset ||
        plane.size > std::numeric_limits<size_t>::max() - total) return false;
    total += plane.size;
  }
  const auto& main = layout.planes.front();
  // Only the primary plane is a full ARGB image. Modifier auxiliary planes can
  // have different geometry; their exact FD extents are still checked above.
  if (uint64_t(width) * 4 > main.stride ||
      uint64_t(height - 1) > (main.size - main.offset - uint64_t(width) * 4) / main.stride)
    return false;
  *bytes = total; return true;
}
bool PackGpuLayout(const GpuLayout& layout, std::string* payload) {
  std::vector<std::string> planes;
  for (auto plane : layout.planes) {
    planes.push_back(std::to_string(plane.stride)); planes.push_back(std::to_string(plane.offset));
    planes.push_back(std::to_string(plane.size));
  }
  std::string packed;
  return PackFields(planes, &packed) && PackFields({"dma-buf-ARGB8888-premultiplied-sRGB-full",
      std::to_string(layout.adapter), std::to_string(layout.format), std::to_string(layout.modifier),
      std::to_string(layout.planes.size()), packed}, payload);
}
bool UnpackGpuLayout(const std::string& payload, GpuLayout* layout) {
  std::vector<std::string> fields, planes;
  uint64_t adapter, format, modifier, count;
  if (!UnpackFields(payload, 6, &fields) || fields[0] != "dma-buf-ARGB8888-premultiplied-sRGB-full" ||
      !ParseUnsigned(fields[1], &adapter) || !adapter || !ParseUnsigned(fields[2], &format) ||
      format != kGpuArgb8888 || !ParseUnsigned(fields[3], &modifier) ||
      !ParseUnsigned(fields[4], &count) || !count || count > 4 ||
      !UnpackFields(fields[5], count * 3, &planes)) return false;
  GpuLayout result{adapter, static_cast<uint32_t>(format), modifier, {}};
  for (size_t i = 0; i < count; ++i) {
    uint64_t stride, offset, size;
    if (!ParseUnsigned(planes[i*3], &stride) || stride > INT_MAX ||
        !ParseUnsigned(planes[i*3+1], &offset) || !ParseUnsigned(planes[i*3+2], &size)) return false;
    result.planes.push_back({static_cast<uint32_t>(stride), offset, size});
  }
  *layout = std::move(result); return true;
}
bool ValidateGpuHandles(const GpuAllocation& allocation) {
  if (allocation.layout.planes.size() != allocation.planes.size() ||
      !IsSyncFile(allocation.acquire.get())) return false;
  // DMA_BUF_IOCTL_EXPORT_SYNC_FILE identifies dma-bufs without mapping them or
  // blocking for implicit synchronization. Stable Linux UAPI (dma-buf.h).
  struct ExportSync { uint32_t flags; int32_t fd; };
  constexpr unsigned long request = _IOWR('b', 2, ExportSync);
  for (size_t i = 0; i < allocation.planes.size(); ++i) {
    const int fd = allocation.planes[i].get();
    if (fd < 0 || lseek(fd, 0, SEEK_END) != static_cast<off_t>(allocation.layout.planes[i].size)) return false;
    ExportSync sync{1, -1};  // DMA_BUF_SYNC_READ
    if (ioctl(fd, request, &sync)) return false;
    base::ScopedFD exported(sync.fd);
    if (!IsSyncFile(exported.get())) return false;
  }
  return true;
}
}  // namespace alloy::guest::media
