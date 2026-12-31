// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Which trees an update carries, and that they are enough for the app.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <ostream>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/strings/string_number_conversions.h"
#include "base/unguessable_token.h"
#include "brave/alloy/guest/accessibility/model.h"
#include "brave/alloy/guest/accessibility/projection.h"
#include "brave/alloy/guest/accessibility/tree_stream.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "ui/accessibility/ax_node_data.h"

namespace alloy::guest::accessibility {
namespace {
constexpr int kRoot = 1, kArea = 2, kText = 3;
using Scroll = std::pair<int, int>;

// One frame of a page as its renderer knows it: a root, a scrolling area and
// whatever is added to them.
struct Frame {
  ui::AXTreeID id, parent;
  std::map<int, ui::AXNodeData> nodes;
  int focus = 0, next = 4;

  Frame(ui::AXTreeID id, ui::AXTreeID parent) : id(id), parent(parent) {
    Add(0, kRoot, gfx::RectF(0, 0, 800, 600));
    Add(kRoot, kArea, gfx::RectF(10, 20, 700, 500));
    Add(kRoot, kText, gfx::RectF(5, 5, 100, 20), kRoot);
  }
  void Add(int under, int node, const gfx::RectF& bounds, int container = 0) {
    auto& data = nodes[node];
    data.id = node;
    data.role = node == kRoot ? ax::mojom::Role::kRootWebArea : ax::mojom::Role::kGroup;
    data.relative_bounds.bounds = bounds;
    data.relative_bounds.offset_container_id = container;
    if (under) nodes.at(under).child_ids.push_back(node);
  }
  int AddHost(int under, const ui::AXTreeID& child, const gfx::RectF& bounds, int container = 0) {
    const int node = next++;
    Add(under, node, bounds, container);
    nodes.at(node).role = ax::mojom::Role::kIframe;
    nodes.at(node).AddChildTreeId(child);
    return node;
  }
  int ParentOf(int node) const {
    for (const auto& [above, data] : nodes)
      if (std::ranges::find(data.child_ids, node) != data.child_ids.end()) return above;
    return 0;
  }
  void Drop(int node) {
    for (int child : std::vector<int>(nodes.at(node).child_ids)) Drop(child);
    if (const int under = ParentOf(node)) std::erase(nodes.at(under).child_ids, node);
    if (focus == node) focus = 0;
    nodes.erase(node);
  }
  ui::AXTreeUpdate Data() const {
    ui::AXTreeUpdate update;
    update.has_tree_data = true;
    update.tree_data.tree_id = id;
    update.tree_data.parent_tree_id = parent;
    update.tree_data.focus_id = focus;
    update.tree_data.loaded = true;
    return update;
  }
  // |from| and what is in it, parents first.
  ui::AXTreeUpdate Part(int from) const {
    auto update = Data();
    if (from == kRoot) update.root_id = kRoot;
    std::vector<int> work{from};
    for (size_t i = 0; i < work.size(); ++i) {
      update.nodes.push_back(nodes.at(work[i]));
      for (int child : nodes.at(work[i]).child_ids) work.push_back(child);
    }
    return update;
  }
  ui::AXUpdatesAndEvents Message(ui::AXTreeUpdate update) const {
    ui::AXUpdatesAndEvents message;
    message.ax_tree_id = id;
    message.updates.push_back(std::move(update));
    return message;
  }
  ui::AXUpdatesAndEvents Whole() const { return Message(Part(kRoot)); }
};
ui::AXTreeID Id(uint64_t number) {
  return ui::AXTreeID::FromToken(base::UnguessableToken::CreateForTesting(1, number));
}
base::DictValue Framed(base::DictValue update, uint64_t sequence, bool snapshot) {
  update.Set("sequence", base::NumberToString(sequence)); update.Set("snapshot", snapshot);
  update.Set("document", "1"); update.Set("geometry", "2"); update.Set("capture_us", "3");
  update.Set("root_tree", Id(1).ToString()); update.Set("view_focused", true);
  update.Set("scale", 1.0); update.Set("events", base::ListValue());
  return update;
}
std::set<std::string> Trees(const base::DictValue& update) {
  std::set<std::string> ids;
  for (const auto& tree : *update.FindList("trees")) ids.insert(*tree.GetDict().FindString("id"));
  return ids;
}
std::set<std::string> Removed(const base::DictValue& update) {
  std::set<std::string> ids;
  for (const auto& id : *update.FindList("removed")) ids.insert(id.GetString());
  return ids;
}
std::set<std::string> Names(std::initializer_list<uint64_t> numbers) {
  std::set<std::string> ids;
  for (auto number : numbers) ids.insert(Id(number).ToString());
  return ids;
}
void Rename(TreeStream& trees, Frame& frame, int node, const std::string& name) {
  frame.nodes.at(node).AddStringAttribute(ax::mojom::StringAttribute::kName, name);
  auto update = frame.Data();
  update.nodes.push_back(frame.nodes.at(node));
  ASSERT_TRUE(trees.Update(frame.Message(std::move(update))));
}
void Place(TreeStream& trees, Frame& frame, int node, const gfx::RectF& bounds) {
  frame.nodes.at(node).relative_bounds.bounds = bounds;
  ui::AXLocationAndScrollUpdates changes;
  changes.location_changes.emplace_back(node, frame.nodes.at(node).relative_bounds);
  ASSERT_TRUE(trees.Location(frame.id, changes));
}

// A main frame (1) with a frame (2) in its scrolling area, and one (3) in that.
class GuestAccessibilityUpdate : public testing::Test {
 protected:
  void SetUp() override {
    outer_ = main_.AddHost(kArea, middle_.id, gfx::RectF(30, 40, 300, 200), kArea);
    inner_ = middle_.AddHost(kArea, last_.id, gfx::RectF(3, 4, 100, 50), kArea);
    for (const auto* frame : {&main_, &middle_, &last_}) ASSERT_TRUE(trees_.Update(frame->Whole()));
    EXPECT_EQ(Names({1, 2, 3}), Trees(trees_.Snapshot()));
    EXPECT_TRUE(Trees(trees_.Delta()).empty());
  }
  TreeStream trees_;
  Frame main_{Id(1), ui::AXTreeIDUnknown()}, middle_{Id(2), Id(1)}, last_{Id(3), Id(2)};
  int outer_ = 0, inner_ = 0;
};

TEST_F(GuestAccessibilityUpdate, AChangedTextSendsItsTreeOnly) {
  Rename(trees_, main_, kText, "main");
  EXPECT_EQ(Names({1}), Trees(trees_.Delta()));
  Rename(trees_, last_, kText, "last");
  EXPECT_EQ(Names({3}), Trees(trees_.Delta()));
  EXPECT_TRUE(Trees(trees_.Delta()).empty());
}
TEST_F(GuestAccessibilityUpdate, OneOfManyFramesTravelsAlone) {
  std::vector<Frame> frames;
  for (uint64_t i = 10; i < 40; ++i) {
    frames.emplace_back(Id(i), main_.id);
    main_.AddHost(kArea, Id(i), gfx::RectF(0, i, 10, 10));
  }
  ASSERT_TRUE(trees_.Update(main_.Whole()));
  for (const auto& frame : frames) ASSERT_TRUE(trees_.Update(frame.Whole()));
  EXPECT_EQ(31u, Trees(trees_.Delta()).size());  // The frames and their page, not the two that lie elsewhere.
  Rename(trees_, frames[7], kText, "seven");
  EXPECT_EQ(Names({17}), Trees(trees_.Delta()));
}
TEST_F(GuestAccessibilityUpdate, WhatIsInAMovedFrameGoesAlong) {
  Place(trees_, main_, outer_, gfx::RectF(31, 40, 300, 200));
  EXPECT_EQ(Names({1, 2, 3}), Trees(trees_.Delta()));
  Place(trees_, middle_, inner_, gfx::RectF(3, 5, 100, 50));
  EXPECT_EQ(Names({2, 3}), Trees(trees_.Delta()));
  Place(trees_, main_, kText, gfx::RectF(6, 5, 100, 20));
  EXPECT_EQ(Names({1}), Trees(trees_.Delta()));
}
TEST_F(GuestAccessibilityUpdate, EveryTreeThatIsGoneIsNamed) {
  trees_.Prune([](const ui::AXTreeID& id) { return id == Id(1); });
  auto update = trees_.Delta();
  EXPECT_EQ(Names({2, 3}), Removed(update));
  EXPECT_TRUE(Trees(update).empty());
  EXPECT_TRUE(Removed(trees_.Delta()).empty());
  trees_.Clear();
  EXPECT_EQ(Names({1}), Removed(trees_.Delta()));
}
TEST_F(GuestAccessibilityUpdate, ATreeThatIsDescribedAgainIsSentAgain) {
  trees_.Remove(last_.id);
  ASSERT_TRUE(trees_.Update(last_.Whole()));
  auto update = trees_.Delta();
  EXPECT_EQ(Names({3}), Trees(update));
  EXPECT_TRUE(Removed(update).empty());
}
TEST_F(GuestAccessibilityUpdate, BoundsThatBecomeAvailableConcernEveryTree) {
  EXPECT_EQ(3u, Trees(trees_.Delta(1, false)).size());
  EXPECT_TRUE(Trees(trees_.Delta(1, false)).empty());
  EXPECT_EQ(3u, Trees(trees_.Delta(1, true)).size());
  EXPECT_EQ(3u, Trees(trees_.Delta(2, true)).size());
}

// What a delta says of one tree.
struct Said {
  bool partial = false;
  std::set<int> nodes, removed, moved;
  bool operator==(const Said&) const = default;
};
std::ostream& operator<<(std::ostream& out, const Said& said) {
  out << (said.partial ? "partial" : "whole");
  for (const auto& [name, ids] : {std::pair("nodes", said.nodes), std::pair("removed", said.removed), std::pair("moved", said.moved)}) {
    out << ", " << name;
    for (int id : ids) out << " " << id;
  }
  return out;
}
std::map<std::string, Said> SaidIn(const base::DictValue& update) {
  std::map<std::string, Said> all;
  for (const auto& item : *update.FindList("trees")) {
    const auto& tree = item.GetDict();
    auto& said = all[*tree.FindString("id")];
    said.partial = tree.FindBool("partial").value_or(false);
    EXPECT_EQ(said.partial, tree.contains("removed_nodes")); EXPECT_EQ(said.partial, tree.contains("moved"));
    for (const auto& node : *tree.FindList("nodes")) {
      said.nodes.insert(*node.GetDict().FindInt("id"));
      EXPECT_EQ(14u, node.GetDict().size()) << "not all of an element";
    }
    if (!said.partial) continue;
    for (const auto& id : *tree.FindList("removed_nodes")) said.removed.insert(id.GetInt());
    const auto& moved = *tree.FindList("moved");
    EXPECT_EQ(0u, moved.size() % 5);
    for (size_t i = 0; i < moved.size(); i += 5) said.moved.insert(moved[i].GetInt());
  }
  return all;
}
std::string Name(uint64_t number) { return Id(number).ToString(); }

TEST_F(GuestAccessibilityUpdate, OnlyWhatChangedIsSent) {
  using All = std::map<std::string, Said>;
  EXPECT_EQ(All{}, SaidIn(trees_.Delta()));
  Rename(trees_, main_, kText, "other");
  EXPECT_EQ((All{{Name(1), {true, {kText}, {}, {}}}}), SaidIn(trees_.Delta()));
  Rename(trees_, main_, kText, "other");  // The page said it again.
  EXPECT_EQ((All{{Name(1), {true, {}, {}, {}}}}), SaidIn(trees_.Delta()));
  // Two new ones, and one of them goes.
  main_.Add(kArea, 50, gfx::RectF(1, 2, 3, 4), kArea); main_.Add(50, 51, gfx::RectF(1, 2, 3, 4), 50);
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Part(kArea))));
  EXPECT_EQ((All{{Name(1), {true, {kArea, 50, 51}, {}, {}}}}), SaidIn(trees_.Delta()));
  main_.Drop(51);
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Part(50))));
  EXPECT_EQ((All{{Name(1), {true, {50}, {51}, {}}}}), SaidIn(trees_.Delta()));
  // Dropped, and another one with the same number and the same content: it is another one.
  const auto dropped = main_.nodes.at(50);
  main_.Drop(50);
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Part(kArea))));
  main_.nodes[50] = dropped; main_.nodes.at(kArea).child_ids.push_back(50);
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Part(kArea))));
  EXPECT_EQ((All{{Name(1), {true, {50}, {}, {}}}}), SaidIn(trees_.Delta()));
  main_.focus = kText;  // Of the tree, not of an element.
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Data())));
  EXPECT_EQ((All{{Name(1), {true, {}, {}, {}}}}), SaidIn(trees_.Delta()));
}
TEST_F(GuestAccessibilityUpdate, WhatOnlyMovedIsSentAsItsBounds) {
  using All = std::map<std::string, Said>;
  main_.Add(kArea, 50, gfx::RectF(1, 2, 3, 4), kArea);
  ASSERT_TRUE(trees_.Update(main_.Message(main_.Part(kArea))));
  trees_.Delta();
  const std::set<int> middle{kRoot, kArea, kText, inner_}, last{kRoot, kArea, kText};
  // The area takes along what is in it, and so do its frame and the one in that.
  Place(trees_, main_, kArea, gfx::RectF(11, 22, 700, 500));
  const auto update = trees_.Delta();
  EXPECT_EQ((All{{Name(1), {true, {}, {}, {kArea, outer_, 50}}}, {Name(2), {true, {}, {}, middle}},
                 {Name(3), {true, {}, {}, last}}}), SaidIn(update));
  for (const auto& item : *update.FindList("trees")) {
    const auto& moved = *item.GetDict().FindList("moved");
    for (size_t i = 0; i < moved.size(); i += 5) {
      const auto bounds = trees_.Bounds(*ParseTreeId(*item.GetDict().FindString("id")), moved[i].GetInt());
      ASSERT_TRUE(bounds);
      EXPECT_EQ(*bounds, gfx::RectF(moved[i + 1].GetDouble(), moved[i + 2].GetDouble(),
                                    moved[i + 3].GetDouble(), moved[i + 4].GetDouble()));
    }
  }
  // What scrolls has other attributes, too.
  ui::AXLocationAndScrollUpdates scroll;
  scroll.scroll_changes.emplace_back(kArea, 0, 7);
  ASSERT_TRUE(trees_.Location(main_.id, scroll));
  EXPECT_EQ((All{{Name(1), {true, {kArea}, {}, {outer_, 50}}}, {Name(2), {true, {}, {}, middle}},
                 {Name(3), {true, {}, {}, last}}}), SaidIn(trees_.Delta()));
}
TEST_F(GuestAccessibilityUpdate, ATreeIsWholeWhenItIsNewAndWhenItsBoundsComeOrGo) {
  const auto whole = [&](const base::DictValue& update) {
    std::set<std::string> ids;
    for (const auto& [id, said] : SaidIn(update)) if (!said.partial) ids.insert(id);
    return ids;
  };
  EXPECT_EQ(Names({1, 2, 3}), whole(trees_.Snapshot()));
  EXPECT_EQ(Names({1, 2, 3}), whole(trees_.Delta(1, false)));
  EXPECT_EQ(Names({}), whole(trees_.Delta(1, false)));
  EXPECT_EQ(Names({1, 2, 3}), whole(trees_.Delta(1, true)));
  const auto scaled = trees_.Delta(2, true);  // All of it moves.
  EXPECT_EQ(Names({}), whole(scaled)); EXPECT_EQ(Names({1, 2, 3}), Trees(scaled));
  trees_.Remove(middle_.id);
  EXPECT_EQ(Names({3}), whole(trees_.Delta(2, true)));  // Nobody says any more where it is.
  ASSERT_TRUE(trees_.Update(middle_.Whole()));
  EXPECT_EQ(Names({2, 3}), whole(trees_.Delta(2, true)));
}
// Two contents can have the same print. The app then keeps the old state of an element.
TEST_F(GuestAccessibilityUpdate, ASnapshotHealsAChangeThatNobodySaw) {
  const auto name = [](const Model& app, const base::DictValue& context) {
    for (const auto& tree : *app.Snapshot(context).FindList("trees"))
      for (const auto& node : *tree.GetDict().FindList("nodes"))
        if (*tree.GetDict().FindString("id") == Name(1) && node.GetDict().FindInt("id") == kText)
          return *node.GetDict().FindString("name");
    return std::string("none");
  };
  Model app;
  auto update = Framed(trees_.Snapshot(), 1, true);
  ASSERT_EQ(Model::Result::kApplied, app.Apply(update));
  Rename(trees_, main_, kText, "unseen");
  update = Framed(trees_.Delta(), 2, false);
  (*update.FindList("trees"))[0].GetDict().FindList("nodes")->clear();  // As if the prints were the same.
  ASSERT_EQ(Model::Result::kApplied, app.Apply(update));
  Rename(trees_, main_, outer_, "seen");
  ASSERT_EQ(Model::Result::kApplied, app.Apply(update = Framed(trees_.Delta(), 3, false)));
  EXPECT_EQ("", name(app, update));
  ASSERT_EQ(Model::Result::kApplied, app.Apply(update = Framed(trees_.Snapshot(), 4, true)));
  EXPECT_EQ("unseen", name(app, update));
}

