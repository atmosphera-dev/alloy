// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/element.h"

#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"
#include "ui/accessibility/ax_tree.h"
#include "ui/accessibility/ax_tree_id.h"
#include "ui/accessibility/ax_tree_update.h"

namespace alloy::guest::accessibility {
namespace {
using Bool = ax::mojom::BoolAttribute;
using Float = ax::mojom::FloatAttribute;
using Int = ax::mojom::IntAttribute;
using IntList = ax::mojom::IntListAttribute;
using String = ax::mojom::StringAttribute;
using StringList = ax::mojom::StringListAttribute;

// One element of a page and all that is said about it.
struct Subject {
  ui::AXNodeData data;
  uint64_t generation = 5;
  std::optional<gfx::RectF> bounds = gfx::RectF(1, 2, 3, 4);

  Subject() {
    data.id = 2;
    data.role = ax::mojom::Role::kButton;
    data.child_ids = {3, 4};
    data.AddState(ax::mojom::State::kFocusable);
    data.AddAction(ax::mojom::Action::kFocus);
    data.AddStringAttribute(String::kName, "name");
    data.AddStringAttribute(String::kUrl, "url");
    data.AddIntAttribute(Int::kColor, 1);
    data.AddFloatAttribute(Float::kFontSize, 1);
    data.AddBoolAttribute(Bool::kBusy, false);
    data.AddIntListAttribute(IntList::kLabelledbyIds, {1, 2});
    data.AddStringListAttribute(StringList::kCustomActionDescriptions, {"a", "bc"});
  }
  template <typename Use>
  auto With(Use use) const {
    ui::AXTreeUpdate update;
    ui::AXNodeData root;
    root.id = 1; root.role = ax::mojom::Role::kRootWebArea; root.child_ids = {data.id};
    update.root_id = 1;
    update.nodes = {root, data};
    for (int child : data.child_ids) {
      ui::AXNodeData leaf;
      leaf.id = child; leaf.role = ax::mojom::Role::kStaticText;
      update.nodes.push_back(leaf);
    }
    const ui::AXTree tree(update);
    return use(*tree.GetFromId(data.id));
  }
  base::DictValue Written() const {
    return With([this](const ui::AXNode& node) { return WriteElement(node, generation, bounds); });
  }
  Print Printed() const {
    return With([this](const ui::AXNode& node) { return Printer().Take(node, generation, bounds); });
  }
};
// The names of the fields that differ. Those of the attributes have a dot before them.
std::set<std::string> Differences(const base::DictValue& one, const base::DictValue& other, const std::string& before = "") {
  std::set<std::string> names;
  for (const auto* from : {&one, &other})
    for (const auto [name, value] : *from) {
      const auto *left = one.Find(name), *right = other.Find(name);
      if (left && right && *left == *right) continue;
      if (before.empty() && name == "attributes") names.merge(Differences(left->GetDict(), right->GetDict(), "."));
      else names.insert(before + name);
    }
  return names;
}

TEST(GuestAccessibilityElement, EveryFieldThatIsSentIsCompared) {
  struct Change { std::function<void(Subject&)> make; std::set<std::string> fields; };
  const std::vector<Change> changes = {
      {[](Subject& it) { it.data.id = 7; }, {"id"}},
      {[](Subject& it) { it.generation = 6; }, {"generation"}},
      {[](Subject& it) { it.data.role = ax::mojom::Role::kLink; }, {"role"}},
      {[](Subject& it) { it.data.AddStringAttribute(String::kName, "other"); }, {"name", ".name"}},
      {[](Subject& it) { it.data.AddStringAttribute(String::kValue, "other"); }, {"value", ".value"}},
      {[](Subject& it) { it.data.AddStringAttribute(String::kDescription, "other"); }, {"description", ".description"}},
      {[](Subject& it) { it.data.AddChildTreeId(ui::AXTreeID::CreateNewAXTreeID()); }, {"child_tree", ".childTreeId"}},
      {[](Subject& it) { it.data.AddState(ax::mojom::State::kIgnored); }, {"ignored", "states"}},
      {[](Subject& it) { it.data.AddState(ax::mojom::State::kExpanded); }, {"states"}},
      {[](Subject& it) { it.data.AddAction(ax::mojom::Action::kDoDefault); }, {"actions"}},
      {[](Subject& it) { it.data.child_ids = {4, 3}; }, {"children"}},
      {[](Subject& it) { it.bounds = gfx::RectF(); it.data.AddBoolAttribute(Bool::kBusy, true); }, {"bounds", ".busy"}},
      {[](Subject& it) { it.bounds.reset(); }, {"bounds", "bounds_available"}},
      {[](Subject& it) { it.data.AddStringAttribute(String::kUrl, "other"); }, {".url"}},
      {[](Subject& it) { it.data.RemoveStringAttribute(String::kUrl); }, {".url"}},
      {[](Subject& it) { it.data.AddIntAttribute(Int::kColor, 2); }, {".color"}},
      {[](Subject& it) { it.data.AddFloatAttribute(Float::kFontSize, 1.5f); }, {".fontSize"}},
      {[](Subject& it) { it.data.AddBoolAttribute(Bool::kBusy, true); }, {".busy"}},
      {[](Subject& it) { it.data.AddIntListAttribute(IntList::kLabelledbyIds, {1, 3}); }, {".labelledbyIds"}},
      {[](Subject& it) { it.data.AddStringListAttribute(StringList::kCustomActionDescriptions, {"ab", "c"}); },
       {".customActionDescriptions"}},
  };
  const auto written = Subject().Written();
  const auto print = Subject().Printed();
  EXPECT_EQ(print, Subject().Printed());
  std::set<std::string> covered;
  for (size_t i = 0; i < changes.size(); ++i) {
    SCOPED_TRACE(testing::Message() << "change " << i);
    Subject changed;
    changes[i].make(changed);
    EXPECT_EQ(changes[i].fields, Differences(written, changed.Written()));
    EXPECT_NE(print.content, changed.Printed().content);
    covered.insert(changes[i].fields.begin(), changes[i].fields.end());
  }
  // A new field needs a line above. So it cannot be sent without being compared.
  for (const auto [name, value] : written)
    if (name != "attributes") EXPECT_TRUE(covered.contains(name)) << name;
}
TEST(GuestAccessibilityElement, WhereItIsCountsApart) {
  const auto print = Subject().Printed();
  for (const auto& bounds : {gfx::RectF(9, 2, 3, 4), gfx::RectF(1, 9, 3, 4), gfx::RectF(1, 2, 9, 4), gfx::RectF(1, 2, 3, 9)}) {
    Subject moved;
    moved.bounds = bounds;
    EXPECT_EQ(print.content, moved.Printed().content);
    EXPECT_NE(print.bounds, moved.Printed().bounds);
    EXPECT_EQ((std::set<std::string>{"bounds"}), Differences(Subject().Written(), moved.Written()));
  }
}
}  // namespace
}  // namespace alloy::guest::accessibility
