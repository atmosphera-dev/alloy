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
      std::optional<uint64_t> reference, int64_t source_time,
      bool* unavailable = nullptr, size_t cpu_slots = 0, uint64_t cpu_bytes = 0);
  std::vector<int> Handles(uint64_t token) const;
  bool Release(Owner owner, uint64_t token);
  bool FailLease(Owner owner, uint64_t token, bool* current_copier = nullptr);
  void Drop(Owner owner, uint64_t token);
  void Retire();
  bool ResetCopier(std::unique_ptr<GpuCopier> copier);
  // Stop production, but keep old leases charged until their original release.
  stream::FrameProgress StopCapture();
  void ContinueFromCpu(stream::FrameProgress progress) { progress_ = progress; }
  size_t held_slots() const { return live_.size(); }
  uint64_t held_bytes() const { return bytes_; }
 private:
  struct Slot { stream::FrameInfo info; GpuAllocation allocation; uint64_t epoch; };
  std::unique_ptr<GpuCopier> copier_;
  std::map<uint64_t, Slot> live_;
  uint32_t capacity_ = 0;
  uint64_t budget_ = 0, bytes_ = 0;
  uint64_t epoch_ = 0;
  stream::FrameProgress progress_;
  bool retired_ = false;
};
}  // namespace alloy::guest::media
#endif
