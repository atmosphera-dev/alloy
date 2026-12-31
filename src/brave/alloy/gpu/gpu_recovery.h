// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GPU_GPU_RECOVERY_H_
#define BRAVE_ALLOY_GPU_GPU_RECOVERY_H_

#include <algorithm>

#include "base/time/time.h"

namespace alloy::gpu {

// UI-sequence policy for a selected render node. Chromium owns process launch
// and supplies the actual service IDs, crash modes and budget.
class GpuRecovery {
 public:
  enum class State { kGpu, kCpu, kTryingGpu, kCpuOnly };
  struct Service {
    int id = 0;
    int mode = 0;
    bool native_pictures = false;
  };
  struct Budget {
    int limit;
    base::TimeDelta forgiveness;
  };

  explicit GpuRecovery(bool admitted)
      : state_(admitted ? State::kGpu : State::kCpuOnly) {}

  State state() const { return state_; }
  bool wants_gpu() const {
    return state_ == State::kGpu || state_ == State::kTryingGpu;
  }

  void ProcessCrashed(Service failed, Budget budget, base::TimeTicks now) {
    if (state_ == State::kCpuOnly) return;
    failed_host_ = std::max(failed_host_, failed.id);
    RecordFailure(failed.mode, budget, now);
  }

  // Invalidated/replaced hosts can become unavailable before Chromium records
  // their exit. Do not get ahead of its crash accounting or retry that host.
  void ServiceLost(Service failed) {
    if (state_ == State::kCpuOnly) return;
    failed_host_ = std::max(failed_host_, failed.id);
    state_ = State::kCpu;
  }

  void PictureFailed(Service service, Budget budget, base::TimeTicks now) {
    if (!wants_gpu()) return;
    RecordFailure(service.mode, budget, now);
    // Start at Chromium's capturer reconnect delay, then back off until the
    // shared failure budget is exhausted. Do not delay on a process crash.
    // components/viz/host/client_frame_sink_video_capturer.cc:21 (d0c02bfad08e).
    if (state_ != State::kCpuOnly) {
      const int shift = std::clamp(recent_ - 1, 0, 30);
      retry_after_ = now + base::Milliseconds(100) * (int64_t{1} << shift);
    }
  }

  bool BeginRetry(Service service, base::TimeTicks now, bool cpu_progress) {
    if (state_ != State::kCpu || !cpu_progress || now < retry_after_ ||
        !service.native_pictures || service.id <= failed_host_) {
      return false;
    }
    state_ = State::kTryingGpu;
    return true;
  }

  // Until then a retry waits for time alone; whoever sleeps must wake for it.
  // Null when no retry waits.
  base::TimeTicks RetryTime() const {
    return state_ == State::kCpu ? retry_after_ : base::TimeTicks();
  }

  void GpuPicture() {
    if (state_ == State::kTryingGpu) state_ = State::kGpu;
  }

 private:
  void RecordFailure(int mode, Budget budget, base::TimeTicks now) {
    // Pinned gpu_process_host.cc:750-775,1460-1483,1524: reset on mode
    // change, forgive one per full interval since the previous failure,
    // and stop at (not after) the native crash limit.
    if (last_failure_.is_null() || mode != last_mode_) {
      recent_ = 0;
    } else if (budget.forgiveness.is_positive()) {
      const int64_t forgiven = (now - last_failure_) / budget.forgiveness;
      recent_ -= std::min<int64_t>(recent_, forgiven);
    }
    last_mode_ = mode;
    last_failure_ = now;
    state_ = ++recent_ >= budget.limit ? State::kCpuOnly : State::kCpu;
  }

  State state_;
  int failed_host_ = 0;
  int last_mode_ = 0;
  int recent_ = 0;
  base::TimeTicks last_failure_;
  base::TimeTicks retry_after_;
};

}  // namespace alloy::gpu

#endif  // BRAVE_ALLOY_GPU_GPU_RECOVERY_H_
