// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_TYPES_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_TYPES_H_

#include <string>

#include "brave/alloy/gpu/gpu_types.h"

namespace alloy::guest::media {
using alloy::gpu::CreateNativeGpuCopier;
using alloy::gpu::GpuAdapterPath;
using alloy::gpu::GpuAllocation;
using alloy::gpu::GpuCopier;
using alloy::gpu::GpuLayout;
using alloy::gpu::GpuLayoutBytes;
using alloy::gpu::GpuPlane;
using alloy::gpu::GpuSource;
using alloy::gpu::kGpuAbgr8888;
using alloy::gpu::kGpuArgb8888;
using alloy::gpu::ProbeNativeGpuCopier;
using alloy::gpu::ValidateGpuHandles;
using alloy::gpu::ValidateGpuSource;

bool PackGpuLayout(const GpuLayout& layout, std::string* payload);
bool UnpackGpuLayout(const std::string& payload, GpuLayout* layout);
}  // namespace alloy::guest::media

#endif
