// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_STREAM_CLICK_SEQUENCE_H_
#define BRAVE_ALLOY_GUEST_STREAM_CLICK_SEQUENCE_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <utility>

namespace alloy::guest::stream {

class ClickSequence {
 public:
  // Match Chromium MouseEvent's default double-click rectangle, interval and
  // triple-click cap. Each button-up uses its own down's count.
  int Button(uint64_t target, int button, int x, int y, uint64_t time, bool down) {
    if (!down) return std::exchange(pressed_[button], 1);
    const bool repeated = target == target_ && button == button_ &&
        time >= time_ && time - time_ <= 500000 &&
        std::abs(int64_t{x} - x_) <= 2 && std::abs(int64_t{y} - y_) <= 2;
    count_ = repeated ? std::min(count_ + 1, 3) : 1;
    target_ = target;
    button_ = button;
    x_ = x;
    y_ = y;
    time_ = time;
    return pressed_[button] = count_;
  }

 private:
  uint64_t target_ = 0, time_ = 0;
  int button_ = -1, x_ = 0, y_ = 0, count_ = 0;
  std::array<int, 3> pressed_ = {1, 1, 1};
};

}  // namespace alloy::guest::stream
#endif
