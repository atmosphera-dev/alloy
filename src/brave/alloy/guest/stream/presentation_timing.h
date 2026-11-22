// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_PRESENTATION_TIMING_H_
#define BRAVE_ALLOY_GUEST_STREAM_PRESENTATION_TIMING_H_
#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
namespace alloy::guest::stream {
// All times are on the immutable session clock. A clear sample has only epoch.
struct PresentationTiming {
  uint64_t epoch = 0, reference = 0, ready = 0, selected = 0, submitted = 0;
  uint64_t latched = 0, presented = 0, refresh_ns = 0, uncertainty = 0;
  bool clear() const { return !reference && !ready && !selected && !submitted &&
      !latched && !presented && !refresh_ns && !uncertainty; }
  bool Valid(uint64_t now) const {
    if (!epoch) return false;
    if (clear()) return true;
    return reference && ready && ready <= selected && selected <= submitted &&
        submitted <= presented && latched && latched <= presented &&
        reference <= presented && presented <= now && refresh_ns &&
        refresh_ns <= std::numeric_limits<uint32_t>::max() &&
        static_cast<__int128>(uncertainty) * 1000 < refresh_ns;
  }
};
struct FramePhase {
  uint64_t epoch = 0, timebase = 0, interval_us = 0, budget_us = 0, uncertainty_us = 0;
};
class PresentationTimingModel {
 public:
  PresentationTimingModel(unsigned fps, unsigned slots) : fps_(fps), slots_(slots) {}
  void BeginFrame(uint64_t begin, uint64_t interval_us, bool coalesced) {
    if (!begin || !interval_us || !slots_ || coalesced ||
        begin > std::numeric_limits<uint64_t>::max() - interval_us) return;
    if (!receipts_.empty() && begin <= receipts_.back().begin) return;
    receipts_.push_back({begin, begin + interval_us});
    while (receipts_.size() > slots_) receipts_.pop_front();
  }
  bool Update(const PresentationTiming& sample, uint64_t now) {
    if (!sample.Valid(now) || sample.epoch < epoch_ ||
        (sample.epoch == epoch_ && (cleared_ || (!sample.clear() && sample.presented <= last_presented_))))
      return false;
    if (sample.clear()) {
      Reset(); epoch_ = sample.epoch; cleared_ = true; return true;
    }
    if (sample.epoch > epoch_) {
      epoch_ = sample.epoch; refresh_ns_ = sample.refresh_ns;
      costs_.clear(); cost_us_ = 0; phase_.reset(); cleared_ = false;
    } else if (sample.refresh_ns != refresh_ns_) return false;
    last_presented_ = sample.presented;
    if (!fps_ || fps_ > 60) return false;
    // Match CEF's integer-microsecond frame_rate_threshold_us_. Ceil in
    // nanoseconds incorrectly selects two refreshes on an exact 60 Hz output.
    const uint64_t minimum_ns = (1000000ULL / fps_) * 1000;
    const uint64_t multiple = (minimum_ns + refresh_ns_ - 1) / refresh_ns_;
    const uint64_t interval_us = (multiple * refresh_ns_ + 999) / 1000;
    auto receipt = std::find_if(receipts_.begin(), receipts_.end(), [&](const auto& value) {
      // Both independently converted native timestamps have 1 us resolution.
      const __int128 error = static_cast<__int128>(value.reference) - sample.reference;
      return error >= -1 && error <= 1;
    });
    if (receipt == receipts_.end() || sample.ready < receipt->begin) return true;
    const __int128 cost = static_cast<__int128>(sample.ready - receipt->begin) + sample.submitted - sample.selected;
    costs_.push_back(static_cast<uint64_t>(cost));
    while (costs_.size() > slots_) costs_.pop_front();
    cost_us_ = *std::max_element(costs_.begin(), costs_.end());
    if (cost_us_ >= interval_us) { phase_.reset(); return true; }
    const uint64_t latch_to_scanout = sample.presented - sample.latched;
    // The native producer reference remains unchanged. Start early enough both
    // to complete the measured work and to make that reference due at scanout.
    const uint64_t reference_lead = interval_us > latch_to_scanout ? interval_us - latch_to_scanout : 0;
    const __int128 advance = static_cast<__int128>(std::max(cost_us_, reference_lead)) + sample.uncertainty;
    if (advance >= interval_us || advance >= sample.latched) { phase_.reset(); return true; }
    phase_ = FramePhase{epoch_, sample.latched - static_cast<uint64_t>(advance), interval_us, cost_us_, sample.uncertainty};
    return true;
  }
  void Reset() { receipts_.clear(); costs_.clear(); phase_.reset(); cost_us_ = 0; last_presented_ = 0; }
  std::optional<FramePhase> phase() const { return phase_; }
  size_t receipt_count() const { return receipts_.size(); }
 private:
  struct Receipt { uint64_t begin, reference; };
  const unsigned fps_, slots_;
  uint64_t epoch_ = 0, refresh_ns_ = 0, cost_us_ = 0, last_presented_ = 0;
  bool cleared_ = false;
  std::deque<Receipt> receipts_;
  std::deque<uint64_t> costs_;
  std::optional<FramePhase> phase_;
};
// One outstanding operation plus the newest unsent copied sample. No lease or
// callback is retained in this mailbox; the endpoint owns call cancellation.
template <class Sample> class TimingMailbox {
 public:
  std::optional<Sample> Put(Sample sample) {
    if (in_flight_) { latest_ = std::move(sample); return {}; }
    in_flight_ = true; return sample;
  }
  std::optional<Sample> Complete() {
    auto result = std::move(latest_); latest_.reset(); in_flight_ = result.has_value(); return result;
  }
  void Reset() { latest_.reset(); in_flight_ = false; }
 private:
  bool in_flight_ = false;
  std::optional<Sample> latest_;
};
}  // namespace alloy::guest::stream
#endif
