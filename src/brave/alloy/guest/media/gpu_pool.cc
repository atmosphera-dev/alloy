// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/gpu_pool.h"
#include <limits>
#include <utility>
namespace alloy::guest::media {
GpuPool::GpuPool(std::unique_ptr<GpuCopier> copier) : copier_(std::move(copier)) {}
bool GpuPool::Configure(uint32_t slots, uint64_t bytes) {
  if (capacity_ || retired_ || !copier_ || !slots || bytes < uint64_t(slots) * 4) return false;
  capacity_ = slots; budget_ = bytes; return true;
}
std::optional<stream::FrameInfo> GpuPool::Capture(Owner owner, uint64_t generation,
    uint64_t surface, const GpuSource& source, uint64_t capture,
    std::optional<uint64_t> reference, int64_t source_time) {
  if (surface > 1 || retired_ || !capacity_ || !generation) return std::nullopt;
  auto& sequence = sequence_[surface];
  if (sequence == std::numeric_limits<uint64_t>::max()) { Retire(); return std::nullopt; }
  ++sequence;
  auto drop = [&]() -> std::optional<stream::FrameInfo> { ++dropped_[surface]; return std::nullopt; };
  size_t stride = 0, minimum = 0;
  if (!ValidateGpuSource(source) || !stream::FrameBytes(source.width, source.height, &stride, &minimum) ||
      live_.size() >= capacity_ || minimum > budget_ - bytes_ ||
      next_token_ == std::numeric_limits<uint64_t>::max()) return drop();
  GpuAllocation allocation;
  uint64_t bytes = 0;
  if (!copier_ || !copier_->Copy(source, &allocation) ||
      !GpuLayoutBytes(allocation.layout, source.width, source.height, &bytes) ||
      allocation.planes.size() != allocation.layout.planes.size() || !allocation.acquire.is_valid() ||
      bytes > budget_ - bytes_) return drop();
  stream::FrameInfo info;
  info.owner = owner; info.token = next_token_++; info.generation = generation;
  info.sequence = sequence; info.dropped = dropped_[surface]; info.time_us = capture;
  info.surface = surface; info.width = source.width; info.height = source.height;
  info.bytes = bytes; info.has_reference = reference.has_value();
  info.reference_time_us = reference.value_or(0); info.source_time_us = source_time;
  info.gpu = allocation.layout;
  bytes_ += bytes;
  live_.emplace(info.token, Slot{info, std::move(allocation)});
  return info;
}
std::vector<int> GpuPool::Handles(uint64_t token) const {
  std::vector<int> result;
  auto it = live_.find(token);
  if (it == live_.end()) return result;
  for (const auto& fd : it->second.allocation.planes) result.push_back(fd.get());
  result.push_back(it->second.allocation.acquire.get());
  return result;
}
bool GpuPool::Release(Owner owner, uint64_t token) {
  auto it = live_.find(token);
  if (it == live_.end() || it->second.info.owner != owner) return false;
  bytes_ -= it->second.info.bytes; live_.erase(it); return true;
}
void GpuPool::Drop(Owner owner, uint64_t token) {
  auto it = live_.find(token);
  if (it == live_.end() || it->second.info.owner != owner) return;
  ++dropped_[it->second.info.surface]; Release(owner, token);
}
void GpuPool::Retire() { retired_ = true; live_.clear(); bytes_ = 0; }
bool GpuPool::FailLease(Owner owner, uint64_t token) {
  const auto slot = live_.find(token);
  if (slot == live_.end() || slot->second.info.owner != owner) return false;
  Retire();  // Terminal: no failed allocation (or pool credit) may be reused.
  return true;
}
void GpuPool::ResetCopier(std::unique_ptr<GpuCopier> copier) { copier_ = std::move(copier); }
}  // namespace alloy::guest::media
