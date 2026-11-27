// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_GPU_POOL_H_
#define BRAVE_ALLOY_GUEST_MEDIA_GPU_POOL_H_
#include <map>
#include <optional>
#include "brave/alloy/guest/media/gpu_types.h"
#include "brave/alloy/guest/stream/frame_info.h"
namespace alloy::guest::media {
class GpuPool {
 public:
  explicit GpuPool(std::unique_ptr<GpuCopier> copier);
  bool Configure(uint32_t slots, uint64_t bytes);
  std::optional<stream::FrameInfo> Capture(Owner owner, uint64_t generation,
      uint64_t surface, const GpuSource& source, uint64_t capture,
      std::optional<uint64_t> reference, int64_t source_time);
  std::vector<int> Handles(uint64_t token) const;
  bool Release(Owner owner, uint64_t token);
  bool FailLease(Owner owner, uint64_t token);
  void Drop(Owner owner, uint64_t token);
  void Retire();
  void ResetCopier(std::unique_ptr<GpuCopier> copier);
 private:
  struct Slot { stream::FrameInfo info; GpuAllocation allocation; };
  std::unique_ptr<GpuCopier> copier_;
  std::map<uint64_t, Slot> live_;
  uint32_t capacity_ = 0;
  uint64_t budget_ = 0, bytes_ = 0, next_token_ = 1;
  uint64_t sequence_[2] = {}, dropped_[2] = {};
  bool retired_ = false;
};
}  // namespace alloy::guest::media
#endif
