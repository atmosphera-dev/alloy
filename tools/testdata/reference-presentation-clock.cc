// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/reference_timeline.h"
#include <cassert>
#include <iostream>
int main() {
  using alloy::reference::PresentationClock;
  PresentationClock clock;
  assert(clock.Target(1000000) == 1000000);
  clock.Observe(1000000, 16666667, 60, 1, 2, true);
  // Clock mapping uncertainty is deducted, never added to source eligibility.
  assert(clock.Target(1004000) == 1016664);
  assert(clock.Target(1016667) == 1033331);
  // A healthy missing presentation advances sequence, not the refresh period.
  clock.Observe(1050000, 16666667, 63, 1, 2, true);
  assert(clock.Target(1051000) <= 1066664);
  assert(clock.Target(1051000) > 1051000);
  // Changed phase/output must not project the old output's clock.
  clock.Observe(2000000, 10000000, 1, 2, 1, true);
  assert(clock.Target(2001000) <= 2009999);
  assert(clock.Target(2001000) > 2001000);
  clock.Observe(2010000, 0, 2, 2, 1, true);
  assert(clock.Target(2011000) == 2011000);
  clock.Observe(2020000, 10000000, 3, 2, 1, false);
  assert(clock.Target(2021000) == 2021000);
  // Delayed feedback cannot allow a source beyond the next refresh opportunity.
  clock.Observe(3000000, 10000000, 50, 3, 3, true);
  assert(clock.Target(3054000) <= 3059997);
  // Observed phase error contributes an explicit conservative margin.
  clock.Observe(3010010, 10000000, 51, 3, 3, true);
  assert(clock.Target(3015000) <= 3020000 - 3);
  // Eligibility belongs to the presentation opportunity. A ready picture may
  // be submitted before its reference, but the following picture stays queued.
  struct Picture {
    uint64_t time;
    uint64_t GetReferenceTimeUs() const { return time; }
  } current{3010000}, next{3019000}, future{3021000};
  std::deque<Picture*> queue{&next, &future};
  Picture* selected = &current;
  alloy::reference::SelectPicture(queue, selected, clock.Target(3015000));
  assert(selected == &next && queue.size() == 1 && queue.front() == &future);
  assert(selected->time > 3015000 && selected->time <= 3020010);
  clock.Reset();
  assert(clock.Target(3025000) == 3025000);
  clock.Observe(4000000, 10000000, 70, 1, 2, true);
  clock.Latched(4001000);
  assert(clock.Target(4004000) == 4019998);
  // Delayed callback delivery does not push eligibility another refresh ahead.
  assert(clock.Target(4011000) == 4019998);
  clock.Observe(4010000, 10000000, 71, 1, 2, true);
  assert(clock.Target(4011000) == 4019998);
  std::cout << "PRESENTATION_CLOCK_PASS\n";
}
