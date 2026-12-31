// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// A partial tree has the elements that changed. What the app's side makes of it.
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "base/strings/string_number_conversions.h"
#include "brave/alloy/guest/accessibility/model.h"
#include "brave/alloy/guest/accessibility/projection.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::accessibility {
namespace {
base::ListValue List(const std::vector<double>& numbers) {
  base::ListValue list;
  for (double number : numbers) list.Append(number);
  return list;
}
base::ListValue Ids(const std::vector<int>& numbers) {
  base::ListValue list;
  for (int number : numbers) list.Append(number);
  return list;
}
base::ListValue Moved(int id, const std::vector<double>& bounds) {
  auto list = List(bounds);
  list.Insert(list.begin(), base::Value(id));
  return list;
}
base::DictValue Element(int id, const std::vector<int>& children, const std::string& name = "",
                        const std::vector<double>& bounds = {0, 0, 1, 1}, int generation = 1) {
  base::DictValue node;
  node.Set("id", id); node.Set("generation", base::NumberToString(generation)); node.Set("role", "button");
  node.Set("name", name); node.Set("value", ""); node.Set("description", ""); node.Set("child_tree", "");
  node.Set("ignored", false); node.Set("bounds_available", true); node.Set("children", Ids(children));
  node.Set("states", base::ListValue()); node.Set("actions", base::ListValue());
  node.Set("attributes", base::DictValue()); node.Set("bounds", List(bounds));
  return node;
}
template <typename... Elements>
base::ListValue Nodes(Elements... elements) {
  base::ListValue nodes;
  (nodes.Append(std::move(elements)), ...);
  return nodes;
}
base::DictValue Tree(const std::string& id, base::ListValue nodes, int focus = 0) {
  base::DictValue tree;
  tree.Set("id", id); tree.Set("generation", "7"); tree.Set("parent", ""); tree.Set("focused_tree", "");
  tree.Set("root", 1); tree.Set("focus", focus); tree.Set("loaded", true); tree.Set("nodes", std::move(nodes));
  return tree;
}
base::DictValue Partial(base::ListValue nodes, const std::vector<int>& removed = {},
                        base::ListValue moved = {}, int focus = 0) {
  auto tree = Tree("page", std::move(nodes), focus);
  tree.Set("partial", true); tree.Set("removed_nodes", Ids(removed)); tree.Set("moved", std::move(moved));
  return tree;
}
template <typename... Trees>
base::DictValue Update(int sequence, bool snapshot, Trees... trees) {
  base::DictValue update;
  update.Set("sequence", base::NumberToString(sequence)); update.Set("snapshot", snapshot);
  for (const char* counter : {"document", "geometry", "capture_us"}) update.Set(counter, "1");
  update.Set("root_tree", "page"); update.Set("view_focused", true); update.Set("scale", 1.0);
  update.Set("events", base::ListValue()); update.Set("trees", Nodes(std::move(trees)...));
  if (!snapshot) update.Set("removed", base::ListValue());
  return update;
}
// 1 has 2 and 3, and 3 has 4.
base::DictValue Page() {
  return Tree("page", Nodes(Element(1, {2, 3}), Element(3, {4}, "area"), Element(4, {}, "inner"), Element(2, {}, "text")));
}
base::DictValue TheTree(const Model& model) {
  const auto update = Update(1, true);
  const auto snapshot = model.Snapshot(update);
  return (*snapshot.FindList("trees"))[0].GetDict().Clone();
}

TEST(GuestAccessibilityPartialTree, ChangesWhatItNamesAndNothingElse) {
  Model model;
  ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(1, true, Page())));
  EXPECT_EQ(Page(), TheTree(model));
  ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(2, false, Partial(Nodes(Element(2, {}, "other"))))));
  EXPECT_EQ(Tree("page", Nodes(Element(1, {2, 3}), Element(3, {4}, "area"), Element(4, {}, "inner"),
                                Element(2, {}, "other"))), TheTree(model));
  // One is gone, one is new, one only moved, and the focus is on the new one.
  ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(3, false,
      Partial(Nodes(Element(5, {}, "new"), Element(1, {3, 5})), {2}, Moved(4, {5, 6, 7, 8}), 5))));
  EXPECT_EQ(Tree("page", Nodes(Element(1, {3, 5}), Element(5, {}, "new"), Element(3, {4}, "area"),
                                Element(4, {}, "inner", {5, 6, 7, 8})), 5), TheTree(model));
  // Named, but nothing changed.
  const auto before = TheTree(model);
  ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(4, false, Partial({}, {}, {}, 5))));
  EXPECT_EQ(before, TheTree(model));
}
TEST(GuestAccessibilityPartialTree, ANumberThatIsUsedAgainIsAnotherElement) {
  Model model;
  ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(1, true, Page())));
  // The guest names it as changed only. Removed first and then added means the same.
  for (int sequence : {2, 3}) {
    const auto again = Element(2, {}, "again", {0, 0, 1, 1}, sequence);
    ASSERT_EQ(Model::Result::kApplied, model.Apply(Update(sequence, false,
        Partial(Nodes(again.Clone()), sequence == 2 ? std::vector<int>{} : std::vector<int>{2}))));
    EXPECT_EQ(again, (*TheTree(model).FindList("nodes"))[3].GetDict());
  }
}
// Whatever is wrong: the app's side asks once, gives nothing out meanwhile, and goes on with
// the snapshot.
TEST(GuestAccessibilityPartialTree, EachReasonForAGapEndsInOneSnapshot) {
  const auto with = [](const std::function<void(base::DictValue&)>& change) {
    auto tree = Partial(Nodes(Element(2, {}, "other")));
    change(tree);
    return tree;
  };
  struct Case { const char* name; base::DictValue tree; };
  std::vector<Case> cases;
  const auto add = [&](const char* name, base::DictValue tree) { cases.push_back({name, std::move(tree)}); };
  add("a tree that is not there", with([](auto& tree) { tree.Set("id", "other"); }));
  add("another generation", with([](auto& tree) { tree.Set("generation", "8"); }));
  add("partial says no", with([](auto& tree) { tree.Set("partial", false); }));
  add("partial is no flag", with([](auto& tree) { tree.Set("partial", 1); }));
  add("no list of removed ones", with([](auto& tree) { tree.Remove("removed_nodes"); }));
  add("no list of moved ones", with([](auto& tree) { tree.Remove("moved"); }));
  add("a removed one that is not there", Partial({}, {9}));
  add("a removed one twice", Partial(Nodes(Element(1, {3})), {2, 2}));
  add("a removed one that is no number", with([](auto& tree) { tree.FindList("removed_nodes")->Append("2"); }));
  add("a moved one that is not there", Partial({}, {}, Moved(9, {1, 2, 3, 4})));
  add("a moved one that was just removed", Partial(Nodes(Element(1, {3})), {2}, Moved(2, {1, 2, 3, 4})));
  add("a moved one without all numbers", Partial({}, {}, Moved(2, {1, 2, 3})));
  add("a moved one of negative size", Partial({}, {}, Moved(2, {1, 2, -3, 4})));
  add("a moved one with words", with([](auto& tree) {
    auto moved = Moved(2, {1, 2, 3}); moved.Append("4"); tree.Set("moved", std::move(moved)); }));
  add("half an element", with([](auto& tree) { (*tree.FindList("nodes"))[0].GetDict().Remove("role"); }));
  add("an element without children", with([](auto& tree) { (*tree.FindList("nodes"))[0].GetDict().Remove("children"); }));
  add("an element twice", Partial(Nodes(Element(2, {}, "a"), Element(2, {}, "b"))));
  add("no element at all", with([](auto& tree) { tree.FindList("nodes")->Append("text"); }));
  add("a child is missing", Partial(Nodes(Element(2, {5}))));
  add("a child was removed", Partial({}, {2}));
  add("a new element without a parent", Partial(Nodes(Element(5, {}))));
  add("an element that lost its parent", Partial(Nodes(Element(1, {2}))));
  add("an element in two places", Partial(Nodes(Element(2, {4}))));
  add("a circle", Partial(Nodes(Element(4, {1}))));
  add("another root", with([](auto& tree) { tree.Set("root", 3); }));
  add("a root that is not there", with([](auto& tree) { tree.Set("root", 9); }));
  add("a focus that is not there", with([](auto& tree) { tree.Set("focus", 9); }));
  add("the focus was removed", Partial(Nodes(Element(1, {3})), {2}, {}, 2));
  add("a frame that is its own parent", with([](auto& tree) { tree.Set("parent", "page"); }));
  for (const auto& [name, broken] : cases) {
    SCOPED_TRACE(name);
    Projection projection;
    ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(1, true, Page())));
    ASSERT_TRUE(projection.Take());
    // A good one waits for the app. It must not come any more, as the app would build on it.
    ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(2, false, Partial(Nodes(Element(2, {}, "good"))))));
    EXPECT_EQ(Projection::Result::kResync, projection.Receive(Update(3, false, broken.Clone())));
    EXPECT_FALSE(projection.ready()); EXPECT_FALSE(projection.Take());
    // Those on their way are no new reason, whether they are broken or not.
    EXPECT_EQ(Projection::Result::kIgnored, projection.Receive(Update(4, false, broken.Clone())));
    EXPECT_EQ(Projection::Result::kIgnored, projection.Receive(Update(5, false, Partial(Nodes(Element(2, {}, "good"))))));
    EXPECT_FALSE(projection.RequestResync());
    ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(6, true, Page())));
    EXPECT_TRUE(projection.CompleteResync());
    const auto healed = projection.Take(); ASSERT_TRUE(healed);
    EXPECT_EQ(Update(6, true, Page()), *healed);
    EXPECT_EQ(Projection::Result::kQueued, projection.Receive(Update(7, false, Partial(Nodes(Element(2, {}, "good"))))));
    EXPECT_TRUE(projection.Take());
  }
}
TEST(GuestAccessibilityPartialTree, ASnapshotIsNeverPartial) {
  Projection projection;
  ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(1, true, Page())));
  EXPECT_EQ(Projection::Result::kResync, projection.Receive(Update(2, true, Partial(Nodes(Element(2, {}, "other"))))));
  // The answer is broken as well. The app hears of it, and nobody asks again by himself.
  EXPECT_EQ(Projection::Result::kUnavailable, projection.Receive(Update(3, true, Partial({}))));
  EXPECT_TRUE(projection.TakeUnavailable());
}
// An app that takes whole trees gets them, however they came.
TEST(GuestAccessibilityPartialTree, AnAppOfWholeTreesGetsTheWholeTree) {
  Projection projection;
  ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(1, true, Page(), Tree("other", Nodes(Element(1, {}))))));
  ASSERT_TRUE(projection.Take());
  ASSERT_EQ(Projection::Result::kQueued, projection.Receive(Update(2, false, Partial(Nodes(Element(2, {}, "other"))))));
  const auto update = projection.Take(); ASSERT_TRUE(update);
  EXPECT_EQ(Update(2, false, Tree("page", Nodes(Element(1, {2, 3}), Element(3, {4}, "area"), Element(4, {}, "inner"),
                                                  Element(2, {}, "other")))), *update);
}

