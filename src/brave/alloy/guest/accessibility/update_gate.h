// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_UPDATE_GATE_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_UPDATE_GATE_H_

#include <cstdint>
#include <utility>

namespace alloy::guest::accessibility {
// Decides when an update leaves the guest. One is on its way at a time: whatever
// changes until the app's side has it goes out together in the next one. So a large
// tree is not written more often than it can be read. While paused none leaves.
class UpdateGate {
 public:
  // Something changed. True if it is to leave now.
  bool Changed() {
    owed_ = true;
    return Open();
  }
  // The app's side needs everything from the start, for example for a new document. That
  // does not wait for an update of before. True if it is to leave now.
  bool StartOver() {
    on_its_way_ = 0;
    owed_ = true;
    return Open();
  }
  void Sent(uint64_t sequence) {
    on_its_way_ = sequence;
    owed_ = false;
  }
  // The app's side has |sequence|, or it has lost track and waits for nothing: zero. An
  // update of before StartOver() is no news. True if what changed since is to leave now.
  bool Taken(uint64_t sequence) {
    if (sequence && sequence != on_its_way_) return false;
    on_its_way_ = 0;
    return owed_ && Open();
  }
  void Pause() { paused_ = true; }
  void Resume() { paused_ = false; }
  bool paused() const { return paused_; }

 private:
  bool Open() const { return !paused_ && !on_its_way_; }
  uint64_t on_its_way_ = 0;
  bool owed_ = false, paused_ = false;
};
}  // namespace alloy::guest::accessibility
#endif