TEST_F(GuestAccessibilityUpdate, PlacementChangesWithEveryValueOnTheWayToTheRoot) {
  struct Case { const char* name; Frame* frame; int node; std::function<void(ui::AXNodeData&)> change; };
  const auto scroll = [](ui::AXNodeData& data) {
    data.AddIntAttribute(ax::mojom::IntAttribute::kScrollX, 0);
    data.AddIntAttribute(ax::mojom::IntAttribute::kScrollY, 7);
  };
  const auto move = [](ui::AXNodeData& data) { data.relative_bounds.bounds.Offset(1, 0); };
  const auto turn = [](ui::AXNodeData& data) {
    data.relative_bounds.transform = std::make_unique<gfx::Transform>(gfx::Transform::MakeScale(0.5f));
  };
  const auto loosen = [](ui::AXNodeData& data) { data.relative_bounds.offset_container_id = 0; };
  const auto forget = [](ui::AXNodeData& data) {
    data.RemoveStringAttribute(ax::mojom::StringAttribute::kChildTreeId);
  };
  for (auto& [name, frame, node, change] : std::vector<Case>{
           {"host moves", &middle_, inner_, move}, {"host is transformed", &middle_, inner_, turn},
           {"host has another container", &middle_, inner_, loosen},
           {"container moves", &middle_, kArea, move}, {"container scrolls", &middle_, kArea, scroll},
           {"container is transformed", &middle_, kArea, turn}, {"root scrolls", &middle_, kRoot, scroll},
           {"outer host moves", &main_, outer_, move}, {"outer container scrolls", &main_, kArea, scroll},
           {"outer root moves", &main_, kRoot, move}, {"host holds the frame no more", &middle_, inner_, forget}}) {
    SCOPED_TRACE(name);
    const auto before = trees_.PlacementOf(last_.id);
    EXPECT_TRUE(before.reaches_root);
    const auto original = frame->nodes.at(node);
    change(frame->nodes.at(node));
    ASSERT_TRUE(trees_.Update(frame->Message(frame->Part(node))));
    EXPECT_NE(before, trees_.PlacementOf(last_.id));
    frame->nodes.at(node) = original;
    ASSERT_TRUE(trees_.Update(frame->Message(frame->Part(node))));
    EXPECT_EQ(before, trees_.PlacementOf(last_.id));
  }
}
TEST_F(GuestAccessibilityUpdate, PlacementIgnoresWhatDoesNotMoveTheFrame) {
  const auto before = trees_.PlacementOf(last_.id);
  Rename(trees_, main_, outer_, "a name");
  Rename(trees_, last_, kText, "a text");
  Place(trees_, main_, kText, gfx::RectF(1, 2, 3, 4));
  Place(trees_, last_, kArea, gfx::RectF(1, 2, 3, 4));
  EXPECT_EQ(before, trees_.PlacementOf(last_.id));
}
TEST_F(GuestAccessibilityUpdate, PlacementKnowsWhereARectangleWithoutSizeTakesItFrom) {
  // The content of a host is what a page shows instead of the frame.
  middle_.Add(inner_, 50, gfx::RectF(1, 1, 20, 20));
  middle_.nodes.at(inner_).relative_bounds.bounds = gfx::RectF(3, 4, 0, 0);
  ASSERT_TRUE(trees_.Update(middle_.Whole()));
  auto before = trees_.PlacementOf(last_.id);
  Place(trees_, middle_, 50, gfx::RectF(1, 1, 30, 20));
  EXPECT_NE(before, trees_.PlacementOf(last_.id));
  middle_.Drop(50);
  ASSERT_TRUE(trees_.Update(middle_.Whole()));
  before = trees_.PlacementOf(last_.id);
  // No container of the host any more, but still around it.
  middle_.nodes.at(inner_).relative_bounds.offset_container_id = 0;
  ASSERT_TRUE(trees_.Update(middle_.Whole()));
  before = trees_.PlacementOf(last_.id);
  Place(trees_, middle_, kArea, gfx::RectF(10, 20, 70, 50));
  EXPECT_NE(before, trees_.PlacementOf(last_.id));
}
TEST_F(GuestAccessibilityUpdate, PlacementOfAFrameWithoutAWayToTheRootIsNone) {
  trees_.Remove(middle_.id);
  EXPECT_FALSE(trees_.PlacementOf(last_.id).reaches_root);
  EXPECT_FALSE(trees_.Bounds(last_.id, kText));
  EXPECT_EQ(Names({3}), Trees(trees_.Delta()));  // Its bounds are not available any more.
  EXPECT_FALSE(trees_.PlacementOf(Id(77)).reaches_root);
}

