// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GPU_OSR_FRAME_STATE_H_
#define BRAVE_ALLOY_GPU_OSR_FRAME_STATE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "base/time/time.h"
#include "brave/alloy/gpu/gpu_recovery.h"
#include "brave/alloy/gpu/gpu_types.h"

namespace alloy::gpu {

inline constexpr uint32_t kMinOsrFrameSlots = 2;
inline constexpr uint32_t kMaxOsrFrameSlots = 64;
inline constexpr uint64_t kMinOsrByteBudget = 1024u * 1024u;

// Mirrors alloy_gpu_frame_mode_t without introducing a CEF header dependency.
enum class OsrGpuMode {
  kGpu = 0,
  kCpuFallback = 1,
  kCpuOnly = 2,
};

bool ValidateOsrBindingLimits(uint32_t frame_slots, uint64_t byte_budget);

bool OsrCpuFrameBytes(int width, int height, size_t* stride, size_t* bytes);

struct OsrFrameMeta {
  uint64_t surface = 0;
  uint64_t sequence = 0;
  uint64_t dropped = 0;
  int64_t source_time_us = 0;
  int width = 0;
  int height = 0;
  size_t stride = 0;
  size_t byte_size = 0;
};

struct OsrLeaseTicket {
  uint64_t token = 0;
  uint64_t surface = 0;
  uint64_t bytes = 0;
  uint64_t epoch = 0;
};

struct OsrCpuCapture {
  OsrFrameMeta meta;
  std::vector<uint8_t> pixels;
  OsrLeaseTicket ticket;
};

struct OsrGpuCapture {
  OsrFrameMeta meta;
  GpuAllocation allocation;
  OsrLeaseTicket ticket;
};

// Thread-safe slot/byte accounting and copier ownership for one regular OSR
// frame binding. Frame capture runs on CEF UI while lease release/failure can
// run on the retirement worker or an application thread.
class OsrFramePool {
 public:
  OsrFramePool();
  ~OsrFramePool();

  bool Configure(uint32_t max_slots, uint64_t max_bytes);
  void ResetCopier(std::unique_ptr<GpuCopier> copier);
  bool HasCopier() const;

  std::optional<OsrCpuCapture> CaptureCpu(uint64_t surface,
                                          int width,
                                          int height,
                                          const void* pixels,
                                          bool has_source_time,
                                          int64_t source_time_us,
                                          bool* cpu_progress);

  std::optional<OsrGpuCapture> CaptureGpu(uint64_t surface,
                                          const GpuSource& source,
                                          int64_t source_time_us,
                                          bool* unavailable);

  bool Release(uint64_t token);
  bool FailLease(uint64_t token,
                 bool* current_copier,
                 uint64_t* failed_epoch = nullptr);
  void Retire();

  size_t held_slots() const;
  uint64_t held_bytes() const;
  uint64_t dropped_count(uint64_t surface) const;
  uint64_t sequence_count(uint64_t surface) const;
  uint64_t copier_epoch() const;

 private:
  struct Slot {
    uint64_t bytes = 0;
    uint64_t epoch = 0;
    bool gpu = false;
  };

  mutable std::mutex mutex_;
  std::unique_ptr<GpuCopier> copier_;
  std::map<uint64_t, Slot> live_;
  std::array<uint64_t, 2> sequence_ = {};
  std::array<uint64_t, 2> dropped_ = {};
  uint64_t next_token_ = 1;
  uint64_t epoch_ = 0;
  uint32_t capacity_ = 0;
  uint64_t budget_ = 0;
  uint64_t bytes_ = 0;
  bool configured_ = false;
  bool retired_ = false;
};

// UI-sequence policy coordinator for one regular OSR frame binding. Combines
// GpuRecovery, OsrFramePool, mode transition reporting, and shared-texture
// toggling without depending on CEF types.
class OsrFrameSession {
 public:
  using CopierFactory =
      std::function<std::unique_ptr<GpuCopier>(const std::string& adapter)>;
  using ModeCallback =
      std::function<void(OsrGpuMode mode, const std::string& reason)>;
  using SharedTextureCallback = std::function<void(bool enabled)>;

  OsrFrameSession(std::string render_node,
                  bool admitted,
                  std::string initial_reason,
                  GpuRecovery::Service initial_service,
                  std::unique_ptr<GpuCopier> initial_copier,
                  CopierFactory copier_factory,
                  ModeCallback on_mode_changed,
                  SharedTextureCallback set_shared_texture);

  bool Configure(uint32_t max_slots, uint64_t max_bytes);

  OsrGpuMode mode() const { return mode_; }
  GpuRecovery::State recovery_state() const { return recovery_.state(); }
  bool wants_gpu() const { return recovery_.wants_gpu(); }
  bool needs_recovery_poll() const {
    return recovery_.state() == GpuRecovery::State::kCpu;
  }
  bool retired() const { return retired_; }
  bool cpu_progress() const { return cpu_progress_; }
  OsrFramePool& pool() { return pool_; }
  const OsrFramePool& pool() const { return pool_; }

  // Emits initial mode notification for CPU_ONLY startup if needed.
  void EmitInitialModeIfCpuOnly();

  std::optional<OsrCpuCapture> OnCpuPaint(uint64_t surface,
                                          int width,
                                          int height,
                                          const void* pixels,
                                          bool has_source_time,
                                          int64_t source_time_us);

  std::optional<OsrGpuCapture> OnGpuPaint(uint64_t surface,
                                          const GpuSource& source,
                                          int64_t source_time_us,
                                          GpuRecovery::Service service,
                                          GpuRecovery::Budget budget,
                                          base::TimeTicks now);

  void HandleGpuCrash(GpuRecovery::Service failed,
                      GpuRecovery::Budget budget,
                      base::TimeTicks now);

  void HandleCaptureFailure(GpuRecovery::Service service,
                            GpuRecovery::Budget budget,
                            base::TimeTicks now,
                            const std::string& reason);

  bool HandleLeaseFailure(uint64_t failed_epoch,
                          GpuRecovery::Service service,
                          GpuRecovery::Budget budget,
                          base::TimeTicks now,
                          const std::string& reason);

  void PollRecovery(GpuRecovery::Service service,
                    GpuRecovery::Budget budget,
                    base::TimeTicks now);

  void Retire();

 private:
  void ApplyMode(OsrGpuMode next, const std::string& reason);
  void SyncSharedTexture(bool enabled);

  const std::string render_node_;
  const CopierFactory copier_factory_;
  const ModeCallback on_mode_changed_;
  const SharedTextureCallback set_shared_texture_;

  OsrFramePool pool_;
  GpuRecovery recovery_;
  GpuRecovery::Service last_service_;
  OsrGpuMode mode_;
  std::string initial_reason_;
  bool shared_texture_requested_ = false;
  bool cpu_progress_ = false;
  bool initial_mode_emitted_ = false;
  bool retired_ = false;
};

}  // namespace alloy::gpu

#endif  // BRAVE_ALLOY_GPU_OSR_FRAME_STATE_H_
