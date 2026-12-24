// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/gpu/osr_frame_state.h"

#include <cstring>
#include <limits>
#include <utility>

namespace alloy::gpu {

bool ValidateOsrBindingLimits(uint32_t frame_slots, uint64_t byte_budget) {
  return frame_slots >= kMinOsrFrameSlots && frame_slots <= kMaxOsrFrameSlots &&
         byte_budget >= kMinOsrByteBudget;
}

bool OsrCpuFrameBytes(int width, int height, size_t* stride, size_t* bytes) {
  if (!stride || !bytes || width <= 0 || height <= 0) {
    return false;
  }
  const size_t w = static_cast<size_t>(width);
  const size_t h = static_cast<size_t>(height);
  if (w > std::numeric_limits<size_t>::max() / 4) {
    return false;
  }
  const size_t row = w * 4;
  if (h > std::numeric_limits<size_t>::max() / row) {
    return false;
  }
  *stride = row;
  *bytes = row * h;
  return true;
}

OsrFramePool::OsrFramePool() = default;
OsrFramePool::~OsrFramePool() { Retire(); }

bool OsrFramePool::Configure(uint32_t max_slots, uint64_t max_bytes) {
  std::lock_guard lock(mutex_);
  if (configured_ || retired_ || !max_slots ||
      max_bytes < static_cast<uint64_t>(max_slots) * 4) {
    return false;
  }
  capacity_ = max_slots;
  budget_ = max_bytes;
  configured_ = true;
  return true;
}

void OsrFramePool::ResetCopier(std::unique_ptr<GpuCopier> copier) {
  std::lock_guard lock(mutex_);
  if (retired_) return;
  ++epoch_;
  copier_ = std::move(copier);
}

bool OsrFramePool::HasCopier() const {
  std::lock_guard lock(mutex_);
  return !!copier_;
}

std::optional<OsrCpuCapture> OsrFramePool::CaptureCpu(uint64_t surface,
                                                      int width,
                                                      int height,
                                                      const void* pixels,
                                                      bool has_source_time,
                                                      int64_t source_time_us,
                                                      bool* cpu_progress) {
  if (cpu_progress) *cpu_progress = false;
  std::lock_guard lock(mutex_);
  if (retired_ || !configured_ || surface > 1) {
    return std::nullopt;
  }
  auto& sequence = sequence_[surface];
  if (sequence == std::numeric_limits<uint64_t>::max()) {
    retired_ = true;
    return std::nullopt;
  }
  ++sequence;
  size_t stride = 0;
  size_t byte_size = 0;
  if (!pixels || !OsrCpuFrameBytes(width, height, &stride, &byte_size) ||
      live_.size() >= capacity_ ||
      next_token_ == std::numeric_limits<uint64_t>::max() ||
      byte_size > budget_ - bytes_) {
    ++dropped_[surface];
    return std::nullopt;
  }
  OsrCpuCapture capture;
  capture.pixels.resize(byte_size);
  memcpy(capture.pixels.data(), pixels, byte_size);
  const uint64_t token = next_token_++;
  capture.meta = {surface, sequence, dropped_[surface], source_time_us,
                  width,   height,   stride,            byte_size};
  capture.ticket = {token, surface, byte_size, epoch_};
  bytes_ += byte_size;
  live_.emplace(token, Slot{byte_size, epoch_, false});
  if (cpu_progress && surface == 0 &&
      (!has_source_time || source_time_us > 0)) {
    *cpu_progress = true;
  }
  return capture;
}

std::optional<OsrGpuCapture> OsrFramePool::CaptureGpu(uint64_t surface,
                                                      const GpuSource& source,
                                                      int64_t source_time_us,
                                                      bool* unavailable) {
  if (unavailable) *unavailable = false;
  std::lock_guard lock(mutex_);
  if (retired_ || !configured_ || surface > 1) {
    return std::nullopt;
  }
  auto& sequence = sequence_[surface];
  if (sequence == std::numeric_limits<uint64_t>::max()) {
    retired_ = true;
    return std::nullopt;
  }
  ++sequence;
  size_t stride = 0;
  size_t minimum = 0;
  if (live_.size() >= capacity_ ||
      next_token_ == std::numeric_limits<uint64_t>::max()) {
    ++dropped_[surface];
    return std::nullopt;
  }
  const uint64_t remaining = budget_ - bytes_;
  const bool valid_source =
      ValidateGpuSource(source) &&
      OsrCpuFrameBytes(source.width, source.height, &stride, &minimum);
  if (valid_source && minimum > remaining) {
    ++dropped_[surface];
    return std::nullopt;
  }
  GpuAllocation allocation;
  uint64_t bytes = 0;
  if (!valid_source || !copier_ || !copier_->Copy(source, &allocation) ||
      !GpuLayoutBytes(allocation.layout, source.width, source.height, &bytes) ||
      allocation.planes.size() != allocation.layout.planes.size() ||
      !allocation.acquire.is_valid() || bytes > budget_) {
    if (unavailable) *unavailable = true;
    ++dropped_[surface];
    return std::nullopt;
  }
  if (bytes > remaining) {
    ++dropped_[surface];
    return std::nullopt;
  }
  const uint64_t token = next_token_++;
  OsrGpuCapture capture;
  capture.meta = {surface,       sequence,      dropped_[surface],
                  source_time_us, source.width, source.height,
                  0,             static_cast<size_t>(bytes)};
  capture.allocation = std::move(allocation);
  capture.ticket = {token, surface, bytes, epoch_};
  bytes_ += bytes;
  live_.emplace(token, Slot{bytes, epoch_, true});
  return capture;
}

bool OsrFramePool::Release(uint64_t token) {
  std::lock_guard lock(mutex_);
  auto it = live_.find(token);
  if (it == live_.end()) return false;
  bytes_ -= it->second.bytes;
  live_.erase(it);
  return true;
}

bool OsrFramePool::FailLease(uint64_t token,
                             bool* current_copier,
                             uint64_t* failed_epoch) {
  if (current_copier) *current_copier = false;
  if (failed_epoch) *failed_epoch = 0;
  std::lock_guard lock(mutex_);
  auto it = live_.find(token);
  if (it == live_.end()) return false;
  if (failed_epoch) *failed_epoch = it->second.epoch;
  if (it->second.gpu && copier_ && it->second.epoch == epoch_) {
    copier_.reset();
    if (current_copier) *current_copier = true;
  }
  bytes_ -= it->second.bytes;
  live_.erase(it);
  return true;
}

void OsrFramePool::Retire() {
  std::lock_guard lock(mutex_);
  retired_ = true;
  copier_.reset();
  live_.clear();
  bytes_ = 0;
}

size_t OsrFramePool::held_slots() const {
  std::lock_guard lock(mutex_);
  return live_.size();
}

uint64_t OsrFramePool::held_bytes() const {
  std::lock_guard lock(mutex_);
  return bytes_;
}

uint64_t OsrFramePool::dropped_count(uint64_t surface) const {
  std::lock_guard lock(mutex_);
  return surface <= 1 ? dropped_[surface] : 0;
}

uint64_t OsrFramePool::sequence_count(uint64_t surface) const {
  std::lock_guard lock(mutex_);
  return surface <= 1 ? sequence_[surface] : 0;
}

uint64_t OsrFramePool::copier_epoch() const {
  std::lock_guard lock(mutex_);
  return epoch_;
}

OsrFrameSession::OsrFrameSession(
    std::string render_node,
    bool admitted,
    std::string initial_reason,
    GpuRecovery::Service initial_service,
    std::unique_ptr<GpuCopier> initial_copier,
    CopierFactory copier_factory,
    ModeCallback on_mode_changed,
    SharedTextureCallback set_shared_texture)
    : render_node_(std::move(render_node)),
      copier_factory_(std::move(copier_factory)),
      on_mode_changed_(std::move(on_mode_changed)),
      set_shared_texture_(std::move(set_shared_texture)),
      recovery_(admitted),
      last_service_(initial_service),
      mode_(admitted ? OsrGpuMode::kGpu : OsrGpuMode::kCpuOnly),
      initial_reason_(std::move(initial_reason)),
      shared_texture_requested_(admitted) {
  if (admitted && initial_copier) {
    pool_.ResetCopier(std::move(initial_copier));
  }
}

bool OsrFrameSession::Configure(uint32_t max_slots, uint64_t max_bytes) {
  return pool_.Configure(max_slots, max_bytes);
}

void OsrFrameSession::EmitInitialModeIfCpuOnly() {
  if (retired_ || initial_mode_emitted_) return;
  initial_mode_emitted_ = true;
  if (mode_ == OsrGpuMode::kCpuOnly && on_mode_changed_) {
    on_mode_changed_(OsrGpuMode::kCpuOnly, initial_reason_);
  }
}

std::optional<OsrCpuCapture> OsrFrameSession::OnCpuPaint(
    uint64_t surface,
    int width,
    int height,
    const void* pixels,
    bool has_source_time,
    int64_t source_time_us) {
  if (retired_ || recovery_.wants_gpu()) {
    return std::nullopt;
  }
  bool progress = false;
  auto capture = pool_.CaptureCpu(surface, width, height, pixels,
                                  has_source_time, source_time_us, &progress);
  if (progress) {
    cpu_progress_ = true;
  }
  return capture;
}

std::optional<OsrGpuCapture> OsrFrameSession::OnGpuPaint(
    uint64_t surface,
    const GpuSource& source,
    int64_t source_time_us,
    GpuRecovery::Service service,
    GpuRecovery::Budget budget,
    base::TimeTicks now) {
  if (retired_ || !recovery_.wants_gpu()) {
    return std::nullopt;
  }
  bool unavailable = false;
  auto capture =
      pool_.CaptureGpu(surface, source, source_time_us, &unavailable);
  if (unavailable) {
    HandleCaptureFailure(service, budget, now, "gpu-copy-failed");
    return std::nullopt;
  }
  if (!capture) {
    return std::nullopt;
  }
  if (service.id > 0) {
    last_service_ = service;
  }
  if (recovery_.state() == GpuRecovery::State::kTryingGpu) {
    recovery_.GpuPicture();
    ApplyMode(OsrGpuMode::kGpu, "");
  }
  return capture;
}

void OsrFrameSession::HandleGpuCrash(GpuRecovery::Service failed,
                                     GpuRecovery::Budget budget,
                                     base::TimeTicks now) {
  if (retired_ || recovery_.state() == GpuRecovery::State::kCpuOnly) return;
  if (failed.id > 0 && last_service_.id > failed.id) return;
  last_service_ = failed;
  recovery_.ProcessCrashed(failed, budget, now);
  cpu_progress_ = false;
  pool_.ResetCopier(nullptr);
  SyncSharedTexture(false);
  const auto next = recovery_.state() == GpuRecovery::State::kCpuOnly
                        ? OsrGpuMode::kCpuOnly
                        : OsrGpuMode::kCpuFallback;
  ApplyMode(next, "gpu-process-crashed");
}

void OsrFrameSession::HandleCaptureFailure(GpuRecovery::Service service,
                                           GpuRecovery::Budget budget,
                                           base::TimeTicks now,
                                           const std::string& reason) {
  if (retired_ || !recovery_.wants_gpu()) return;
  last_service_ = service;
  if (service.id > 0) {
    recovery_.PictureFailed(service, budget, now);
  } else {
    recovery_.ServiceLost({});
  }
  cpu_progress_ = false;
  pool_.ResetCopier(nullptr);
  SyncSharedTexture(false);
  const auto next = recovery_.state() == GpuRecovery::State::kCpuOnly
                        ? OsrGpuMode::kCpuOnly
                        : OsrGpuMode::kCpuFallback;
  ApplyMode(next, reason);
}

bool OsrFrameSession::HandleLeaseFailure(uint64_t failed_epoch,
                                         GpuRecovery::Service service,
                                         GpuRecovery::Budget budget,
                                         base::TimeTicks now,
                                         const std::string& reason) {
  if (retired_ || pool_.copier_epoch() != failed_epoch) {
    return false;
  }
  HandleCaptureFailure(service, budget, now, reason);
  return true;
}

void OsrFrameSession::PollRecovery(GpuRecovery::Service service,
                                   GpuRecovery::Budget budget,
                                   base::TimeTicks now) {
  if (retired_) return;
  if (last_service_.id && service.id != last_service_.id) {
    recovery_.ServiceLost(last_service_);
  }
  last_service_ = service;
  if (!recovery_.wants_gpu()) {
    SyncSharedTexture(false);
    const auto next = recovery_.state() == GpuRecovery::State::kCpuOnly
                          ? OsrGpuMode::kCpuOnly
                          : OsrGpuMode::kCpuFallback;
    if (next != mode_) {
      ApplyMode(next, next == OsrGpuMode::kCpuOnly ? "gpu-recovery-exhausted"
                                                   : "gpu-service-lost");
    }
  }
  if (recovery_.state() != GpuRecovery::State::kCpu) {
    return;
  }
  if (!recovery_.BeginRetry(service, now, cpu_progress_)) {
    return;
  }
  auto copier =
      copier_factory_ ? copier_factory_(render_node_) : nullptr;
  if (!copier) {
    HandleCaptureFailure(service, budget, now, "gpu-copier-init-failed");
    return;
  }
  pool_.ResetCopier(std::move(copier));
  SyncSharedTexture(true);
}

void OsrFrameSession::Retire() {
  if (retired_) return;
  retired_ = true;
  pool_.Retire();
  SyncSharedTexture(false);
}

void OsrFrameSession::ApplyMode(OsrGpuMode next, const std::string& reason) {
  if (next == mode_) return;
  mode_ = next;
  initial_mode_emitted_ = true;
  if (on_mode_changed_) {
    on_mode_changed_(next, reason);
  }
}

void OsrFrameSession::SyncSharedTexture(bool enabled) {
  if (shared_texture_requested_ == enabled) return;
  shared_texture_requested_ = enabled;
  if (set_shared_texture_) {
    set_shared_texture_(enabled);
  }
}

}  // namespace alloy::gpu
