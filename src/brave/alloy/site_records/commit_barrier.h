// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_COMMIT_BARRIER_H_
#define BRAVE_ALLOY_SITE_RECORDS_COMMIT_BARRIER_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace alloy::site_records {

// Admits one thread at a time, first come, first served. Whoever leaves hands
// over to the next in line, so a thread that comes back at once cannot get in
// before those that already wait, as it can with std::mutex. Works with
// std::lock_guard and std::unique_lock. Not recursive.
class CommitBarrier {
 public:
  // The same barrier for a caller that goes to the front of the line, behind
  // the current holder and urgent callers that came earlier.
  class Urgent {
   public:
    explicit Urgent(CommitBarrier& barrier) : barrier_(barrier) {}
    Urgent(const Urgent&) = delete;
    Urgent& operator=(const Urgent&) = delete;
    void lock() { barrier_.Enter(barrier_.urgent_waiters_); }
    void unlock() { barrier_.unlock(); }

   private:
    CommitBarrier& barrier_;
  };

  CommitBarrier();
  ~CommitBarrier();
  CommitBarrier(const CommitBarrier&) = delete;
  CommitBarrier& operator=(const CommitBarrier&) = delete;

  void lock() { Enter(waiters_); }
  void unlock();
  Urgent& urgent() { return urgent_; }

  // How many holders have left. What a thread did behind the barrier, or saw
  // done there, belongs to one of them. Can be read without holding it.
  uint64_t completed() const { return completed_; }

  size_t waiting() const;
  // For the holder: how many others got in after it had joined the line.
  uint64_t overtaken() const;

 private:
  struct Waiter {
    std::condition_variable admitted;
    bool is_admitted = false;
    uint64_t joined_at = 0;
  };
  using Line = std::deque<Waiter*>;
  void Enter(Line& line);
  void Admit(uint64_t joined_at);

  // Guards the lines, never held while a holder works.
  mutable std::mutex mutex_;
  bool held_ = false;
  Line waiters_;
  Line urgent_waiters_;
  uint64_t admissions_ = 0;
  uint64_t overtaken_ = 0;
  std::atomic<uint64_t> completed_{0};
  Urgent urgent_{*this};
};

}  // namespace alloy::site_records

#endif  // BRAVE_ALLOY_SITE_RECORDS_COMMIT_BARRIER_H_
