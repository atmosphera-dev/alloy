// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/session_clock.h"
#include <algorithm>
#include <limits>
namespace alloy::guest::media {
SessionClock::SessionClock(base::TimeTicks origin) : origin_(origin) {}
uint64_t SessionClock::Now() const { return Map(base::TimeTicks::Now()).value_or(0); }
std::optional<uint64_t> SessionClock::Map(base::TimeTicks reference) const {
  if (reference.is_null() || reference < origin_) return std::nullopt;
  return static_cast<uint64_t>((reference - origin_).InMicroseconds());
}
std::optional<base::TimeTicks> SessionClock::ToTimeTicks(uint64_t session_us) const {
  const __int128 value = static_cast<__int128>(origin_.since_origin().InMicroseconds()) +
                         session_us;
  if (value <= 0 || value >= std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return base::TimeTicks() + base::Microseconds(static_cast<int64_t>(value));
}
std::optional<uint64_t> MapAppTime(const ClockSample& sample, uint64_t app_us) {
  const __int128 value = static_cast<__int128>(app_us) + sample.offset_us;
  if (!sample.generation || !app_us || app_us > std::numeric_limits<int64_t>::max() ||
      value < 0 || value >= std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<uint64_t>(value);
}
uint64_t AppTimeUs() {
  return static_cast<uint64_t>(base::TimeTicks::Now().since_origin().InMicroseconds());
}
std::optional<ClockSample> ClockMapping::Observe(uint64_t a, uint64_t b,
                                               uint64_t c, uint64_t d) {
  constexpr uint64_t limit = std::numeric_limits<int64_t>::max();
  if (std::max({a, b, c, d}) > limit || d < a || c < b || c - b > d - a)
    return std::nullopt;
  // Halve before adding, without overflowing a+b or losing the half-bit.
  const int64_t guest_mid = static_cast<int64_t>(b + (c - b) / 2);
  const int64_t app_mid = static_cast<int64_t>(a + (d - a) / 2);
  ClockSample next{guest_mid - app_mid, ((d - a) - (c - b) + 1) / 2 + 1,
                   sample_ ? sample_->generation : 1};
  if (sample_) {
    // Compare in a wider integer type: offsets can straddle zero.
    const __int128 distance = static_cast<__int128>(next.offset_us) - sample_->offset_us;
    const __int128 radius = static_cast<__int128>(next.uncertainty_us) + sample_->uncertainty_us;
    if (distance > radius || distance < -radius) {
      if (next.generation == std::numeric_limits<uint64_t>::max()) return std::nullopt;
      ++next.generation;
    } else if (sample_->uncertainty_us < next.uncertainty_us) {
      return sample_;
    }
  }
  sample_ = next;
  return sample_;
}
}  // namespace alloy::guest::media
