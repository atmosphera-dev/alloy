// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/commit_barrier.h"

#include "base/check.h"

namespace alloy::site_records {

CommitBarrier::CommitBarrier() = default;
CommitBarrier::~CommitBarrier() {
  CHECK(!held_ && waiters_.empty() && urgent_waiters_.empty());
}

void CommitBarrier::Enter(Line& line) {
  std::unique_lock lock(mutex_);
  if (!held_) {
    held_ = true;
    Admit(admissions_);
    return;
  }
  Waiter self;
  self.joined_at = admissions_;
  line.push_back(&self);
  // unlock() admits this waiter and leaves |held_| set.
  self.admitted.wait(lock, [&] { return self.is_admitted; });
}

void CommitBarrier::Admit(uint64_t joined_at) {
  overtaken_ = admissions_ - joined_at;
  ++admissions_;
}

void CommitBarrier::unlock() {
  std::lock_guard lock(mutex_);
  CHECK(held_);
  ++completed_;
  Line& line = urgent_waiters_.empty() ? waiters_ : urgent_waiters_;
  if (line.empty()) {
    held_ = false;
    return;
  }
  Waiter* const next = line.front();
  line.pop_front();
  Admit(next->joined_at);
  next->is_admitted = true;
  // Under the mutex: the waiter lives on the stack of its thread, which can go
  // on only after this returns.
  next->admitted.notify_one();
}

size_t CommitBarrier::waiting() const {
  std::lock_guard lock(mutex_);
  return waiters_.size() + urgent_waiters_.size();
}

uint64_t CommitBarrier::overtaken() const {
  std::lock_guard lock(mutex_);
  return overtaken_;
}

}  // namespace alloy::site_records
