// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_EVENT_LOG_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_EVENT_LOG_H_

#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <pthread.h>
#include <string>
#include <thread>
#include <utility>

namespace alloy::reference {

// Many producers, one drain. A producer reserves a ring slot or drops without
// waiting. The drain releases the slot before doing any I/O. A preempted
// producer can delay delivery of later slots, but never those producers.
class ReferenceEventLog {
 public:
  using DropReceipt = std::function<std::string(size_t)>;

  ReferenceEventLog(FILE* sink, size_t capacity, DropReceipt receipt)
      : sink_(sink), capacity_(capacity), ring_(std::make_unique<Slot[]>(capacity)),
        receipt_(std::move(receipt)), worker_([this] { Drain(); }) {}

  ~ReferenceEventLog() { Close(); }

  void Post(std::string line) {
    auto slot = written_.load(std::memory_order_relaxed);
    do {
      const auto read = read_.load(std::memory_order_acquire);
      if (slot >= read && slot - read >= capacity_) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
      }
    } while (!written_.compare_exchange_weak(slot, slot + 1, std::memory_order_relaxed));
    auto& entry = ring_[slot % capacity_];
    entry.line = std::move(line);
    entry.ready.store(true, std::memory_order_release);
    Wake();
  }

  // The owner closes only after its producers have retired. The count and
  // optional final protocol frame are outside the droppable ring.
  bool Close(std::string final_frame = {}) {
    if (worker_.joinable()) {
      final_frame_ = std::move(final_frame);
      closing_.store(true, std::memory_order_release);
      Wake();
      worker_.join();
    }
    return !failed_;
  }

 private:
  struct Slot {
    std::atomic<bool> ready{false};
    std::string line;
  };

  void Wake() {
    wake_.fetch_add(1, std::memory_order_release);
    wake_.notify_one();
  }

  void Write(const std::string& line) {
    // The complete frame shares stdio's lock with opt-in Verify diagnostics.
    if (std::fwrite(line.data(), 1, line.size(), sink_) != line.size() || std::fflush(sink_))
      failed_ = true;
  }

  void Drain() {
    pthread_setname_np(pthread_self(), "alloy-event-log");
    size_t next = 0;
    for (;;) {
      const auto wake = wake_.load(std::memory_order_acquire);
      const bool closing = closing_.load(std::memory_order_acquire);
      auto& entry = ring_[next % capacity_];
      if (entry.ready.load(std::memory_order_acquire)) {
        auto line = std::move(entry.line);
        entry.ready.store(false, std::memory_order_relaxed);
        read_.store(++next, std::memory_order_release);
        Write(line);
      } else if (closing) {
        break;
      } else {
        wake_.wait(wake, std::memory_order_acquire);
      }
    }
    Write(receipt_(dropped_.load(std::memory_order_relaxed)));
    if (!final_frame_.empty()) Write(final_frame_);
  }

  FILE* const sink_;
  const size_t capacity_;
  std::unique_ptr<Slot[]> ring_;
  DropReceipt receipt_;
  std::atomic<size_t> read_{0}, written_{0}, dropped_{0}, wake_{0};
  std::atomic<bool> closing_{false};
  std::string final_frame_;
  bool failed_ = false;
  std::thread worker_;
};

}  // namespace alloy::reference
#endif
