// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/unseen_changes.h"

namespace alloy::guest::accessibility {
// Only the first word on a tree or an element tells what the app has.
void UnseenChanges::TreeReplaced(const std::string& id, bool had) {
  auto& tree = trees_.try_emplace(id, Tree{had}).first->second;
  tree.whole = true;
  tree.elements.clear();
}
void UnseenChanges::TreeChanged(const std::string& id) { trees_.try_emplace(id, Tree{true}); }
void UnseenChanges::ElementChanged(const std::string& tree, int element, bool had, bool content) {
  auto& into = trees_.at(tree);
  if (into.whole) return;
  into.elements.try_emplace(element, Element{had, content}).first->second.content |= content;
}
}  // namespace alloy::guest::accessibility
