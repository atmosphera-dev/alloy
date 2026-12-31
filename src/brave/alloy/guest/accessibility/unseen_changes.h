// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_UNSEEN_CHANGES_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_UNSEEN_CHANGES_H_

#include <map>
#include <string>

namespace alloy::guest::accessibility {
// What changed in the model since the app got its last update, from one update of the guest
// or from many. It only names trees and elements: what the app gets is their state in the
// model when it takes the update. So what was removed and came again is there, what came and
// was removed is not, and nothing old can take the place of something new.
class UnseenChanges {
 public:
  struct Element {
    bool had;      // The app has an element of this number, perhaps another one.
    bool content;  // False: only its bounds changed.
  };
  struct Tree {
    bool had;            // The app has a tree of this name.
    bool whole = false;  // It gets all of it, if it is still there.
    std::map<int, Element> elements;
  };
  // The tree is another one now, or gone. |had|: it was in the model before.
  void TreeReplaced(const std::string& id, bool had);
  // The tree was named, also if none of its elements is.
  void TreeChanged(const std::string& id);
  // An element of a tree that was named. |had|: it was in the model before.
  void ElementChanged(const std::string& tree, int element, bool had, bool content);
  const std::map<std::string, Tree>& trees() const { return trees_; }
  void Clear() { trees_.clear(); }

 private:
  std::map<std::string, Tree> trees_;
};
}  // namespace alloy::guest::accessibility
#endif
