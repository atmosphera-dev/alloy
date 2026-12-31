// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_ASKED_FRAMES_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_ASKED_FRAMES_H_

#include <functional>
#include <map>
#include <utility>
#include "ui/accessibility/ax_tree_id.h"

namespace alloy::guest::accessibility {
// Something that is asked for again and again. While one question is open, all others
// together become one more, which is due when the open one is closed. So nothing adds up.
class OpenQuestion {
 public:
  // True if it is to be asked now.
  bool Ask() {
    if (!std::exchange(open_, true)) return true;
    again_ = true;
    return false;
  }
  // True if it is to be asked once more.
  bool Close() {
    open_ = false;
    return std::exchange(again_, false);
  }

 private:
  bool open_ = false, again_ = false;
};
// The frames that were asked to describe themselves and have not answered yet. One that
// hangs does not keep the others from being asked.
class AskedFrames {
 public:
  // True if |frame| is to be asked now. False if it still has to answer.
  bool Ask(const ui::AXTreeID& frame) { return asked_[frame].Ask(); }
  // |frame| was asked anew, and will not answer any question before this one.
  void Restart(const ui::AXTreeID& frame) { asked_[frame] = {}; asked_[frame].Ask(); }
  // |frame| has answered. True if it was to be asked again since the question.
  bool Answered(const ui::AXTreeID& frame) {
    auto asked = asked_.extract(frame);
    return !asked.empty() && asked.mapped().Close();
  }
  void Prune(const std::function<bool(const ui::AXTreeID&)>& owns) {
    std::erase_if(asked_, [&owns](const auto& asked) { return !owns(asked.first); });
  }

 private:
  std::map<ui::AXTreeID, OpenQuestion> asked_;
};
}  // namespace alloy::guest::accessibility
#endif
