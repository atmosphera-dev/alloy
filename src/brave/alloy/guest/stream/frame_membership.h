// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_FRAME_MEMBERSHIP_H_
#define BRAVE_ALLOY_GUEST_STREAM_FRAME_MEMBERSHIP_H_
#include <memory>
#include <mutex>
#include <set>
#include <utility>

class AlloyGuestFrame;

namespace alloy::guest::stream {
// App-side only. Numeric identities can repeat across sessions. Register
// against the stream's private, counted identity for the life of the frame.
class FrameMembership {
 public:
  class Registration {
   public:
    Registration(std::shared_ptr<FrameMembership> owner, const AlloyGuestFrame* frame)
        : owner_(std::move(owner)), frame_(frame) {
      if (owner_) {
        std::lock_guard lock(owner_->mutex_);
        owner_->frames_.insert(frame_);
      }
    }
    ~Registration() {
      if (owner_) {
        std::lock_guard lock(owner_->mutex_);
        owner_->frames_.erase(frame_);
      }
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
   private:
    const std::shared_ptr<FrameMembership> owner_;
    const AlloyGuestFrame* const frame_;
  };
  bool Contains(const AlloyGuestFrame* frame) const {
    std::lock_guard lock(mutex_);
    return frames_.contains(frame);
  }
 private:
  mutable std::mutex mutex_;
  std::set<const AlloyGuestFrame*> frames_;
};
}  // namespace alloy::guest::stream
#endif
