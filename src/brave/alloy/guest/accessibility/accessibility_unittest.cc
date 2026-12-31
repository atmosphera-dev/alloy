// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/tree_stream.h"
#include "brave/alloy/guest/accessibility/asked_frames.h"
#include "brave/alloy/guest/accessibility/pending_events.h"
#include "brave/alloy/guest/accessibility/update_gate.h"
#include "brave/alloy/guest/accessibility/model.h"
#include "brave/alloy/guest/accessibility/ax_actions.h"
#include "brave/alloy/guest/protocol/session.h"
#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "base/dcheck_is_on.h"
#include "base/strings/string_number_conversions.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "ui/accessibility/ax_node_data.h"
namespace alloy::guest::accessibility {
namespace {
ui::AXUpdatesAndEvents Initial(ui::AXTreeID id) {
  ui::AXUpdatesAndEvents result;
  result.ax_tree_id = id;
  ui::AXTreeUpdate update;
  update.root_id = 1; update.has_tree_data = true;
  update.tree_data.tree_id = id; update.tree_data.loaded = true;
  ui::AXNodeData root, button;
  root.id = 1; root.role = ax::mojom::Role::kRootWebArea; root.child_ids = {2};
  button.id = 2; button.role = ax::mojom::Role::kButton;
  button.AddStringAttribute(ax::mojom::StringAttribute::kName, "Native button");
  button.relative_bounds.bounds = gfx::RectF(10, 20, 100, 30);
  update.nodes.push_back(root); update.nodes.push_back(button);
  result.updates.push_back(std::move(update));
  return result;
}
base::DictValue Message(TreeStream& trees, int sequence, bool snapshot) {
  auto update = trees.Snapshot();
  update.Set("sequence", std::to_string(sequence)); update.Set("snapshot", snapshot);
  update.Set("document", "1"); update.Set("geometry", "2"); update.Set("capture_us", "30");
  update.Set("root_tree", std::string(*(*update.FindList("trees"))[0].GetDict().FindString("id")));
  update.Set("view_focused", true);
  update.Set("scale", 1.5); update.Set("events", base::ListValue());
  return update;
}
uint64_t NodeGeneration(TreeStream& trees, int id) {
  auto snapshot = trees.Snapshot();
  for (const auto& item : *(*snapshot.FindList("trees"))[0].GetDict().FindList("nodes")) {
    if (item.GetDict().FindInt("id") == id) {
      uint64_t generation = 0;
      EXPECT_TRUE(base::StringToUint64(*item.GetDict().FindString("generation"), &generation));
      return generation;
    }
  }
  return 0;
}
TEST(GuestAccessibility, SnapshotPreservesNativeSemanticsAndBounds) {
  TreeStream trees;
  auto id = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(id)));
  auto message = Message(trees, 1, true);
  Model client;
  EXPECT_EQ(client.Apply(message), Model::Result::kApplied);
  const auto& tree = (*message.FindList("trees"))[0].GetDict();
  EXPECT_EQ(*tree.FindString("id"), id.ToString());
  const auto& node = (*tree.FindList("nodes"))[1].GetDict();
  EXPECT_EQ(*node.FindString("name"), "Native button");
  EXPECT_EQ(trees.Bounds(id, 2), gfx::RectF(10, 20, 100, 30));
  EXPECT_NE(trees.Resolve(id.ToString(), 1, 2, NodeGeneration(trees, 2)), nullptr);
}
TEST(GuestAccessibility, DeletedNodeCannotActOnReusedNumericId) {
  TreeStream trees;
  auto id = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(id)));
  const auto original = NodeGeneration(trees, 2);
  ui::AXUpdatesAndEvents change;
  change.ax_tree_id = id;
  ui::AXTreeUpdate remove;
  ui::AXNodeData root;
  root.id = 1; root.role = ax::mojom::Role::kRootWebArea;
  remove.nodes.push_back(root); change.updates.push_back(remove);
  ASSERT_TRUE(trees.Update(change));
  ASSERT_TRUE(trees.Update(Initial(id)));
  EXPECT_EQ(trees.Resolve(id.ToString(), 1, 2, original), nullptr);
  EXPECT_NE(original, NodeGeneration(trees, 2));
  EXPECT_NE(trees.Resolve(id.ToString(), 1, 2, NodeGeneration(trees, 2)), nullptr);
}
// A renderer can send a partial update against a tree that is no longer held
// here. That is an answer to work with, never the end of the guest browser.
TEST(GuestAccessibility, PartialUpdateIsRefusedAndTheNextWholeTreeIsTaken) {
#if DCHECK_IS_ON()
  GTEST_SKIP() << "An AXTree error stays fatal in a build with DCHECKs.";
#endif
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  auto partial = Initial(id);
  partial.updates.front().nodes.pop_back();  // The root names a child that never comes.
  TreeStream trees;
  EXPECT_FALSE(trees.Update(partial));
  EXPECT_EQ(trees.Find(id), nullptr);
  ASSERT_TRUE(trees.Update(Initial(id)));
  EXPECT_FALSE(trees.Update(partial = [&] {  // The same against a tree that is held.
    auto change = Initial(id);
    change.updates.front().nodes.front().child_ids = {2, 3};
    change.updates.front().nodes.pop_back();
    return change;
  }()));
  EXPECT_EQ(trees.Find(id), nullptr);
  EXPECT_TRUE(trees.Update(Initial(id)));
}
TEST(GuestAccessibility, TreeDataAloneIsNoMisfitWhileTheTreeIsAwaited) {
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  // The browser reports a new focus like this, also when no tree has come yet.
  ui::AXUpdatesAndEvents focus;
  focus.ax_tree_id = id;
  focus.updates.resize(1);
  focus.updates.front().has_tree_data = true;
  focus.updates.front().tree_data.tree_id = id;
  focus.updates.front().tree_data.focus_id = 2;
  TreeStream trees;
  EXPECT_TRUE(trees.IsEarly(focus));
  // What a page sends has nodes. It must be the whole tree now.
  EXPECT_FALSE(trees.IsEarly(Initial(id)));
  ASSERT_TRUE(trees.Update(Initial(id)));
  EXPECT_FALSE(trees.IsEarly(focus));
  EXPECT_TRUE(trees.Update(focus));
  EXPECT_EQ(trees.Find(id)->data().focus_id, 2);
  trees.Clear();
  EXPECT_TRUE(trees.IsEarly(focus));
}
TEST(GuestAccessibility, OneUpdateIsOnItsWayAtATime) {
  UpdateGate gate;
  EXPECT_TRUE(gate.StartOver()); gate.Sent(1);
  for (int i = 0; i < 20; ++i) EXPECT_FALSE(gate.Changed());
  EXPECT_TRUE(gate.Taken(1)) << "what changed meanwhile was forgotten"; gate.Sent(2);
  EXPECT_FALSE(gate.Taken(2)) << "nothing has changed";
  EXPECT_TRUE(gate.Changed()); gate.Sent(3);
  EXPECT_FALSE(gate.Changed());
  EXPECT_FALSE(gate.Taken(2)) << "word of an earlier one";
  EXPECT_TRUE(gate.Taken(3));
}
TEST(GuestAccessibility, ANewStartDoesNotWaitAndNoLostWordStopsTheUpdates) {
  UpdateGate gate;
  EXPECT_TRUE(gate.Changed()); gate.Sent(1);
  EXPECT_TRUE(gate.StartOver()); gate.Sent(2);  // The word for 1 never comes, or late.
  EXPECT_FALSE(gate.Changed());
  EXPECT_FALSE(gate.Taken(1));
  EXPECT_TRUE(gate.Taken(2)); gate.Sent(3);
  EXPECT_FALSE(gate.Changed());
  EXPECT_TRUE(gate.Taken(0)) << "the app's side has lost track";
  gate.Sent(0);  // It could not be written, so nobody will take it.
  EXPECT_TRUE(gate.Changed());
}
TEST(GuestAccessibility, NothingLeavesWhilePaused) {
  UpdateGate gate;
  EXPECT_TRUE(gate.Changed()); gate.Sent(1);
  gate.Pause(); gate.Pause();
  EXPECT_FALSE(gate.Changed()); EXPECT_FALSE(gate.Taken(1));
  EXPECT_FALSE(gate.Changed()); EXPECT_FALSE(gate.StartOver()); EXPECT_FALSE(gate.Taken(0));
  gate.Resume();
  EXPECT_TRUE(gate.StartOver()); gate.Sent(2);
  // An update of before the pause does not hold up the snapshot after it.
  gate.Pause(); gate.Resume();
  EXPECT_TRUE(gate.StartOver());
}
TEST(GuestAccessibility, AnElementWithAUsedNumberHasAnotherIncarnation) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  EXPECT_FALSE(trees.Incarnation(id, 2));
  ASSERT_TRUE(trees.Update(Initial(id)));
  const auto before = trees.Incarnation(id, 2), root = trees.Incarnation(id, 1);
  ASSERT_TRUE(before); EXPECT_FALSE(trees.Incarnation(id, 3));
  auto without = Initial(id);
  without.updates.front().nodes.front().child_ids.clear(); without.updates.front().nodes.pop_back();
  ASSERT_TRUE(trees.Update(without)); EXPECT_FALSE(trees.Incarnation(id, 2));
  ASSERT_TRUE(trees.Update(Initial(id)));
  ASSERT_TRUE(trees.Incarnation(id, 2)); EXPECT_NE(before, trees.Incarnation(id, 2));
  EXPECT_EQ(root, trees.Incarnation(id, 1));
}
TEST(GuestAccessibility, EventsThatWaitAreJoined) {
  const auto page = ui::AXTreeID::CreateNewAXTreeID(), frame = ui::AXTreeID::CreateNewAXTreeID();
  const auto event = [](int node, ax::mojom::Event kind, int request = 0) {
    ui::AXEvent value; value.id = node; value.event_type = kind; value.action_request_id = request;
    return value;
  };
  std::set<int> gone;
  std::map<int, uint64_t> again;
  const PendingEvents::Alive alive = [&](const ui::AXTreeID&, int node) -> PendingEvents::Identity {
    if (gone.contains(node)) return std::nullopt;
    return std::pair<uint64_t, uint64_t>(1, 1 + again[node]);
  };
  PendingEvents events;
  using Kind = ax::mojom::Event;
  events.Add(page, event(1, Kind::kFocus), alive);
  events.Add(page, event(2, Kind::kFocus), alive);
  events.Add(page, event(3, Kind::kFocus), alive);
  events.Add(frame, event(1, Kind::kFocus), alive);
  events.Add(page, event(1, Kind::kFocus), alive);  // Again, and now the last one.
  events.Add(page, event(1, Kind::kClicked, 7), alive);
  events.Add(page, event(1, Kind::kClicked, 8), alive);
  gone = {3};
  const auto list = events.Take(alive);
  std::vector<std::string> seen;
  for (const auto& item : list) {
    const auto& value = item.GetDict();
    seen.push_back((*value.FindString("tree") == page.ToString() ? "page " : "frame ") +
        std::to_string(*value.FindInt("node")) + " " + *value.FindString("kind") + " " +
        std::to_string(*value.FindInt("action_request")));
  }
  EXPECT_EQ((std::vector<std::string>{"page 2 focus 0", "frame 1 focus 0", "page 1 focus 0",
                                      "page 1 clicked 7", "page 1 clicked 8"}), seen);
  EXPECT_TRUE(events.Take(alive).empty());
  // Another element that has got the number of one that is gone.
  events.Add(page, event(4, Kind::kClicked), alive); events.Add(page, event(5, Kind::kClicked), alive);
  again[4] = 1;
  const auto left = events.Take(alive);
  ASSERT_EQ(left.size(), 1u); EXPECT_EQ(left[0].GetDict().FindInt("node"), 5);
  // A page that makes and drops elements all the time does not fill the memory.
  for (int node = 10; node < 10000; ++node) {
    events.Add(page, event(node, Kind::kFocus), alive); gone.insert(node);
  }
  EXPECT_LE(events.size(), 256u);
}
// An app that asks again and again, and a frame that answers late or never.
TEST(GuestAccessibility, QuestionsToAFrameDoNotAddUp) {
  const auto hangs = ui::AXTreeID::CreateNewAXTreeID(), other = ui::AXTreeID::CreateNewAXTreeID();
  AskedFrames asked;
  EXPECT_TRUE(asked.Ask(hangs));
  EXPECT_TRUE(asked.Ask(other));
  EXPECT_FALSE(asked.Answered(other));  // It was asked once, so that was all.
  for (int i = 0; i < 20; ++i) EXPECT_FALSE(asked.Ask(hangs));
  EXPECT_TRUE(asked.Ask(other)) << "one frame waited for another one";
  EXPECT_TRUE(asked.Answered(hangs)) << "the answer can be older than the last question";
  EXPECT_TRUE(asked.Ask(hangs));
  EXPECT_FALSE(asked.Answered(hangs));
  EXPECT_FALSE(asked.Answered(hangs)) << "an update that nobody asked for";
  // A new question takes the place of all before it.
  EXPECT_TRUE(asked.Ask(hangs)); EXPECT_FALSE(asked.Ask(hangs));
  asked.Restart(hangs);
  EXPECT_FALSE(asked.Answered(hangs));
  // A frame that is gone is not waited for.
  EXPECT_TRUE(asked.Ask(hangs));
  asked.Prune([&](const ui::AXTreeID& frame) { return frame != hangs; });
  EXPECT_TRUE(asked.Ask(hangs));
}
TEST(GuestAccessibility, ManyQuestionsBecomeOneMore) {
  OpenQuestion question;
  EXPECT_TRUE(question.Ask());
  for (int i = 0; i < 20; ++i) EXPECT_FALSE(question.Ask());
  EXPECT_TRUE(question.Close());
  EXPECT_TRUE(question.Ask());
  EXPECT_FALSE(question.Close());
  EXPECT_FALSE(question.Close());
}
// The answer to a question clears the whole tree and builds it again. The app can still
// act on what it knows.
TEST(GuestAccessibility, AWholeTreeForATreeThatIsHeldKeepsItsElements) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(id)));
  const auto button = NodeGeneration(trees, 2);
  auto answer = Initial(id);
  answer.updates.front().node_id_to_clear = 1;
  EXPECT_TRUE(TreeStream::HasNodes(answer));
  ASSERT_TRUE(trees.Update(answer));
  EXPECT_NE(trees.Resolve(id.ToString(), 1, 2, button), nullptr);
  EXPECT_EQ(trees.Delta().FindList("trees")->size(), 1u) << "an answer without a change is an answer, too";
}
TEST(GuestAccessibility, TreeRetirementCannotResurrectOriginalGeneration) {
  TreeStream trees;
  auto id = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(id)));
  const auto original = NodeGeneration(trees, 2);
  trees.Clear(); ASSERT_TRUE(trees.Update(Initial(id)));
  EXPECT_EQ(trees.Resolve(id.ToString(), 1, 2, original), nullptr);
  EXPECT_NE(trees.Resolve(id.ToString(), 2, 2, NodeGeneration(trees, 2)), nullptr);
}
TEST(GuestAccessibility, DeltaGapRequiresFullResync) {
  TreeStream trees;
  ASSERT_TRUE(trees.Update(Initial(ui::AXTreeID::CreateNewAXTreeID())));
  Model client;
  EXPECT_EQ(client.Apply(Message(trees, 1, true)), Model::Result::kApplied);
  EXPECT_EQ(client.Apply(Message(trees, 3, false)), Model::Result::kResync);
  EXPECT_FALSE(client.ready());
  EXPECT_EQ(client.Apply(Message(trees, 4, false)), Model::Result::kResync);
  EXPECT_EQ(client.Apply(Message(trees, 5, true)), Model::Result::kApplied);
  EXPECT_TRUE(client.ready());
  EXPECT_EQ(client.Apply(Message(trees, 4, true)), Model::Result::kOld);
}
TEST(GuestAccessibility, InvalidRelationshipNeverPublishesPartialTree) {
  TreeStream trees;
  ASSERT_TRUE(trees.Update(Initial(ui::AXTreeID::CreateNewAXTreeID())));
  auto update = Message(trees, 1, true);
  auto& node = (*(*update.FindList("trees"))[0].GetDict().FindList("nodes"))[1].GetDict();
  node.FindList("children")->Append(1);
  Model client;
  EXPECT_EQ(client.Apply(update), Model::Result::kResync);
  EXPECT_FALSE(client.ready());
}
TEST(GuestAccessibility, DuplicateNativeChildIsRejected) {
  TreeStream trees;
  auto update = Initial(ui::AXTreeID::CreateNewAXTreeID());
  update.updates.front().nodes.front().child_ids.push_back(2);
  EXPECT_FALSE(trees.Update(update));
}
TEST(GuestAccessibility, NativeScrollMovesDescendantBounds) {
  TreeStream trees;
  auto id = ui::AXTreeID::CreateNewAXTreeID();
  auto initial = Initial(id);
  initial.updates.front().nodes.front().relative_bounds.bounds = gfx::RectF(0, 0, 1000, 1000);
  initial.updates.front().nodes[1].relative_bounds.offset_container_id = 1;
  ASSERT_TRUE(trees.Update(initial));
  ui::AXLocationAndScrollUpdates changes;
  changes.scroll_changes.emplace_back(1, 0, 10);
  ASSERT_TRUE(trees.Location(id, changes));
  ASSERT_TRUE(trees.Bounds(id, 2));
  EXPECT_EQ(trees.Bounds(id, 2)->y(), 10);
}
TEST(GuestAccessibility, GeneratedRendererIdsRemainSignedAcrossTreesAndActions) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  auto initial = Initial(id);
  const int generated = ui::kFirstGeneratedRendererNodeID;
  initial.updates[0].nodes[0].child_ids = {generated};
  initial.updates[0].nodes[1].id = generated;
  initial.updates[0].tree_data.focus_id = generated;
  ASSERT_TRUE(trees.Update(initial));
  Model model;
  EXPECT_EQ(model.Apply(Message(trees, 1, true)), Model::Result::kApplied);
  EXPECT_NE(trees.Resolve(id.ToString(), 1, generated, NodeGeneration(trees, generated)), nullptr);
  base::DictValue details;
  details.Set("tree", id.ToString()); details.Set("node", generated); details.Set("action", "default");
  auto action = ParseAction(details); ASSERT_TRUE(action);
  EXPECT_EQ(action->target_node_id, generated);
}
TEST(GuestAccessibility, LocationsMayPrecedeTheirInitialTreeOrNewNodes) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  ui::AXLocationAndScrollUpdates changes;
  changes.scroll_changes.emplace_back(100, 0, 10);
  EXPECT_TRUE(trees.Location(id, changes));
  ASSERT_TRUE(trees.Update(Initial(id)));
  EXPECT_TRUE(trees.Location(id, changes));
  EXPECT_NE(trees.Find(id), nullptr);
}
TEST(GuestAccessibility, NativePixelBoundsNormalizeOnceAndPendingGeometryIsUnavailable) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  auto initial = Initial(id);
  initial.updates[0].nodes[1].relative_bounds.bounds = gfx::RectF(60, 120, 270, 60);
  ASSERT_TRUE(trees.Update(initial));
  auto ready = trees.Snapshot(1.5, true);
  const auto& node = (*(*ready.FindList("trees"))[0].GetDict().FindList("nodes"))[1].GetDict();
  EXPECT_TRUE(*node.FindBool("bounds_available"));
  const auto& bounds = *node.FindList("bounds");
  EXPECT_DOUBLE_EQ(bounds[0].GetDouble(), 40); EXPECT_DOUBLE_EQ(bounds[1].GetDouble(), 80);
  EXPECT_DOUBLE_EQ(bounds[2].GetDouble(), 180); EXPECT_DOUBLE_EQ(bounds[3].GetDouble(), 40);
  auto pending = trees.Snapshot(1.5, false);
  EXPECT_FALSE(*(*(*pending.FindList("trees"))[0].GetDict().FindList("nodes"))[1].GetDict().FindBool("bounds_available"));
}
TEST(GuestAccessibility, ActionGrammarOnlyAdmitsTypedNativeOperations) {
  base::DictValue details;
  details.Set("tree", ui::AXTreeID::CreateNewAXTreeID().ToString()); details.Set("node", 2);
  details.Set("action", "default");
  ASSERT_TRUE(ParseAction(details));
  EXPECT_EQ(ParseAction(details)->action, ax::mojom::Action::kDoDefault);
  details.Set("action", "increment"); ASSERT_TRUE(ParseAction(details));
  EXPECT_EQ(ParseAction(details)->action, ax::mojom::Action::kIncrement);
  EXPECT_TRUE(IsActionKind("decrement")); EXPECT_TRUE(IsActionKind("scroll-forward"));
  details.Set("action", "javascript"); EXPECT_FALSE(ParseAction(details));
  details.Set("action", "selection"); details.Set("anchor", -1); details.Set("focus", 0);
  EXPECT_FALSE(ParseAction(details));
  details.Set("anchor", 0); EXPECT_TRUE(ParseAction(details));
}
TEST(GuestAccessibility, ScrollVisibleAsksForTheClosestEdge) {
  base::DictValue details;
  details.Set("tree", ui::AXTreeID::CreateNewAXTreeID().ToString()); details.Set("node", 2);
  details.Set("action", "scroll-visible");
  const auto action = ParseAction(details); ASSERT_TRUE(action);
  EXPECT_EQ(action->action, ax::mojom::Action::kScrollToMakeVisible);
  EXPECT_EQ(action->horizontal_scroll_alignment, ax::mojom::ScrollAlignment::kScrollAlignmentClosestEdge);
  EXPECT_EQ(action->vertical_scroll_alignment, ax::mojom::ScrollAlignment::kScrollAlignmentClosestEdge);
  EXPECT_EQ(action->scroll_behavior, ax::mojom::ScrollBehavior::kDoNotScrollIfVisible);
}
TEST(GuestAccessibility, MalformedTreeTokensNeverReachNativeCheckConstructors) {
  base::DictValue details;
  details.Set("tree", "not-a-native-token"); details.Set("node", 2); details.Set("action", "default");
  EXPECT_FALSE(ParseAction(details));
  EXPECT_FALSE(ParseTreeId("not-a-native-token"));
  TreeStream trees;
  EXPECT_EQ(trees.Resolve("not-a-native-token", 1, 2, 1), nullptr);
  auto update = Initial(ui::AXTreeID::CreateNewAXTreeID());
  update.updates[0].nodes[0].AddStringAttribute(ax::mojom::StringAttribute::kChildTreeId, "not-a-native-token");
  EXPECT_FALSE(trees.Update(update));
}
TEST(GuestAccessibility, MultipartForestIsNotLimitedToOneEnvelope) {
  UpdateParts parts;
  const std::string original(kMaxControlPayload + 100, 'x');
  std::string complete;
  size_t offset = 0;
  while (offset < original.size()) {
    auto part = original.substr(offset, ALLOY_GUEST_CONTROL_CHUNK_SIZE);
    auto result = parts.Add(1, original.size(), offset, part, &complete);
    offset += part.size();
    EXPECT_EQ(result, offset == original.size() ? UpdateParts::Result::kReady : UpdateParts::Result::kPending);
  }
  EXPECT_EQ(complete, original);
}
TEST(GuestAccessibility, MultipartGapAndWrongSizesRequestResync) {
  UpdateParts parts;
  std::string complete;
  EXPECT_EQ(parts.Add(1, 9, 0, "abc", &complete), UpdateParts::Result::kPending);
  EXPECT_EQ(parts.Add(1, 9, 6, "ghi", &complete), UpdateParts::Result::kResync);
  EXPECT_TRUE(complete.empty());
  EXPECT_EQ(parts.Add(2, 3, 0, "new", &complete), UpdateParts::Result::kReady);
  EXPECT_EQ(complete, "new");
  EXPECT_EQ(parts.Add(3, std::numeric_limits<uint64_t>::max(), 0, "x", &complete), UpdateParts::Result::kResync);
  EXPECT_EQ(parts.Add(4, 2, 0, "abc", &complete), UpdateParts::Result::kResync);
}
TEST(GuestAccessibility, CoalescedSnapshotIncludesUnchangedFrameTrees) {
  TreeStream trees;
  const auto first = ui::AXTreeID::CreateNewAXTreeID();
  const auto second = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(first))); ASSERT_TRUE(trees.Update(Initial(second)));
  Model model;
  ASSERT_EQ(model.Apply(Message(trees, 1, true)), Model::Result::kApplied);
  auto delta = Message(trees, 2, false);
  base::ListValue changed;
  for (const auto& tree : *delta.FindList("trees")) {
    if (tree.GetDict().FindString("id") && *tree.GetDict().FindString("id") == second.ToString()) {
      auto replacement = tree.GetDict().Clone();
      (*replacement.FindList("nodes"))[1].GetDict().Set("name", "changed");
      changed.Append(std::move(replacement));
    }
  }
  ASSERT_EQ(changed.size(), 1u);
  delta.Set("trees", std::move(changed));
  ASSERT_EQ(model.Apply(delta), Model::Result::kApplied);
  auto snapshot = model.Snapshot(delta);
  EXPECT_TRUE(*snapshot.FindBool("snapshot"));
  ASSERT_EQ(snapshot.FindList("trees")->size(), 2u);
  Model receiver;
  EXPECT_EQ(receiver.Apply(snapshot), Model::Result::kApplied);
}
TEST(GuestAccessibility, CrossFrameLinksCannotContradictNativeParentOwnership) {
  TreeStream trees;
  const auto id = ui::AXTreeID::CreateNewAXTreeID();
  ASSERT_TRUE(trees.Update(Initial(id)));
  auto message = Message(trees, 1, true);
  auto& root = (*(*message.FindList("trees"))[0].GetDict().FindList("nodes"))[0].GetDict();
  root.Set("child_tree", id.ToString());
  Model client;
  EXPECT_EQ(client.Apply(message), Model::Result::kResync);
  EXPECT_FALSE(client.ready());
  EXPECT_EQ(client.Apply(Message(trees, 2, true)), Model::Result::kApplied);
}
// Frame |number| of a page whose frames are nested, or a wrong claim about it.
base::DictValue NestedTree(int number, int parent, int child) {
  const auto name = [](int number) { return number < 0 ? std::string() : "tree-" + base::NumberToString(number); };
  base::DictValue node;
  node.Set("id", 1); node.Set("generation", "1"); node.Set("role", "rootWebArea");
  for (const char* text : {"name", "value", "description"}) node.Set(text, "");
  node.Set("child_tree", name(child)); node.Set("ignored", false); node.Set("bounds_available", false);
  for (const char* list : {"states", "actions", "children"}) node.Set(list, base::ListValue());
  node.Set("bounds", base::ListValue().Append(0).Append(0).Append(0).Append(0));
  node.Set("attributes", base::DictValue());
  base::DictValue tree;
  tree.Set("id", name(number)); tree.Set("generation", "1"); tree.Set("parent", name(parent));
  tree.Set("focused_tree", ""); tree.Set("loaded", true); tree.Set("root", 1); tree.Set("focus", 0);
  tree.Set("nodes", base::ListValue().Append(std::move(node)));
  return tree;
}
base::DictValue Forest(base::ListValue trees) {
  base::DictValue update;
  for (const char* counter : {"sequence", "document", "geometry", "capture_us"}) update.Set(counter, "1");
  update.Set("snapshot", true); update.Set("scale", 1.0); update.Set("root_tree", "tree-0");
  update.Set("view_focused", true); update.Set("events", base::ListValue());
  update.Set("trees", std::move(trees));
  return update;
}
TEST(GuestAccessibility, NestedFramesAreAcceptedAndAskedOnceEach) {
  constexpr int kDepth = 300;
  base::ListValue trees;
  std::vector<std::string> ids;
  std::map<std::string, std::string> parents;
  for (int i = 0; i < kDepth; ++i) {
    ids.push_back(base::NumberToString(i));
    if (i) parents[ids[i]] = ids[i - 1];
    trees.Append(NestedTree(i, i - 1, i + 1 < kDepth ? i + 1 : -1));
  }
  Model client;
  EXPECT_EQ(client.Apply(Forest(std::move(trees))), Model::Result::kApplied);
  size_t asked = 0;
  const auto parent = [&](const std::string& id) -> const std::string* {
    ++asked;
    const auto found = parents.find(id);
    return found == parents.end() ? nullptr : &found->second;
  };
  EXPECT_TRUE(AllParentsEnd(ids, parent));
  EXPECT_EQ(asked, ids.size());
  // The deepest first, where nothing is known yet.
  asked = 0;
  std::ranges::reverse(ids);
  EXPECT_TRUE(AllParentsEnd(ids, parent));
  EXPECT_EQ(asked, ids.size());
  // A circle far from where the way begins, and one of a single name.
  parents["0"] = "150";
  EXPECT_FALSE(AllParentsEnd(ids, parent));
  EXPECT_FALSE(AllParentsEnd({"299"}, parent));
  parents = {{"7", "7"}};
  EXPECT_FALSE(AllParentsEnd({"8", "7"}, parent));
  EXPECT_TRUE(AllParentsEnd({"8"}, parent));
  EXPECT_TRUE(AllParentsEnd({}, parent));
}
TEST(GuestAccessibility, FramesInACircleAreRefused) {
  for (const auto& [first, second] : {std::pair(0, 0), std::pair(1, 0)}) {
    SCOPED_TRACE(first);
    Model client;
    base::ListValue trees;
    trees.Append(NestedTree(0, first, -1)); trees.Append(NestedTree(1, second, -1));
    trees.Append(NestedTree(2, 1, -1));
    EXPECT_EQ(client.Apply(Forest(std::move(trees))), Model::Result::kResync);
    EXPECT_FALSE(client.ready());
  }
  // A parent that is not there is no circle: a frame can arrive before its page.
  Model client;
  base::ListValue trees;
  trees.Append(NestedTree(1, 0, -1)); trees.Append(NestedTree(2, 1, -1));
  EXPECT_EQ(client.Apply(Forest(std::move(trees))), Model::Result::kApplied);
}
}  // namespace
}  // namespace alloy::guest::accessibility
