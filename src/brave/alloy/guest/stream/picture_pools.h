// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_
#define BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_

#include <utility>

#include "base/check.h"
#include "brave/alloy/guest/media/gpu_pool.h"
#include "brave/alloy/guest/stream/frame_pool.h"
#include "brave/alloy/guest/session/view_referee.h"

namespace alloy::guest::stream {
// One producer/credit lane. Switching moves the capture progress, not the
// resources: both backings still accept releases from their original owners.
class PicturePools {
 public:
  explicit PicturePools(std::shared_ptr<ViewReferee> referee = {}) : referee_(std::move(referee)) {}
  ~PicturePools() { Retire(); }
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
    return Track(cpu_.Capture(owner, generation, surface, width, height, pixels,
                        capture, reference, source, gpu_.held_slots(), gpu_.held_bytes()));
  }

  std::optional<FrameInfo> CaptureGpu(Owner owner, uint64_t generation,
      uint64_t surface, const media::GpuSource& picture, uint64_t capture,
      std::optional<uint64_t> reference, int64_t source, bool* unavailable) {
    if (!gpu_active_) return std::nullopt;
    return Track(gpu_.Capture(owner, generation, surface, picture, capture, reference,
                        source, unavailable, cpu_.held_slots(), cpu_.held_bytes()));
  }

  int CpuHandle(uint64_t token) const { return cpu_.Handle(token); }
  std::vector<int> GpuHandles(uint64_t token) const { return gpu_.Handles(token); }
  void Drop(Owner owner, uint64_t token) {
    EndFrame(owner, token, ViewReferee::Outcome::kFailed);
    if (gpu_active_) gpu_.Drop(owner, token);
    else cpu_.Drop(owner, token);
  }
  bool Release(Owner owner, uint64_t token) {
    const bool released = gpu_.Release(owner, token) || cpu_.Release(owner, token);
    if (released) EndFrame(owner, token, ViewReferee::Outcome::kDelivered);
    return released;
  }
  bool FailGpuLease(Owner owner, uint64_t token, bool* current_copier) {
    const bool failed = gpu_.FailLease(owner, token, current_copier);
    if (failed) EndFrame(owner, token, ViewReferee::Outcome::kFailed);
    return failed;
  }
  bool Publish(Owner owner, uint64_t token, std::function<void()> announce) {
    if (!referee_) { announce(); return true; }
    const auto found = tickets_.find(token);
    return found != tickets_.end() && found->second.owner == owner &&
        referee_->Commit(found->second.frame, {}, std::move(announce));
  }
  void Retire() {
    while (!tickets_.empty()) EndFrame(tickets_.begin()->second.owner, tickets_.begin()->first,
                                      ViewReferee::Outcome::kRetired);
    gpu_.Retire(); cpu_.Retire();
  }

 private:
  std::optional<FrameInfo> Track(std::optional<FrameInfo> info) {
    if (!info || !referee_) return info;
    const auto pair = referee_->AdmitPair(
        {info->owner, info->generation, ViewReferee::Kind::kFrame, info->token}, {},
        {info->owner, info->generation, ViewReferee::Kind::kLease, info->token}, {});
    if (!pair.first) { Drop(info->owner, info->token); return {}; }
    tickets_.emplace(info->token, Tickets{info->owner, pair.first, pair.second});
    return info;
  }
  void EndFrame(Owner owner, uint64_t token, ViewReferee::Outcome outcome) {
    const auto found = tickets_.find(token);
    if (found == tickets_.end() || found->second.owner != owner) return;
    const auto tickets = found->second;
    tickets_.erase(found);
    referee_->Resolve(tickets.frame, ViewReferee::Outcome::kRetired);
    referee_->Resolve(tickets.lease, outcome);
    referee_->ForgetCpu(owner, token);
  }
  struct Tickets { Owner owner; ViewReferee::Ticket frame, lease; };
  const std::shared_ptr<ViewReferee> referee_;
  std::map<uint64_t, Tickets> tickets_;
  bool gpu_active_ = false;
  FramePool cpu_;
  media::GpuPool gpu_{nullptr};
};
}  // namespace alloy::guest::stream
#endif  // BRAVE_ALLOY_GUEST_STREAM_PICTURE_POOLS_H_
