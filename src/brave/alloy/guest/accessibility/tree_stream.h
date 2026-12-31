// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_TREE_STREAM_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_TREE_STREAM_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "base/values.h"
#include "brave/alloy/guest/accessibility/element.h"
#include "ui/accessibility/ax_tree.h"
#include "ui/accessibility/ax_tree_observer.h"
#include "ui/accessibility/ax_updates_and_events.h"
#include "ui/accessibility/ax_location_and_scroll_updates.h"
#include "ui/gfx/geometry/point.h"
#include "ui/gfx/geometry/rect_f.h"
#include "ui/gfx/geometry/transform.h"

namespace alloy::guest::accessibility {
// AXTreeID::FromString CHECKs malformed nonempty input on this pin. Public
// action input must use this non-fatal token parser before native dispatch.
std::optional<ui::AXTreeID> ParseTreeId(const std::string& text);
// Everything outside a frame's tree that decides where the tree lies in the root
// frame: what AXTree reads on the way from its host to the root. Equal values give
// equal bounds, so nothing has to be computed to see that a frame did not move.
struct Placement {
  struct Node {
    int parent = 0, container = 0;
    gfx::RectF bounds;
    std::optional<gfx::Transform> transform;
    std::optional<gfx::Point> scroll;
    bool operator==(const Node&) const = default;
  };
  struct Host {
    ui::AXTreeID tree;
    int node = 0;
    std::map<int, Node> around;  // Each node that the bounds of the host can depend on.
    bool operator==(const Host&) const = default;
  };
  bool reaches_root = false;  // False: the bounds are not available.
  std::vector<Host> hosts;    // Nearest first.
  bool operator==(const Placement&) const = default;
};
// Native trees only. No platform manager, AT-SPI object or retained event
// history. Node incarnations survive data changes but never deletion/reuse.
class TreeStream {
 public:
  TreeStream();
  ~TreeStream();
  bool Update(const ui::AXUpdatesAndEvents& update);
  // The browser reports a new focus or child frame with tree data and no nodes,
  // also while the tree is still to come. That is no misfit, and the tree will
  // bring the same data.
  bool IsEarly(const ui::AXUpdatesAndEvents& update) const;
  // Whether it comes from the page.
  static bool HasNodes(const ui::AXUpdatesAndEvents& update);
  bool Location(const ui::AXTreeID& id, const ui::AXLocationAndScrollUpdates& update);
  void Remove(const ui::AXTreeID& id);
  void Prune(const std::function<bool(const ui::AXTreeID&)>& owns);
  void Clear();
  const ui::AXTree* Find(const ui::AXTreeID& id) const;
  const ui::AXNode* Resolve(const std::string& id, uint64_t tree_generation,
                            int node, uint64_t node_generation) const;
  // The generation of the tree and of the node, if it is there.
  std::optional<std::pair<uint64_t, uint64_t>> Incarnation(const ui::AXTreeID& id, int node) const;
  // Bounds are root-frame-relative DIP, including scroll and frame transforms.
  std::optional<gfx::RectF> Bounds(const ui::AXTreeID& id, int node) const;
  // Where the tree of a frame lies. Unlike its bounds, this knows nothing of the
  // tree itself.
  Placement PlacementOf(const ui::AXTreeID& id) const;
  // Both name what the receiver has to know and assume that it gets it. A snapshot
  // is everything. A delta is the difference to the last one of either kind: every
  // tree that is gone, and each tree whose content or placement changed. That tree is
  // partial: it has the elements that changed, compared as they were sent, whatever
  // changed them. A new tree is whole, and one whose bounds become available or not.
  // This avoids exposing Chromium's mutation algorithm.
  base::DictValue Snapshot(double pixel_scale = 1, bool bounds_ready = true);
  base::DictValue Delta(double pixel_scale = 1, bool bounds_ready = true);
 private:
  struct Host { const ui::AXTree* tree; const ui::AXNode* node; };
  // What the receiver has of a tree. That of its elements is in Element.
  struct Sent {
    Placement placement;
    bool bounds_available = false;
  };
  // What is known of an element besides Chromium's data. It goes with the element.
  struct Element {
    uint64_t generation;
    std::optional<Print> sent;  // As the receiver has it, if it does.
  };
  struct Tree final : ui::AXTreeObserver {
    explicit Tree(uint64_t generation);
    ~Tree() override;
    void OnNodeWillBeDeleted(ui::AXTree*, ui::AXNode* node) override;
    void OnNodeCreated(ui::AXTree*, ui::AXNode* node) override;
    ui::AXTree value;
    const uint64_t generation;
    uint64_t next_node = 1;
    std::unordered_map<int, Element> elements;
    std::vector<int> gone;  // The receiver had them. Others can have their numbers now.
    bool changed = false;  // Since the tree was last sent.
    std::optional<Sent> sent;
  };
  // The hosts from a tree to the root frame, nearest first. Nothing if a frame on
  // the way is not known or has no single host.
  std::optional<std::vector<Host>> HostsOf(const ui::AXTreeID& id) const;
  static std::optional<gfx::RectF> BoundsIn(const ui::AXTree& tree, const ui::AXNode& node,
                                            const std::optional<std::vector<Host>>& hosts);
  // The trees that the receiver does not have as they are now, or all.
  base::ListValue Send(bool all, double pixel_scale, bool bounds_ready);
  // Whole, or the difference to |tree.sent|, and notes there what it sends.
  base::DictValue Serialize(const ui::AXTreeID& id, Tree& tree, bool whole,
                             double pixel_scale, bool bounds_ready);
  std::map<ui::AXTreeID, std::unique_ptr<Tree>> trees_;
  uint64_t next_tree_ = 1;
  // What the receiver has.
  std::set<ui::AXTreeID> sent_;
  double sent_scale_ = 0;
  bool sent_bounds_ready_ = false;
  Printer printer_;
};
}  // namespace alloy::guest::accessibility
#endif
