// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_MEDIA_SESSION_CLOCK_H_
#define BRAVE_ALLOY_GUEST_MEDIA_SESSION_CLOCK_H_
#include <cstdint>
#include <optional>
#include "base/time/time.h"
namespace alloy::guest::media {
// One origin for native input, extension receipts, frame references and PCM.
class SessionClock {
 public:
  explicit SessionClock(base::TimeTicks origin = base::TimeTicks::Now());
  uint64_t Now() const;
  std::optional<uint64_t> Map(base::TimeTicks reference) const;
  std::optional<base::TimeTicks> ToTimeTicks(uint64_t session_us) const;
 private:
  const base::TimeTicks origin_;
};
struct ClockSample { int64_t offset_us; uint64_t uncertainty_us; uint64_t generation; };
std::optional<uint64_t> MapAppTime(const ClockSample& sample, uint64_t app_us);
// Offset maps the app's monotonic clock to the guest session: guest = app + offset.
// Only the tightest exchange is retained; incompatible intervals start a new epoch.
class ClockMapping {
 public:
  std::optional<ClockSample> Observe(uint64_t app_send, uint64_t guest_receive,
                                     uint64_t guest_send, uint64_t app_receive);
 private:
  std::optional<ClockSample> sample_;
};
uint64_t AppTimeUs();
}  // namespace alloy::guest::media
#endif
