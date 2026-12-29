// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/action_order.h"

#include <utility>

#include "base/functional/bind.h"

namespace alloy::guest {
void ActionOrder::Dispatch(Route route, std::function<void()> action) {
  waiting_.push_back({std::move(route), std::move(action)});
  Run();
}

void ActionOrder::Sent(const ActionRoute& route) { unsettled_[route] = ++uses_; }

void ActionOrder::DropWaiting() {
  waiting_.clear();
  settling_ = 0;
  question_ = {};
}

void ActionOrder::Reset() {
  DropWaiting();
  unsettled_.clear();
}

void ActionOrder::Run() {
  // An action sent from inside another one waits until that one has left.
  if (running_ || settling_) return;
  const auto self = shared_from_this();
  running_ = true;
  while (!settling_ && !waiting_.empty()) {
    const auto route = waiting_.front().route();
    if (SettleBefore(route)) continue;
    auto action = std::move(waiting_.front().action);
    waiting_.pop_front();
    Sent(route);
    action();
  }
  running_ = false;
}

bool ActionOrder::SettleBefore(const ActionRoute& route) {
  auto earlier = unsettled_.begin();
  while (earlier != unsettled_.end() && earlier->first == route) ++earlier;
  if (earlier == unsettled_.end()) return false;
  const auto [settled, use] = *earlier;
  const uint64_t attempt = settling_ = ++attempts_;
  auto question = settle_(settled, route, [weak = weak_from_this(), settled, use, attempt] {
    const auto self = weak.lock();
    if (!self || self->settling_ != attempt) return;
    self->settling_ = 0;
    self->question_ = {};
    // Work sent there meanwhile is not covered by this answer.
    const auto found = self->unsettled_.find(settled);
    if (found != self->unsettled_.end() && found->second == use) self->unsettled_.erase(found);
    self->Run();
  });
  if (settling_ == attempt) question_ = std::move(question);  // Not answered at once.
  return true;
}

std::function<void()> UnansweredActions::Sent(const std::string& target) {
  ++(*targets_)[target].open;
  auto done = std::make_shared<bool>(false);
  return [weak = std::weak_ptr<Targets>(targets_), target, done] {
    if (std::exchange(*done, true)) return;
    const auto targets = weak.lock();
    if (!targets) return;
    const auto found = targets->find(target);
    if (found == targets->end() || --found->second.open) return;
    const auto waiting = std::move(found->second.waiting);
    targets->erase(found);
    for (const auto& [question, answered] : waiting) answered();
  };
}

Question UnansweredActions::WhenAnswered(const std::string& target, std::function<void()> answered) {
  const auto found = targets_->find(target);
  if (found == targets_->end()) { answered(); return {}; }
  const uint64_t question = ++questions_;
  found->second.waiting.emplace(question, std::move(answered));
  return Question(base::BindOnce([](std::weak_ptr<Targets> weak, const std::string& target, uint64_t question) {
    const auto targets = weak.lock();
    if (!targets) return;
    if (const auto found = targets->find(target); found != targets->end()) found->second.waiting.erase(question);
  }, std::weak_ptr<Targets>(targets_), target, question));
}

void UnansweredActions::Reset() {
  // Answers still to come belong to the old map and find nothing to do.
  const auto gone = std::exchange(targets_, std::make_shared<Targets>());
  for (auto& [name, target] : *gone)
    for (const auto& [question, answered] : std::exchange(target.waiting, {})) answered();
}
}  // namespace alloy::guest
