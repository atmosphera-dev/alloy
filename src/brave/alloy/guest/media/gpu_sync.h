// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_SYNC_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_SYNC_H_

#include "brave/alloy/gpu/gpu_sync.h"

namespace alloy::guest::media {
using alloy::gpu::FenceProbe;
using alloy::gpu::FenceState;
using alloy::gpu::GpuRetirements;
using alloy::gpu::IsSyncFile;
using alloy::gpu::ProbeSyncFile;
namespace internal {
using alloy::gpu::internal::ProbeSyncFileWith;
}  // namespace internal
}  // namespace alloy::guest::media

#endif