// A page that changes at random. Everything it does reaches both streams alike.
class RandomPage {
 public:
  RandomPage(unsigned seed, TreeStream& sender, TreeStream& reference)
      : random_(seed), sender_(sender), reference_(reference) {
    frames_.emplace(Id(1), Frame(Id(1), ui::AXTreeIDUnknown()));
    Describe(Id(1));
  }
  bool ready() const { return ready_; }
  double scale() const { return scale_; }
  size_t size() const { return described_.size(); }
  void Step() {
    switch (Up(16)) {
      case 0: Text(); break;
      case 1: case 2: Move(); break;
      case 3: ScrollArea(); break;
      case 4: case 5: AddFrame(); break;
      case 6: RemoveFrame(); break;
      case 7: Reparent(); break;
      case 8: Focus(); break;
      case 9: if (Up(4) == 0) ready_ = !ready_; else if (Up(8) == 0) scale_ = 1 + Up(2); break;
      case 10: DescribeAgain(); break;
      case 11: MoveWithinTree(); break;
      case 12: AddElements(); break;
      case 13: DropElement(false); break;
      case 14: DropElement(true); break;
      case 15: Reorder(); break;
    }
  }

 private:
  int Up(int limit) { return std::uniform_int_distribution<int>(0, limit - 1)(random_); }
  template <typename Map> auto& Any(Map& map) { return *std::next(map.begin(), Up(static_cast<int>(map.size()))); }
  Frame& AnyFrame() { return Any(frames_).second; }
  gfx::RectF Rectangle() {
    // Without a size, one takes it from elsewhere.
    const bool flat = Up(3) == 0;
    return gfx::RectF(Up(3) * 10, Up(50), flat ? 0 : 1 + Up(200), flat && Up(2) ? 0 : 1 + Up(100));
  }
  void Send(const Frame& frame, ui::AXTreeUpdate update) {
    if (!described_.contains(frame.id)) return;
    // Only what a renderer would send, so nothing is refused. A refusal drops the tree,
    // and the change would not be tested.
    EXPECT_TRUE(sender_.Update(frame.Message(update)));
    EXPECT_TRUE(reference_.Update(frame.Message(update)));
  }
  void Describe(const ui::AXTreeID& id) {
    described_.insert(id);
    Send(frames_.at(id), frames_.at(id).Part(kRoot));
  }
  void Forget(const ui::AXTreeID& id) { sender_.Remove(id); reference_.Remove(id); described_.erase(id); }
  std::vector<std::pair<ui::AXTreeID, int>> Hosts(const Frame& frame) {
    std::vector<std::pair<ui::AXTreeID, int>> hosts;
    for (const auto& [node, data] : frame.nodes)
      if (const auto child = data.GetChildTreeID(); child && frames_.contains(*child)) hosts.emplace_back(*child, node);
    return hosts;
  }
  std::set<ui::AXTreeID> Within(const ui::AXTreeID& id) {
    std::set<ui::AXTreeID> within{id};
    for (const auto& [child, node] : Hosts(frames_.at(id))) within.merge(Within(child));
    return within;
  }
  void Text() {
    auto& frame = AnyFrame(); auto& [node, data] = Any(frame.nodes);
    data.AddStringAttribute(ax::mojom::StringAttribute::kName, base::NumberToString(Up(1000)));
    SendOne(frame, node);
  }
  void Move() {
    auto& frame = AnyFrame(); auto& [node, data] = Any(frame.nodes);
    auto& place = data.relative_bounds;
    place.bounds = Rectangle();
    if (node != kRoot && Up(3) == 0) place.offset_container_id = Up(2) ? frame.ParentOf(node) : 0;
    if (Up(4) == 0) place.transform = std::make_unique<gfx::Transform>(gfx::Transform::MakeScale(1 + Up(3)));
    else if (Up(3) == 0) place.transform.reset();
    if (Up(2)) { SendOne(frame, node); return; }
    for (auto* trees : {&sender_, &reference_}) {
      ui::AXLocationAndScrollUpdates changes;
      changes.location_changes.emplace_back(node, place);
      EXPECT_TRUE(trees->Location(frame.id, changes));
    }
  }
  void SendOne(const Frame& frame, int node) {
    auto update = frame.Data(); update.nodes.push_back(frame.nodes.at(node));
    Send(frame, std::move(update));
  }
  void AddElements() {
    auto& frame = AnyFrame();
    if (frame.nodes.size() > 40) return;
    const int under = Any(frame.nodes).first;
    int above = under;
    for (int left = 1 + Up(3); left; --left) {
      const int node = frame.next++;
      frame.Add(above, node, Rectangle(), Up(2) ? above : 0);
      if (Up(2)) above = node;
    }
    Send(frame, frame.Part(under));
  }
  // An element with all that is in it. |again|: others get the same numbers at once.
  void DropElement(bool again) {
    auto& frame = AnyFrame();
    std::vector<int> able;
    for (const auto& [node, data] : frame.nodes)
      if (node > kText && std::ranges::none_of(frame.Part(node).nodes, [](const auto& data) { return data.GetChildTreeID().has_value(); }))
        able.push_back(node);
    if (able.empty()) return;
    const int node = able[Up(static_cast<int>(able.size()))], under = frame.ParentOf(node);
    auto dropped = frame.Part(node).nodes;
    frame.Drop(node);
    SendOne(frame, under);
    if (!again) return;
    for (auto& data : dropped) {
      if (Up(2)) data.AddStringAttribute(ax::mojom::StringAttribute::kName, "again");
      frame.nodes[data.id] = data;
    }
    frame.nodes.at(kArea).child_ids.push_back(node);
    Send(frame, frame.Part(kArea));
  }
  void Reorder() {
    auto& frame = AnyFrame(); auto& [node, data] = Any(frame.nodes);
    std::ranges::shuffle(data.child_ids, random_);
    SendOne(frame, node);
  }
  void ScrollArea() {
    auto& frame = AnyFrame();
    const int node = Up(2) ? kRoot : kArea, x = Up(20), y = Up(200);
    frame.nodes.at(node).AddIntAttribute(ax::mojom::IntAttribute::kScrollX, x);
    frame.nodes.at(node).AddIntAttribute(ax::mojom::IntAttribute::kScrollY, y);
    for (auto* trees : {&sender_, &reference_}) {
      ui::AXLocationAndScrollUpdates changes;
      changes.scroll_changes.emplace_back(node, x, y);
      EXPECT_TRUE(trees->Location(frame.id, changes));
    }
  }
  void AddFrame() {
    if (frames_.size() > 12) return;
    auto& parent = AnyFrame();
    const auto id = Id(next_++);
    const int node = parent.AddHost(Up(2) ? kRoot : kArea, id, Rectangle(), Up(2) ? kArea : 0);
    if (Up(3) == 0) parent.Add(node, parent.next++, Rectangle(), Up(2) ? node : 0);
    frames_.emplace(id, Frame(id, parent.id));
    // A frame can be described before the page around it, and the other way round.
    const bool first = Up(2);
    if (first) Describe(id);
    Send(parent, parent.Part(kRoot));
    if (!first && Up(4)) Describe(id);
  }
  void RemoveFrame() {
    auto& parent = AnyFrame();
    const auto hosts = Hosts(parent);
    if (hosts.empty()) return;
    const auto [child, node] = hosts[Up(static_cast<int>(hosts.size()))];
    for (const auto& id : Within(child)) { Forget(id); frames_.erase(id); }
    parent.Drop(node);
    Send(parent, parent.Part(kRoot));
  }
  void Reparent() {
    auto& from = AnyFrame();
    const auto hosts = Hosts(from);
    if (hosts.empty()) return;
    const auto [child, node] = hosts[Up(static_cast<int>(hosts.size()))];
    auto& to = AnyFrame();
    if (Within(child).contains(to.id)) return;
    from.Drop(node);
    to.AddHost(kArea, child, Rectangle(), kArea);
    frames_.at(child).parent = to.id;
    Send(from, from.Part(kRoot));
    if (to.id != from.id) Send(to, to.Part(kRoot));
    Send(frames_.at(child), frames_.at(child).Data());
  }
  void Focus() {
    auto& frame = AnyFrame();
    frame.focus = Up(3) ? Any(frame.nodes).first : 0;
    auto update = frame.Data();
    update.tree_data.sel_anchor_object_id = update.tree_data.sel_focus_object_id = Up(2) ? kText : 0;
    update.tree_data.sel_focus_offset = Up(5);
    Send(frame, std::move(update));
  }
  void DescribeAgain() {
    const auto id = AnyFrame().id;
    Forget(id);
    if (Up(4)) Describe(id);
  }
  void MoveWithinTree() {
    auto& frame = AnyFrame();
    const auto hosts = Hosts(frame);
    if (hosts.empty()) return;
    const int node = hosts[Up(static_cast<int>(hosts.size()))].second, under = frame.ParentOf(node);
    std::erase(frame.nodes.at(under).child_ids, node);
    frame.nodes.at(under == kRoot ? kArea : kRoot).child_ids.push_back(node);
    // AXTreeSerializer clears the closest node above both places, here the root.
    auto update = frame.Part(kRoot);
    update.node_id_to_clear = kRoot;
    Send(frame, std::move(update));
  }

