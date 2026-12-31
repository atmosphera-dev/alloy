// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_ACCESSIBILITY_PENDING_EVENTS_H_
#define BRAVE_ALLOY_GUEST_ACCESSIBILITY_PENDING_EVENTS_H_

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include "base/values.h"
#include "ui/accessibility/ax_event.h"
#include "ui/accessibility/ax_tree_id.h"

namespace alloy::guest::accessibility {
// The events of a page that wait for the next update, oldest first. They are live, not
// history: of the same event only the last one stays, and none of an element that is gone.
class PendingEvents {
 public:
  // Which tree and which element that is now, or nothing. Chromium uses numbers again.
  using Identity = std::optional<std::pair<uint64_t, uint64_t>>;
  using Alive = std::function<Identity(const ui::AXTreeID& tree, int node)>;
  PendingEvents();
  ~PendingEvents();
  void Add(const ui::AXTreeID& tree, const ui::AXEvent& event, const Alive& alive);
  // All that wait, as they are sent. None waits after it.
  base::ListValue Take(const Alive& alive);
  void Clear();
  size_t size() const { return events_.size(); }

 private:
  struct Event { ui::AXTreeID tree; ui::AXEvent event; Identity identity; };
  // Tree, node, kind and action request.
  using Key = std::tuple<ui::AXTreeID, int, int, int>;
  static Key KeyOf(const Event& event);
  void Forget(const Alive& alive);
  uint64_t next_ = 0;
  std::map<uint64_t, Event> events_;  // In the order in which they came.
  std::map<Key, uint64_t> last_;
  size_t enough_ = 256;  // Look for gone elements when there are so many.
};
}  // namespace alloy::guest::accessibility
#endif
