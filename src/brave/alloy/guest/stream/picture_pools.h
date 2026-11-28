// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_
#define BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_

#include <utility>

#include "base/check.h"
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/stream/frame_pool.h"

namespace alloy::guest::stream {
// One producer/credit lane. Switching moves the capture progress, not the
// resources: both backings still accept releases from their original owners.
class PicturePools {
 public:
  bool Configure(uint32_t slots, uint64_t bytes) {
    if (!cpu_.Configure(slots, bytes)) return false;
    CHECK(gpu_.Configure(slots, bytes));
    return true;
  }

  void UseGpu(std::unique_ptr<media::GpuCopier> copier) {
    CHECK(copier);
    gpu_.ResetCopier(std::move(copier));
    if (!std::exchange(gpu_active_, true))
      gpu_.ContinueFromCpu(cpu_.StopCapture());
  }

  void UseCpu() {
    if (std::exchange(gpu_active_, false))
      cpu_.StartAfterGpu(gpu_.StopCapture());
  }

  std::optional<FrameInfo> CaptureCpu(Owner owner, uint64_t generation,
      uint64_t surface, int width, int height, const void* pixels, uint64_t capture,
      std::optional<uint64_t> reference, int64_t source) {
    if (gpu_active_) return std::nullopt;
    return cpu_.Capture(owner, generation, surface, width, height, pixels,
                        capture, reference, source, gpu_.held_slots(), gpu_.held_bytes());
  }

  std::optional<FrameInfo> CaptureGpu(Owner owner, uint64_t generation,
      uint64_t surface, const media::GpuSource& picture, uint64_t capture,
      std::optional<uint64_t> reference, int64_t source, bool* unavailable) {
    if (!gpu_active_) return std::nullopt;
    return gpu_.Capture(owner, generation, surface, picture, capture, reference,
                        source, unavailable, cpu_.held_slots(), cpu_.held_bytes());
  }

  int CpuHandle(uint64_t token) const { return cpu_.Handle(token); }
  std::vector<int> GpuHandles(uint64_t token) const { return gpu_.Handles(token); }
  void Drop(Owner owner, uint64_t token) {
    if (gpu_active_) gpu_.Drop(owner, token);
    else cpu_.Drop(owner, token);
  }
  bool Release(Owner owner, uint64_t token) {
    return gpu_.Release(owner, token) || cpu_.Release(owner, token);
  }
  bool FailGpuLease(Owner owner, uint64_t token, bool* current_copier) {
    return gpu_.FailLease(owner, token, current_copier);
  }
  void Retire() { gpu_.Retire(); cpu_.Retire(); }

 private:
  bool gpu_active_ = false;
  FramePool cpu_;
  media::GpuPool gpu_{nullptr};
};
}  // namespace alloy::guest::stream
#endif  // BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_