  std::mt19937 random_;
  TreeStream& sender_;
  TreeStream& reference_;
  std::map<ui::AXTreeID, Frame> frames_;
  std::set<ui::AXTreeID> described_;
  uint64_t next_ = 2;
  bool ready_ = true;
  double scale_ = 1;
};
// AXTree creates new nodes in no particular order, so two streams number them
// differently. A number still has to mean the same node for as long as a page lives.
class Numbers {
 public:
  // |got| with the numbers of |wanted|. A number that meant another node is no match.
  base::ListValue AsIn(const base::ListValue& wanted, base::ListValue got) {
    for (size_t i = 0; i < std::min(wanted.size(), got.size()); ++i) {
      const auto& tree = wanted[i].GetDict();
      const auto name = *tree.FindString("id") + "/" + *tree.FindString("generation");
      const auto& there = *tree.FindList("nodes");
      auto& here = *got[i].GetDict().FindList("nodes");
      for (size_t j = 0; j < std::min(there.size(), here.size()); ++j) {
        const auto theirs = *there[j].GetDict().FindString("generation");
        const auto ours = *here[j].GetDict().FindString("generation");
        const bool same = theirs_.try_emplace({name, ours}, theirs).first->second == theirs &&
                          ours_.try_emplace({name, theirs}, ours).first->second == ours;
        here[j].GetDict().Set("generation", same ? theirs : "of another node");
      }
    }
    return got;
  }

