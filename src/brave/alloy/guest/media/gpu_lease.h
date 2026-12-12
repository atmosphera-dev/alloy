// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_LEASE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_LEASE_H_
#include "brave/alloy/guest/media/gpu_sync.h"
#include "brave/alloy/guest/stream/frame_info.h"
#include "brave/alloy/guest/stream/frame_membership.h"
#include "cef/include/alloy/alloy_guest_stream.h"
namespace alloy::guest::media {
// Internal construction seam after transport validation. Tests use fake native
// storage here to exercise the very same counted-reference lifetime without a
// GPU. The public SDK/resource ingress always uses ImportGpuFrame below.
CefRefPtr<AlloyGuestFrame> MakeValidatedGpuFrame(stream::FrameInfo info,
    GpuAllocation allocation, std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release, std::function<bool(int)> validate_fence = IsSyncFile,
    std::function<void()> failed = {}, std::shared_ptr<stream::FrameMembership> membership = {});
CefRefPtr<AlloyGuestFrame> ImportGpuFrame(stream::FrameInfo info,
    std::vector<base::ScopedFD> handles, std::shared_ptr<GpuRetirements> retirements,
    std::function<void()> release, std::function<void()> failed = {},
    std::shared_ptr<stream::FrameMembership> membership = {});
}  // namespace alloy::guest::media
#endif
