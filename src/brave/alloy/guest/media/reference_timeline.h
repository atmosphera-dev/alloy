// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIMELINE_H_
#define BRAVE_ALLOY_GUEST_MEDIA_REFERENCE_TIMELINE_H_
#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <vector>
namespace alloy::reference {
// Pictures use the session clock directly, with no added holdback. Only audio
// accounts for the observed picture path and actual queued device latency.
inline uint64_t PresentationReference(uint64_t app_us, int64_t offset_us, uint64_t delay_us) {
  const __int128 reference = static_cast<__int128>(app_us) + offset_us - delay_us;
  if (reference <= 0) return 0;
  if (reference > std::numeric_limits<uint64_t>::max()) return std::numeric_limits<uint64_t>::max();
  return static_cast<uint64_t>(reference);
}
inline int64_t AudioWriteWait(uint64_t reference_us, uint64_t app_us, int64_t offset_us,
                             uint64_t delay_us, uint64_t device_queued_us) {
  const __int128 wait = static_cast<__int128>(reference_us) + delay_us -
                       app_us - offset_us - device_queued_us;
  if (wait < std::numeric_limits<int64_t>::min()) return std::numeric_limits<int64_t>::min();
  if (wait > std::numeric_limits<int64_t>::max()) return std::numeric_limits<int64_t>::max();
  return static_cast<int64_t>(wait);
}
// A stopped native position with queued bytes is prebuffering, not a playing
// FIFO. Start those existing samples explicitly; never resize or flush it.
inline bool AudioNeedsStart(bool playing, int64_t read_index, int64_t write_index) {
  return !playing && write_index > read_index;
}
inline uint64_t RecordingSamplePosition(uint64_t reference_us, uint64_t origin_us, uint32_t rate) {
  if (reference_us <= origin_us) return 0;
  const __int128 frames = static_cast<__int128>(reference_us - origin_us) * rate / 1000000;
  return frames > std::numeric_limits<uint64_t>::max() ? std::numeric_limits<uint64_t>::max()
                                                      : static_cast<uint64_t>(frames);
}
// Recorder video owns its incoming picture references. Audio's first packet
// cannot select the sampling phase, duplicate pictures or move their events.
class PictureTimeline {
 public:
  bool Accept(uint64_t reference_us, uint64_t* pts_us) {
    if (ready_ && reference_us < last_) return false;
    if (!ready_) { origin_ = reference_us; ready_ = true; }
    last_ = reference_us;
    *pts_us = reference_us - origin_;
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
    // presenting a picture available for its deadline. Feeding that backlog
    // into audio can introduce a FIFO delay which cannot later be retracted.
    if (PresentationReference(ready_app_us, offset_us, 0) > reference_us) {
      ++late_arrivals_;
      return;
    }
    const uint64_t session_us = PresentationReference(app_us, offset_us, 0);
    samples_.push_back(session_us > reference_us ? session_us - reference_us : 0);
    if (samples_.size() > 120) samples_.pop_front();
    std::vector<uint64_t> sorted(samples_.begin(), samples_.end());
    auto middle = sorted.begin() + sorted.size() / 2;
    std::nth_element(sorted.begin(), middle, sorted.end());
    delay_us_ = *middle;
  }
  uint64_t delay_us() const { return delay_us_; }
  uint64_t observations() const { return observations_; }
  uint64_t late_arrivals() const { return late_arrivals_; }
 private:
  std::deque<uint64_t> samples_;
  uint64_t delay_us_ = 0, observations_ = 0, late_arrivals_ = 0;
};
template <typename Picture>
void SelectPicture(std::deque<Picture>& queue, Picture& current, uint64_t target) {
  // Source timestamps are presentation boundaries, not interpolation points.
  // Missing pictures extend the current picture; they cannot move a future
  // picture (and its visible event) earlier on either consumer's timeline.
  while (!queue.empty() && queue.front()->GetReferenceTimeUs() <= target) {
    current = queue.front(); queue.pop_front();
  }
}
}  // namespace alloy::reference
#endif