 private:
  std::map<std::pair<std::string, std::string>, std::string> theirs_, ours_;
};
// The app: it takes what is delivered, as the documentation tells it to.
class App {
 public:
  void Take(const base::DictValue& delivery) {
    if (*delivery.FindBool("snapshot")) trees_.clear();
    if (const auto* removed = delivery.FindList("removed"))
      for (const auto& id : *removed) EXPECT_TRUE(trees_.erase(id.GetString())) << "it never had this tree";
    for (const auto& item : *delivery.FindList("trees")) {
      const auto& tree = item.GetDict();
      const auto id = *tree.FindString("id");
      if (tree.contains("partial")) TakePartial(tree, trees_.at(id));
      else trees_.insert_or_assign(id, tree.Clone());
    }
  }
  base::ListValue Trees() const {
    base::ListValue trees;
    for (const auto& [id, tree] : trees_) trees.Append(tree.Clone());
    return trees;
  }

 private:
  static void TakePartial(const base::DictValue& tree, base::DictValue& copy) {
    EXPECT_EQ(*copy.FindString("generation"), *tree.FindString("generation"));
    std::map<int, base::DictValue> elements;
    for (const auto& node : *copy.FindList("nodes")) elements.emplace(*node.GetDict().FindInt("id"), node.GetDict().Clone());
    for (const auto& id : *tree.FindList("removed_nodes")) EXPECT_TRUE(elements.erase(id.GetInt())) << "it never had this element";
    for (const auto& node : *tree.FindList("nodes")) elements.insert_or_assign(*node.GetDict().FindInt("id"), node.GetDict().Clone());
    const auto& moved = *tree.FindList("moved");
    for (size_t i = 0; i < moved.size(); i += 5) {
      base::ListValue bounds;
      for (size_t j = 1; j <= 4; ++j) bounds.Append(moved[i + j].Clone());
      elements.at(moved[i].GetInt()).Set("bounds", std::move(bounds));
    }
    copy = tree.Clone();
    for (const char* field : {"partial", "removed_nodes", "moved"}) copy.Remove(field);
    // In the order of a whole tree, to compare them. What hangs nowhere is missing then.
    base::ListValue nodes;
    std::vector<int> work{*copy.FindInt("root")};
    while (!work.empty()) {
      const auto& node = elements.at(work.back()); work.pop_back();
      for (const auto& child : *node.FindList("children")) work.push_back(child.GetInt());
      nodes.Append(node.Clone());
    }
    EXPECT_EQ(elements.size(), nodes.size());
    copy.Set("nodes", std::move(nodes));
  }
  std::map<std::string, base::DictValue> trees_;
};
struct Totals { size_t updates = 0, listed = 0, held = 0, refused = 0, sent = 0, elements = 0, joined = 0; };
void DeltasSayTheSameAsSnapshots(unsigned seed, Totals& totals) {
  TreeStream sender, reference;
  RandomPage page(seed, sender, reference);
  Model app;
  Numbers numbers;
  // Two kinds of app, and one of each that does not take every update.
  Projection projection, for_changes, for_slow_changes;
  for_changes.GivePartialTrees(); for_slow_changes.GivePartialTrees();
  App slow, changes, slow_changes;
  uint64_t sequence = 0;
  for (int step = 0; step < 60; ++step) {
    SCOPED_TRACE(testing::Message() << "step " << step);
    for (int change = seed % 3; change >= 0; --change) page.Step();
    // The app asks for everything after it could not use an update.
    const bool whole = !app.ready();
    auto update = whole ? sender.Snapshot(page.scale(), page.ready()) : sender.Delta(page.scale(), page.ready());
    ++totals.updates; totals.listed += update.FindList("trees")->size(); totals.held += page.size();
    update = Framed(std::move(update), ++sequence, whole);
    Model fresh;
    const auto everything = Framed(reference.Snapshot(page.scale(), page.ready()), sequence, true);
    const auto expected = fresh.Apply(everything);
    ASSERT_EQ(expected, app.Apply(update));
    for (auto* each : {&projection, &for_changes, &for_slow_changes}) each->Receive(update);
    if (expected != Model::Result::kApplied) { ++totals.refused; continue; }
    for (const auto& tree : *update.FindList("trees")) totals.sent += tree.GetDict().FindList("nodes")->size();
    for (const auto& tree : *everything.FindList("trees")) totals.elements += tree.GetDict().FindList("nodes")->size();
    const auto wanted = fresh.Snapshot(everything);
    const auto& trees = *wanted.FindList("trees");
    auto got = app.Snapshot(everything);
    got.Set("trees", numbers.AsIn(trees, got.FindList("trees")->Clone()));
    ASSERT_EQ(wanted, got);
    changes.Take(*for_changes.Take());
    ASSERT_EQ(trees, numbers.AsIn(trees, changes.Trees()));
    if ((seed + step) % 3) continue;
    const auto joined = for_slow_changes.Take();
    ASSERT_TRUE(joined);
    // A slow app does not get everything because it is slow.
    if (step >= 3 && joined->contains("coalesced_updates")) {
      EXPECT_FALSE(*joined->FindBool("snapshot")); ++totals.joined;
    }
    slow_changes.Take(*joined);
    ASSERT_EQ(trees, numbers.AsIn(trees, slow_changes.Trees()));
    const auto delivery = projection.Take();
    ASSERT_TRUE(delivery);
    slow.Take(*delivery);
    ASSERT_EQ(trees, numbers.AsIn(trees, slow.Trees()));
  }
}
TEST_F(GuestAccessibilityUpdate, TheAppsModelKeepsWhatADeltaDoesNotName) {
  Model app;
  const auto first = Framed(trees_.Snapshot(), 1, true);
  ASSERT_EQ(Model::Result::kApplied, app.Apply(first));
  const auto tree = [&](uint64_t number) { return app.Delta(first, {Id(number).ToString()}); };
  const auto main = tree(1), last = tree(3);
  Rename(trees_, last_, kText, "last");
  ASSERT_EQ(Model::Result::kApplied, app.Apply(Framed(trees_.Delta(), 2, false)));
  EXPECT_EQ(main, tree(1));
  EXPECT_NE(last, tree(3));
}
TEST_F(GuestAccessibilityUpdate, AChangedTreeCannotContradictOneThatStays) {
  Model app;
  ASSERT_EQ(Model::Result::kApplied, app.Apply(Framed(trees_.Snapshot(), 1, true)));
  // The main frame takes the last frame, too, which still is in the middle one.
  main_.AddHost(kArea, last_.id, gfx::RectF(0, 0, 10, 10));
  ASSERT_TRUE(trees_.Update(main_.Whole()));
  const auto update = trees_.Delta();
  EXPECT_EQ(Names({1}), Trees(update));
  EXPECT_EQ(Model::Result::kResync, app.Apply(Framed(update.Clone(), 2, false)));
  EXPECT_FALSE(app.ready());
}
// The heart of partial updates. Every seed is another page; a failure names it, and
// ALLOY_AX_SEED=<seed> runs that page alone.
TEST(GuestAccessibilityUpdates, DeltasSayTheSameAsSnapshotsForRandomPages) {
  Totals totals;
  const char* chosen = std::getenv("ALLOY_AX_SEED");
  const unsigned first = chosen ? std::strtoul(chosen, nullptr, 10) : 1, count = chosen ? 1 : 400;
  for (unsigned done = 0; done < count; ++done) {
    const unsigned seed = first + done;
    SCOPED_TRACE(testing::Message() << "ALLOY_AX_SEED=" << seed);
    DeltasSayTheSameAsSnapshots(seed, totals);
    if (HasFatalFailure()) break;
  }
  std::printf("GUEST_AX_RANDOM %u seeds from %u: %zu updates listed %zu trees of %zu, %zu elements of %zu, %zu joined, %zu updates not usable\n",
              count, first, totals.updates, totals.listed, totals.held, totals.sent, totals.elements, totals.joined, totals.refused);
  if (chosen) return;
  // It has to be a test of partial updates that the app can use.
  EXPECT_LT(totals.listed * 2, totals.held);
  EXPECT_LT(totals.sent * 4, totals.elements);
  EXPECT_GT(totals.joined * 5, totals.updates);
  EXPECT_LT(totals.refused * 10, totals.updates);
}
}  // namespace
}  // namespace alloy::guest::accessibility