// An app that takes partial trees.
class GuestAccessibilityPartialApp : public testing::Test {
 protected:
  void SetUp() override {
    projection_.GivePartialTrees();
    Receive(Update(1, true, Page(), Tree("other", Nodes(Element(1, {})))));
    EXPECT_EQ(Update(1, true, Tree("other", Nodes(Element(1, {}))), Page()), Take());
  }
  void Receive(base::DictValue update) {
    ASSERT_EQ(Projection::Result::kQueued, projection_.Receive(update));
  }
  base::DictValue Take() {
    auto update = projection_.Take();
    EXPECT_TRUE(update);
    return update ? std::move(*update) : base::DictValue();
  }
  static base::DictValue Joined(base::DictValue update, int count) {
    update.Set("coalesced_updates", base::NumberToString(count));
    return update;
  }
  Projection projection_;
};
TEST_F(GuestAccessibilityPartialApp, GetsAnUpdateAsItWasSent) {
  const auto update = Update(2, false, Partial(Nodes(Element(1, {3, 5}), Element(5, {}, "new")), {2}, Moved(4, {5, 6, 7, 8}), 5));
  Receive(update.Clone());
  EXPECT_EQ(update, Take());
  Receive(Update(3, false, Partial({}, {}, {}, 5)));  // Named, with nothing in it.
  EXPECT_EQ(Update(3, false, Partial({}, {}, {}, 5)), Take());
}
TEST_F(GuestAccessibilityPartialApp, ASlowOneGetsTheDifferenceToWhatItHas) {
  // 2 goes and another element gets its number. 4 moves and changes. 5 comes and goes.
  // 3 moves twice.
  Receive(Update(2, false, Partial(Nodes(Element(1, {3, 5}), Element(5, {}, "short")), {2}, Moved(4, {5, 6, 7, 8}))));
  Receive(Update(3, false, Partial(Nodes(Element(1, {3}), Element(4, {}, "changed", {5, 6, 7, 8})), {5}, Moved(3, {1, 1, 1, 1}))));
  Receive(Update(4, false, Partial(Nodes(Element(1, {3, 2}), Element(2, {}, "again", {0, 0, 1, 1}, 9)), {}, Moved(3, {2, 2, 2, 2}))));
  EXPECT_EQ(Joined(Update(4, false, Partial(Nodes(Element(1, {3, 2}), Element(2, {}, "again", {0, 0, 1, 1}, 9),
                                                 Element(4, {}, "changed", {5, 6, 7, 8})), {}, Moved(3, {2, 2, 2, 2}))), 2), Take());
  // Changed, moved, and then gone.
  Receive(Update(5, false, Partial(Nodes(Element(2, {}, "last", {0, 0, 1, 1}, 9)))));
  Receive(Update(6, false, Partial({}, {}, Moved(2, {3, 3, 3, 3}))));
  Receive(Update(7, false, Partial(Nodes(Element(1, {3})), {2})));
  EXPECT_EQ(Joined(Update(7, false, Partial(Nodes(Element(1, {3})), {2})), 2), Take());
  EXPECT_FALSE(projection_.Take());
}
TEST_F(GuestAccessibilityPartialApp, ASlowOneHearsOfTreesThatItHasOnly) {
  const auto without = [](int sequence, const char* id) {
    auto update = Update(sequence, false);
    update.FindList("removed")->Append(id);
    return update;
  };
  // One comes and goes, another goes, and the page is made anew with a change after that.
  Receive(Update(2, false, Tree("short", Nodes(Element(1, {})))));
  Receive(without(3, "short")); Receive(without(4, "other"));
  Receive(without(5, "page"));
  auto anew = Page(); anew.Set("generation", "8");
  Receive(Update(6, false, anew.Clone()));
  auto change = Partial(Nodes(Element(2, {}, "changed"))); change.Set("generation", "8");
  Receive(Update(7, false, std::move(change)));
  (*anew.FindList("nodes"))[3] = base::Value(Element(2, {}, "changed"));
  auto expected = Joined(Update(7, false, std::move(anew)), 5);
  expected.FindList("removed")->Append("other");
  EXPECT_EQ(expected, Take());
}
TEST_F(GuestAccessibilityPartialApp, ASnapshotAmongThemIsASnapshot) {
  Receive(Update(2, false, Partial(Nodes(Element(2, {}, "before")))));
  Receive(Update(3, true, Page()));
  Receive(Update(4, false, Partial(Nodes(Element(2, {}, "after")))));
  auto page = Page(); (*page.FindList("nodes"))[3] = base::Value(Element(2, {}, "after"));
  EXPECT_EQ(Joined(Update(4, true, std::move(page)), 2), Take());
  Receive(Update(5, false, Partial(Nodes(Element(2, {}, "next")))));  // And then goes on.
  EXPECT_EQ(Update(5, false, Partial(Nodes(Element(2, {}, "next")))), Take());
}
TEST_F(GuestAccessibilityPartialApp, NothingOfBeforeAGapIsLeft) {
  Receive(Update(2, false, Partial(Nodes(Element(2, {}, "waits")))));
  EXPECT_EQ(Projection::Result::kResync, projection_.Receive(Update(4, false, Partial({}))));
  EXPECT_FALSE(projection_.Take());
  Receive(Update(5, true, Page()));
  EXPECT_EQ(Update(5, true, Page()), Take());
  Receive(Update(6, false, Partial({})));
  EXPECT_EQ(Update(6, false, Partial({})), Take());
}
}  // namespace
}  // namespace alloy::guest::accessibility
