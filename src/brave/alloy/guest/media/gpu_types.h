// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_TYPES_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_TYPES_H_
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "base/files/scoped_file.h"
namespace alloy::guest::media {
// These values describe the owned output, not callback-scoped CEF handles.
inline constexpr uint32_t kGpuArgb8888 = 0x34325241;
inline constexpr uint32_t kGpuAbgr8888 = 0x34324241;
struct GpuPlane {
  uint32_t stride = 0;
  uint64_t offset = 0;
  uint64_t size = 0;
  bool operator==(const GpuPlane&) const = default;
};
struct GpuLayout {
  uint64_t adapter = 0;  // Linux render-node st_rdev, never an FD number.
  uint32_t format = 0;
  uint64_t modifier = 0;
  std::vector<GpuPlane> planes;
  bool operator==(const GpuLayout&) const = default;
};
// Borrowed source descriptors are usable only during OnAcceleratedPaint.
struct GpuSource {
  int width = 0, height = 0;
  uint32_t format = 0;
  uint64_t modifier = 0;
  std::vector<int> handles;
  std::vector<GpuPlane> planes;
  int coded_width = 0, coded_height = 0, x = 0, y = 0;
};
struct GpuAllocation {
  GpuLayout layout;
  std::vector<base::ScopedFD> planes;
  base::ScopedFD acquire;
};
bool GpuLayoutBytes(const GpuLayout& layout, int width, int height, uint64_t* bytes);
bool ValidateGpuSource(const GpuSource& source);
bool PackGpuLayout(const GpuLayout& layout, std::string* payload);
bool UnpackGpuLayout(const std::string& payload, GpuLayout* layout);
bool GpuAdapterPath(const std::string& path);
bool ValidateGpuHandles(const GpuAllocation& allocation);
class GpuCopier {
 public:
  virtual ~GpuCopier() = default;
  // Success means all source reads completed, including on error exits. The
  // returned descriptors pin different, transport-owned storage, not CEF's BO.
  virtual bool Copy(const GpuSource& source, GpuAllocation* output) = 0;
};
std::unique_ptr<GpuCopier> CreateNativeGpuCopier(const std::string& adapter);
bool ProbeNativeGpuCopier(const std::string& adapter);
}  // namespace alloy::guest::media
#endif
