// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PULSE_WAIT_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_PULSE_WAIT_H_

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

namespace alloy::reference {

template <typename Clock = std::chrono::steady_clock>
class PulseWait {
 public:
  using Time = typename Clock::time_point;
  static constexpr auto kShutdownIdleLimit = std::chrono::seconds(1);

  class Progress {
   public:
    Time time() const { return time_; }
    void Advanced() { time_ = Clock::now(); }
    void ObserveReadIndex(int64_t index) {
      if (read_index_ && index > *read_index_) Advanced();
      if (!read_index_ || index > *read_index_) read_index_ = index;
    }

   private:
    Time time_ = Clock::now();
    std::optional<int64_t> read_index_;
  };

  void Signal() {
    std::lock_guard lock(mutex_);
    cv_.notify_all();
  }
  void BeginShutdown() {
    std::lock_guard lock(mutex_);
    if (!shutdown_) shutdown_ = Clock::now();
    cv_.notify_all();
  }

  // Called with the Pulse mainloop locked. Take the notification lock before
  // dropping the mainloop lock, so a Pulse callback cannot be missed.
  bool WaitForPulseProgress(Time last_progress, auto unlock_loop, auto lock_loop) {
    std::unique_lock lock(mutex_);
    std::optional<Time> deadline;
    if (shutdown_) {
      deadline = std::max(last_progress, *shutdown_) + kShutdownIdleLimit;
      if (Clock::now() >= *deadline) return false;
    }
    unlock_loop();
    if (deadline) cv_.wait_until(lock, *deadline);
    else cv_.wait(lock);
    lock.unlock();
    lock_loop();
    // Check native readiness and progress again before enforcing the deadline.
    return true;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::optional<Time> shutdown_;
};

}  // namespace alloy::reference
#endif
