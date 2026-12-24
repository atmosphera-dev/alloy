// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GPU_GPU_BUFFER_H_
#define BRAVE_ALLOY_GPU_GPU_BUFFER_H_

#include <functional>
#include <memory>

#include "brave/alloy/gpu/gpu_sync.h"
#include "brave/alloy/gpu/gpu_types.h"
#include "cef/include/alloy/alloy_gpu.h"

namespace alloy::gpu {

// Internal construction seam after validation. Tests pass fake native storage
// and a custom fence validator to exercise the counted-reference lifetime
// without a GPU. Real DMA-BUF ingress must validate handles first.
CefRefPtr<AlloyGpuBuffer> MakeValidatedGpuBuffer(
    GpuAllocation allocation,
    std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release,
    std::function<bool(int)> validate_fence = IsSyncFile,
    std::function<void()> failed = {});

}  // namespace alloy::gpu

#endif  // BRAVE_ALLOY_GPU_GPU_BUFFER_H_
