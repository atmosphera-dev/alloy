// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_PCM_RING_H_
#define BRAVE_ALLOY_GUEST_MEDIA_PCM_RING_H_
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "base/files/scoped_file.h"
#include "brave/alloy/guest/protocol/session.h"
namespace alloy::guest::media {
struct PcmInfo {
  Owner owner;
  uint64_t token = 0, generation = 0, sequence = 0, first_sample = 0;
  uint64_t dropped_frames = 0, time_us = 0;
  int64_t source_us = 0;
  uint64_t gap_us = 0;
  int rate = 0, channels = 0, layout = 0, frames = 0;
  size_t bytes = 0;
};
bool PcmBytes(int channels, int frames, size_t* bytes);
bool PackPcm(const PcmInfo& info, std::string* payload);
bool UnpackPcm(Owner owner, const std::string& payload, PcmInfo* info);
// One CEF capture producer and one native UI consumer. Fixed mappings are
// allocated before capture. Callback work is bounded by the app's slot count;
// it never locks, allocates, waits for a consumer, or overwrites a live lease.
class PcmRing {
 public:
  PcmRing();
  ~PcmRing();
  bool Configure(uint32_t slots, uint64_t budget, int rate, int layout,
                  int channels, int max_frames);
  bool Capture(Owner owner, const float* const* channels, int frames,
                uint64_t time_us, int64_t source_us, uint64_t gap_us,
                bool restart = false);
  void Gap(uint64_t frames);
  std::optional<PcmInfo> Take();
  // Run the producer between the first consumer observation and dequeue.
  // Only used by the deterministic interleaving test.
  std::optional<PcmInfo> TakeForTest(const std::function<void()>& observed);
  int Handle(uint64_t token) const;
  bool Release(Owner owner, uint64_t token);
  bool Ready() const;
  uint64_t dropped_frames() const { return dropped_.load(); }
  void Retire();
 private:
  std::optional<PcmInfo> Take(const std::function<void()>* observed);
  struct Slot;
  std::vector<std::unique_ptr<Slot>> slots_;
  // Single producer appends, single UI consumer removes. One extra entry
  // distinguishes empty from full; only a free slot can enter the queue.
  std::vector<Slot*> ready_;
  std::atomic<size_t> read_{0}, published_{0};
  std::atomic<bool> retired_{false};
  std::atomic<uint64_t> dropped_{0};
  int rate_ = 0, layout_ = 0, channels_ = 0, max_frames_ = 0;
  Owner owner_;
  uint64_t generation_ = 0, sequence_ = 0, cursor_ = 0;
};
}  // namespace alloy::guest::media
#endif
