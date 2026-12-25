// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIMELINE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIMELINE_H_
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>
namespace alloy::reference {
// Native fixed-refresh feedback owns the earliest next scanout opportunity.
// CPU submission time is not presentation time. Unknown/variable feedback keeps
// due-only eligibility; output changes never inherit another output's phase.
class PresentationClock {
 public:
  void Observe(uint64_t app_us, uint32_t refresh_ns, uint64_t sequence,
               uint32_t output, uint64_t uncertainty_us, bool vsync) {
    if (!refresh_ns || !vsync || !output) { Reset(); return; }
    if (valid_ && output == output_ && refresh_ns == period_ && sequence > sequence_ && app_us >= last_us_) {
      const uint64_t steps = sequence - sequence_;
      const __int128 error = static_cast<__int128>(app_us - last_us_) * 1000 -
          static_cast<__int128>(steps) * period_;
      const auto variation = static_cast<uint64_t>(error < 0 ? -error : error);
      variation_ns_ = std::max(variation_ns_, (variation + steps - 1) / steps);
    } else {
      variation_ns_ = 0;
      latched_us_ = 0;
    }
    valid_ = true; last_us_ = app_us; period_ = refresh_ns;
    sequence_ = sequence; output_ = output; uncertainty_ns_ = uncertainty_us * 1000;
  }
  uint64_t Target(uint64_t now_us) const {
    if (!valid_) return now_us;
    const __int128 now = static_cast<__int128>(now_us) * 1000;
    const __int128 anchor = static_cast<__int128>(last_us_) * 1000;
    __int128 cycle = CycleAfter(now_us);
    // Frame callbacks are emitted after the compositor has latched/rendered
    // that cycle (niri::redraw -> backend.render -> send_frame_callbacks).
    // A new commit cannot join that already-rendered scanout. Use the callback's
    // timestamp, not its possibly delayed delivery, to locate the next cycle.
    const __int128 first_unlatched = latched_us_ ? CycleAfter(latched_us_) + 1 : 1;
    // The last nominal boundary may still be ahead of us within its phase
    // uncertainty. Until it is ruled out, select only already-due pictures.
    const __int128 previous = cycle - 1;
    if (previous >= first_unlatched && now <= anchor + previous * period_ + Uncertainty(previous))
      return now_us;
    cycle = std::max(cycle, first_unlatched);
    const __int128 earliest = anchor + cycle * period_ - Uncertainty(cycle);
    return earliest > now ? static_cast<uint64_t>(earliest / 1000) : now_us;
  }
  void Latched(uint64_t callback_app_us) { if (valid_) latched_us_ = std::max(latched_us_, callback_app_us); }
  void Reset() { valid_ = false; latched_us_ = 0; }
 private:
  __int128 CycleAfter(uint64_t time_us) const {
    const __int128 elapsed = (static_cast<__int128>(time_us) - last_us_) * 1000;
    return 1 + (elapsed >= 0 ? elapsed / period_ : -((-elapsed + period_ - 1) / period_));
  }
  __int128 Uncertainty(__int128 cycle) const {
    return std::max<__int128>(1, cycle) * variation_ns_ + uncertainty_ns_;
  }
  bool valid_ = false;
  uint64_t last_us_ = 0, sequence_ = 0, uncertainty_ns_ = 0, variation_ns_ = 0;
  uint32_t period_ = 0, output_ = 0;
  uint64_t latched_us_ = 0;
};
// Pictures use the session clock with no added holdback.
inline uint64_t PresentationReference(uint64_t app_us, int64_t offset_us, uint64_t delay_us) {
  const __int128 reference = static_cast<__int128>(app_us) + offset_us - delay_us;
  if (reference <= 0) return 0;
  if (reference > std::numeric_limits<uint64_t>::max()) return std::numeric_limits<uint64_t>::max();
  return static_cast<uint64_t>(reference);
}
inline int64_t PictureDeadlineWait(uint64_t reference_us, uint64_t app_us, int64_t offset_us,
                                   uint64_t margin_us) {
  const __int128 wait = static_cast<__int128>(reference_us) + margin_us - app_us - offset_us;
  if (wait < std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
  if (wait > std::numeric_limits<int64_t>::max()) return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(wait);
}
// A stopped native position with queued bytes is prebuffering, not a playing
// FIFO. Start those existing samples explicitly; never resize or flush it.
inline bool AudioNeedsStart(bool playing, int64_t read_index, int64_t write_index) {
  return !playing && write_index > read_index;
}

// A trigger acknowledges one stop. Cached timing can still report that stop
// after the trigger succeeds. Rearm on playback or an indexed newer underflow
// that the timing sample has caught up to, even if no playing sample was seen.
class LiveAudioRecovery {
 public:
  void ObservePlaying(bool playing) {
    if (playing) triggered_stop_.reset();
  }

  bool ShouldTrigger(bool playing, int64_t read_index, int64_t write_index,
                     std::optional<int64_t> underflow_index) {
    ObservePlaying(playing);
    if (!AudioNeedsStart(playing, read_index, write_index)) return false;
    if (triggered_stop_ && (!underflow_index || *underflow_index <= *triggered_stop_ ||
                            read_index < *underflow_index)) return false;
    triggered_stop_ = read_index;
    return true;
  }

 private:
  std::optional<int64_t> triggered_stop_;
};

// Pulse reports an underflow byte index, not a source generation. This owner
// appends relative to the stream's zero-based write index. Match notifications
// to bytes submitted during the current live lifetime, not cached timing.
class LiveAudioUnderflow {
 public:
  struct Event { int64_t index; uint64_t app_us; };

  void Submitted(size_t bytes, bool live) {
    written_ += static_cast<int64_t>(bytes);
    if (!live) Reset();
  }
  void Reset() { cutoff_ = written_; pending_.reset(); last_.reset(); }
  template <typename Clock>
  bool Notify(int64_t index, const Clock& clock) {
    if (index <= cutoff_ || index > written_) return false;
    cutoff_ = index;
    last_ = pending_ = Event{index, clock()};
    ++episodes_;
    return true;
  }
  uint64_t episodes() const { return episodes_; }
  std::optional<Event> last() const { return last_; }
  bool pending() const { return pending_.has_value(); }
  std::optional<Event> ConfirmStopped(bool playing, int64_t read_index) {
    if (!pending_) return std::nullopt;
    // An old callback must not authorize trimming a stream whose cursor has
    // since advanced. Positions before the stop have not observed it yet.
    if (read_index > pending_->index) pending_.reset();
    return pending_ && !playing && read_index == pending_->index ? pending_ : std::nullopt;
  }
  bool Complete(int64_t index) {
    if (!pending_ || pending_->index != index) return false;
    pending_.reset();
    return true;
  }
 private:
  int64_t written_ = 0, cutoff_ = 0;
  std::optional<Event> pending_, last_;
  uint64_t episodes_ = 0;
};

inline bool ShouldResetLiveUnderflow(bool live, bool source_lifetime_changed) {
  // Missing source samples don't change Pulse's byte-index lifetime.
  return live && source_lifetime_changed;
}

inline uint64_t AudioFrameReference(uint64_t reference_us, size_t frame) {
  return reference_us + uint64_t(frame) * 1000000 / 48000;
}

struct LiveAudioBoundary {
  uint64_t sample, reference_us;

  bool Continues(uint64_t first, uint64_t reference, uint64_t gap_us) const {
    return first == sample && !gap_us &&
        std::max(reference, reference_us) - std::min(reference, reference_us) <= 1;
  }
};

inline uint64_t RecordingSamplePosition(uint64_t reference_us, uint64_t origin_us, uint32_t rate) {
  if (reference_us <= origin_us) return 0;
  const __int128 frames = static_cast<__int128>(reference_us - origin_us) * rate / 1000000;
  return frames > std::numeric_limits<uint64_t>::max() ? std::numeric_limits<uint64_t>::max()
                                                      : static_cast<uint64_t>(frames);
}

// Where the recorder writes a packet, given its write cursor. References are
// whole microseconds, so a contiguous packet can arrive less than one sample
// early. A full sample early is still an overlap; later packets are unaffected.
inline uint64_t RecordingTarget(uint64_t reference_us, uint64_t origin_us, uint32_t rate,
                                uint64_t cursor) {
  const uint64_t elapsed_us = reference_us > origin_us ? reference_us - origin_us : 0;
  const __int128 early = static_cast<__int128>(cursor) * 1000000 -
                         static_cast<__int128>(elapsed_us) * rate;
  if (early > 0 && early < 1000000) return cursor;
  return RecordingSamplePosition(reference_us, origin_us, rate);
}

class LiveAudioRun {
 public:
  explicit LiveAudioRun(uint64_t generation) : generation_(generation) {}
  bool Include(uint64_t generation, uint64_t first, uint64_t reference_us, size_t count, uint64_t gap_us) {
    // Allow integer microsecond rounding, not a source-timeline gap.
    if (generation != generation_ || !count || (frames_ && !next_.Continues(first, reference_us, gap_us)))
      return false;
    next_ = {first + count, AudioFrameReference(reference_us, count)};
    frames_ += count;
    return true;
  }
  size_t frames() const { return frames_; }
 private:
  uint64_t generation_;
  LiveAudioBoundary next_{};
  size_t frames_ = 0;
};

// Fade a held last submitted stereo value into the new PCM, not omitted PCM.
// The existing frame count is unchanged and the fade may span packet edges.
class LiveAudioSplice {
 public:
  static constexpr size_t kFrames = 240;
  void Begin(const std::array<float, 2>& from) { from_ = from; frame_ = 0; }
  void Reset() { frame_ = kFrames; }
  void Apply(float* stereo, size_t frames) {
    for (size_t i = 0; i < frames && frame_ < kFrames - 1; ++i, ++frame_) {
      const float mix = static_cast<float>(frame_) / (kFrames - 1);
      for (size_t channel = 0; channel < from_.size(); ++channel) {
        float& sample = stereo[2 * i + channel];
        sample = frame_ ? from_[channel] * (1.0f - mix) + sample * mix : from_[channel];
      }
    }
  }
 private:
  std::array<float, 2> from_{};
  size_t frame_ = kFrames;
};

// Recorder timestamps are monotonic app admissions, not capture predictions
// or encoder completion. A hidden or discarded picture still has an admission.
class PictureAdmissionTimeline {
 public:
  template <typename Picture>
  bool Accept(const Picture& picture, uint64_t* pts_us) {
    const auto admission_us = picture.ready_app_us;
    if (ready_ && admission_us <= last_) return false;
    if (!ready_) { origin_ = admission_us; ready_ = true; }
    last_ = admission_us;
    *pts_us = admission_us - origin_;
    return true;
  }
  uint64_t origin_us() const { return origin_; }
 private:
  bool ready_ = false;
  uint64_t origin_ = 0, last_ = 0;
};
// Reference-to-presented-pixels observations, never fixture content timestamps.
// A rolling median follows the typical pipeline without holding pictures for
// an outlier. This is app scheduling state, not a stream/lease buffer limit.
class PictureLatency {
 public:
  void Observe(uint64_t reference_us, uint64_t ready_app_us, uint64_t app_us, int64_t offset_us) {
    ++observations_;
    // An already-overdue arrival measures historical backlog, not the cost of
    // presenting a picture available for its deadline.
    if (PresentationReference(ready_app_us, offset_us, 0) > reference_us) {
      ++late_arrivals_;
      return;
    }
    const uint64_t session_us = PresentationReference(app_us, offset_us, 0);
    AddSample(session_us > reference_us ? session_us - reference_us : 0);
  }
  void ObserveAdmission(uint64_t ready_app_us, uint64_t presented_app_us) {
    ++observations_;
    AddSample(presented_app_us - ready_app_us);
  }
  uint64_t delay_us() const { return delay_us_; }
  uint64_t observations() const { return observations_; }
  uint64_t late_arrivals() const { return late_arrivals_; }
 private:
  void AddSample(uint64_t elapsed_us) {
    samples_.push_back(elapsed_us);
    if (samples_.size() > 120) samples_.pop_front();
    std::vector<uint64_t> sorted(samples_.begin(), samples_.end());
    auto middle = sorted.begin() + sorted.size() / 2;
    std::nth_element(sorted.begin(), middle, sorted.end());
    delay_us_ = *middle;
  }
  std::deque<uint64_t> samples_;
  uint64_t delay_us_ = 0, observations_ = 0, late_arrivals_ = 0;
};
template <typename Picture>
void SelectLatestAdmission(std::deque<Picture>& queue, Picture& current) {
  if (queue.empty()) return;
  current = std::move(queue.back());
  queue.clear();
}
template <typename Picture>
void SelectPicture(std::deque<Picture>& queue, Picture& current, uint64_t target) {
  // Source timestamps are presentation boundaries, not interpolation points.
  // Missing pictures extend the current picture; they cannot move a future
  // picture (and its visible event) earlier on either consumer's timeline.
  while (!queue.empty() && queue.front()->GetReferenceTimeUs() <= target) {
    current = queue.front(); queue.pop_front();
  }
}
struct WindowClockSample {
  int64_t offset = 0;
  uint64_t uncertainty = 0, generation = 0;
};
struct WindowFrameSelection {
  uint64_t target_reference = 0, next_due_app = 0, reference_app = 0, clock_generation = 0;
};
template <typename Picture, typename ReadClock, typename Now>
std::optional<WindowFrameSelection> SelectWindowFrame(
    std::mutex& mutex, std::deque<Picture>& queue, Picture& front,
    uint64_t target_app, const ReadClock& read_clock, const Now& now) {
  WindowFrameSelection result;
  WindowClockSample clock;
  {
    std::lock_guard lock(mutex);
    clock = read_clock();
    if (!clock.generation) return std::nullopt;
    result.target_reference = PresentationReference(target_app, clock.offset, clock.uncertainty);
    SelectPicture(queue, front, result.target_reference);
    if (!queue.empty()) {
      const auto at = now();
      const auto wait = PictureDeadlineWait(queue.front()->GetReferenceTimeUs(), at, clock.offset, 0);
      result.next_due_app = at + std::max<int64_t>(0, wait);
    }
  }
  if (!front) return std::nullopt;
  // A clock exchange after selection cannot change the chosen frame's evidence.
  result.clock_generation = clock.generation;
  result.reference_app = std::max<int64_t>(0, PictureDeadlineWait(
      front->GetReferenceTimeUs(), 0, clock.offset, clock.uncertainty));
  return result;
}
}  // namespace alloy::reference
#endif
