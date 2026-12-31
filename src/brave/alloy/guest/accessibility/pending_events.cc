// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/accessibility/pending_events.h"
#include <algorithm>
#include <utility>
#include "ui/accessibility/ax_enum_util.h"
#include "ui/accessibility/ax_event_intent.h"

namespace alloy::guest::accessibility {
namespace {
base::DictValue Serialize(const ui::AXTreeID& tree, const ui::AXEvent& event) {
  base::DictValue notification;
  notification.Set("tree", tree.ToString()); notification.Set("node", event.id);
  notification.Set("kind", ui::ToString(event.event_type));
  notification.Set("action_request", event.action_request_id);
  notification.Set("from", ui::ToString(event.event_from));
  notification.Set("from_action", ui::ToString(event.event_from_action));
  base::ListValue intents;
  for (const auto& intent : event.event_intents) {
    base::DictValue details;
    details.Set("command", ui::ToString(intent.command));
    details.Set("input_type", ui::ToString(intent.input_event_type));
    details.Set("boundary", ui::ToString(intent.text_boundary));
    details.Set("direction", ui::ToString(intent.move_direction));
    intents.Append(std::move(details));
  }
  notification.Set("intents", std::move(intents));
  return notification;
}
}  // namespace
PendingEvents::PendingEvents() = default;
PendingEvents::~PendingEvents() = default;
PendingEvents::Key PendingEvents::KeyOf(const Event& event) {
  return {event.tree, event.event.id, static_cast<int>(event.event.event_type), event.event.action_request_id};
}
void PendingEvents::Add(const ui::AXTreeID& tree, const ui::AXEvent& event, const Alive& alive) {
  Event value{tree, event, alive(tree, event.id)};
  auto [last, first] = last_.try_emplace(KeyOf(value), next_);
  if (!first) events_.erase(std::exchange(last->second, next_));
  events_.emplace(next_++, std::move(value));
  if (events_.size() < enough_) return;
  Forget(alive);
  enough_ = std::max<size_t>(256, 2 * events_.size());
}
base::ListValue PendingEvents::Take(const Alive& alive) {
  Forget(alive);
  base::ListValue list;
  for (const auto& [order, event] : events_) list.Append(Serialize(event.tree, event.event));
  Clear();
  return list;
}
void PendingEvents::Clear() { events_.clear(); last_.clear(); enough_ = 256; }
void PendingEvents::Forget(const Alive& alive) {
  std::erase_if(events_, [&](const auto& item) {
    const auto now = alive(item.second.tree, item.second.event.id);
    if (now && now == item.second.identity) return false;
    last_.erase(KeyOf(item.second)); return true;
  });
}
}  // namespace alloy::guest::accessibility
