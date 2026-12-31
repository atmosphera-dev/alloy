// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_MODEL_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_MODEL_H_
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "base/functional/function_ref.h"
#include "base/values.h"
#include "brave/alloy/guest/accessibility/unseen_changes.h"
namespace alloy::guest::accessibility {
// Portable app-side validation. A gap invalidates action admission until a new
// complete snapshot arrives. Apply is transactional, including relationships: what cannot
// be applied as a whole leaves nothing behind, so a snapshot has to follow.
// A tree of a delta is whole, or partial: then it has the elements that changed.
class Model {
 public:
  enum class Result { kApplied, kOld, kResync };
  Result Apply(const base::DictValue& update);
  // The same without a copy: takes the trees out of |update|. Adds what a delta changes to
  // |unseen|, which is of no use if it cannot be applied.
  Result Adopt(base::DictValue& update, UnseenChanges* unseen = nullptr);
  // |context| with every tree, or with the named ones only.
  base::DictValue Snapshot(const base::DictValue& context) const;
  base::DictValue Delta(const base::DictValue& context, const std::vector<std::string>& ids) const;
  // |context| with what |unseen| names, as it is now. The trees are partial where they can be.
  base::DictValue Difference(const base::DictValue& context, const UnseenChanges& unseen) const;
  void Clear();
  bool ready() const { return ready_; }
  uint64_t sequence() const { return sequence_; }
 private:
  struct Element {
    base::DictValue value;
    std::vector<int> children;  // As in |value|. The way through a large tree is short with it.
    uint64_t walk = 0;          // The last one that came here, see IsComplete().
  };
  struct Tree {
    base::DictValue data;  // All but the elements.
    std::unordered_map<int, Element> elements;
    std::map<int, std::string> hosted;  // The trees of the frames in it, by element.
    uint64_t walks = 0;
  };
  // An element that was put into a tree. |had|: there was one of its number.
  struct Placed { int id; bool had, same_children; };
  Result Refuse();
  static bool Replace(base::DictValue tree, Tree* into);
  static bool Change(base::DictValue tree, Tree* into, UnseenChanges* unseen);
  static std::optional<Placed> Put(base::Value element, Tree* into);
  static bool IsComplete(Tree* tree);
  static base::DictValue Whole(const Tree& tree);
  static base::DictValue Partial(const Tree& tree, const std::map<int, UnseenChanges::Element>& elements);
  bool ready_ = false;
  uint64_t sequence_ = 0;
  std::map<std::string, Tree> trees_;
};
// Whether the way up from every one of |ids| ends. |parent| names the next one, or
// null at the end. It is asked once for each, however deep they are nested.
bool AllParentsEnd(const std::vector<std::string>& ids,
                   base::FunctionRef<const std::string*(const std::string&)> parent);

// Checked atomic multipart delivery; peer-supplied sizes never cause an eager
// allocation. The existing envelope bounds each part, not the whole forest.
class UpdateParts {
 public:
  enum class Result { kPending, kReady, kResync };
  Result Add(uint64_t sequence, uint64_t total, uint64_t offset,
             const std::string& part, std::string* complete);
  void Clear();
 private:
  std::string partial_;
  uint64_t sequence_ = 0, total_ = 0;
};
}  // namespace alloy::guest::accessibility
#endif
