// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_FRAME_POOL_H_
#define BRAVE_ALLOY_GUEST_STREAM_FRAME_POOL_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "base/files/scoped_file.h"
#include "brave/alloy/guest/stream/frame_info.h"

namespace alloy::guest::stream {
class FramePool {
 public:
  FramePool();
  ~FramePool();
  FramePool(const FramePool&) = delete;
  FramePool& operator=(const FramePool&) = delete;
  bool Configure(uint32_t slots, uint64_t byte_budget);
  void StartAfterGpu(FrameProgress progress) { progress_ = progress; capturing_ = true; }
  FrameProgress StopCapture();
  size_t held_slots() const { return slots_.size(); }  // After StopCapture only.
  uint64_t held_bytes() const;
  // Only the producer sequence writes slots. A leased slot is immutable until
  // the exact original owner/token releases it; generations never reuse tokens.
  std::optional<FrameInfo> Capture(Owner owner, uint64_t generation,
                                  uint64_t surface, int width, int height,
                                   const void* pixels, uint64_t time_us,
                                   std::optional<uint64_t> reference = {},
                                  int64_t source_time_us = 0,
                                  size_t gpu_slots = 0, uint64_t gpu_bytes = 0);
  int Handle(uint64_t token) const;
  bool Release(const Owner& owner, uint64_t token);
  void Drop(const Owner& owner, uint64_t token);
  void Retire();
 private:
  struct Slot;
  std::vector<std::unique_ptr<Slot>> slots_;
  uint32_t capacity_ = 0;
  uint64_t budget_ = 0;
  FrameProgress progress_;
  bool capturing_ = true;
  bool retired_ = false;
};
}  // namespace alloy::guest::stream
#endif
