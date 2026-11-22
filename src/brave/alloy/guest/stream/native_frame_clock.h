// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_NATIVE_FRAME_CLOCK_H_
#define BRAVE_ALLOY_GUEST_STREAM_NATIVE_FRAME_CLOCK_H_
#include <functional>
#include <optional>
#include "base/time/time.h"
#include "brave/alloy/guest/stream/presentation_timing.h"
namespace alloy::guest::stream {
struct NativeFramePhase { base::TimeTicks timebase; base::TimeDelta interval; };
// UI-sequence coordinator. OSR injects its own phase-application callback;
// this component never reaches into its owner or the owner's compositor.
class NativeFrameClock {
 public:
  using Apply = std::function<void(std::optional<NativeFramePhase>)>;
  using Map = std::function<std::optional<uint64_t>(base::TimeTicks)>;
  using Report = std::function<void(uint64_t, bool, uint64_t, uint64_t, uint64_t)>;
  NativeFrameClock(unsigned fps, unsigned slots, Map map, Report report)
      : model_(fps, slots), map_(std::move(map)), report_(std::move(report)) {}
  void Attach(Apply apply) { apply_ = std::move(apply); }
  bool attached() const { return bool(apply_); }
  void Detach() { apply_ = {}; model_.Reset(); applied_ = false; native_begin_ = {}; }
   bool Update(const PresentationTiming& sample) {
     const auto now = map_(base::TimeTicks::Now());
     if (!now) { ResetPhase(); return false; }
     if (!model_.Update(sample, *now)) return false;
    epoch_ = sample.epoch;
    ApplyPhase(); return true;
  }
  void BeginFrame(base::TimeTicks begin, base::TimeDelta interval, bool coalesced) {
    const auto mapped = map_(begin), now = map_(base::TimeTicks::Now());
     if (!mapped || !now || interval.is_negative() || interval.is_zero()) {
       ResetPhase(); return;
     }
    native_begin_ = begin; session_begin_ = *mapped;
    model_.BeginFrame(*mapped, interval.InMicroseconds(), coalesced);
    report_(epoch_, applied_, *mapped, interval.InMicroseconds(),
        model_.phase() ? model_.phase()->budget_us : 0);
  }
  private:
   void ResetPhase() {
     model_.Reset(); native_begin_ = {}; session_begin_ = 0; ApplyPhase();
   }
  void ApplyPhase() {
    if (!apply_) return;
    const auto phase = model_.phase();
    if (!phase || native_begin_.is_null()) {
      if (applied_) { apply_(std::nullopt); applied_ = false; }
      return;
    }
    const __int128 delta = static_cast<__int128>(phase->timebase) - session_begin_;
    if (delta < std::numeric_limits<int64_t>::min() || delta > std::numeric_limits<int64_t>::max()) return;
    apply_(NativeFramePhase{native_begin_ + base::Microseconds(static_cast<int64_t>(delta)),
                           base::Microseconds(phase->interval_us)});
    applied_ = true;
  }
  PresentationTimingModel model_;
  const Map map_;
  const Report report_;
  Apply apply_;
  base::TimeTicks native_begin_;
   uint64_t session_begin_ = 0, epoch_ = 0;
  bool applied_ = false;
};
}  // namespace alloy::guest::stream
#endif
