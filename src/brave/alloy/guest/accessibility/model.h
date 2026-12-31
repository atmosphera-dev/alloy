// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_MODEL_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_MODEL_H_
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "base/functional/function_ref.h"
#include "base/values.h"
namespace alloy::guest::accessibility {
// Portable app-side validation. A gap invalidates action admission until a new
// complete snapshot arrives. Apply is transactional, including relationships.
class Model {
 public:
  enum class Result { kApplied, kOld, kResync };
  Result Apply(const base::DictValue& update);
  // The same without a copy: takes the trees out of |update| if it is applied.
  Result Adopt(base::DictValue& update);
  // |context| with every tree, or with the named ones only.
  base::DictValue Snapshot(const base::DictValue& context) const;
  base::DictValue Delta(const base::DictValue& context, const std::vector<std::string>& ids) const;
  // The tree as it is now. An update that does not list it keeps the same object.
  std::shared_ptr<const base::DictValue> Find(const std::string& id) const;
  void Clear();
  bool ready() const { return ready_; }
  uint64_t sequence() const { return sequence_; }
 private:
  // Never changed once it is in the forest, so forests can share it.
  struct Tree {
    std::shared_ptr<const base::DictValue> value;
    std::vector<std::string> hosted;  // The trees of the frames in it.
  };
  bool ready_ = false;
  uint64_t sequence_ = 0;
  std::map<std::string, Tree> trees_;
};
bool ValidateTree(const base::DictValue& tree);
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
