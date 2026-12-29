// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_GUEST_SESSION_ACTION_ORDER_H_
#define BRAVE_ALLOY_GUEST_SESSION_ACTION_ORDER_H_

#include <compare>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "base/functional/callback_helpers.h"

namespace alloy::guest {
// A message pipe to the page that keeps its own order, and only its own.
struct ActionRoute {
  enum class Way { kInput, kElement, kEdit };
  Way way = Way::kInput;
  std::string target;  // The tree, the frame or the part of the input.
  auto operator<=>(const ActionRoute&) const = default;
};

// The parts of the input. A pointer, wheel or touch event can wait in the browser
// for the widget it hits; keys and text never do, and could get ahead of it.
inline std::string InputPart(bool pointer) { return pointer ? "pointer" : "keys"; }

// Whether the page itself has to handle earlier input before |next| leaves. One
// widget keeps the order of all input that has left the browser. |queued|: a
// wheel or touch event still waits there for the page to answer the one before.
inline bool PageMustHandleInput(const ActionRoute& next, size_t widgets, bool queued) {
  return next.way != ActionRoute::Way::kInput || widgets > 1 || queued;
}

// A question to the page that has no answer yet. It belongs to whoever asked:
// when this goes, so does everything that waits for the answer.
using Question = base::ScopedClosureRunner;

// One per view: the page gets the view's actions in the order they were given.
// An action that takes the same route as the one before leaves at once. One
// that takes another route waits until the page has handled the earlier one.
// It knows routes, not features, and never what became of an action.
class ActionOrder : public std::enable_shared_from_this<ActionOrder> {
 public:
  // Runs |settled| once nothing sent on |route| can come after an action on
  // |next|, or the route is gone. It may do so at once. |settled| must go
  // together with the question.
  using Settle = std::function<Question(const ActionRoute& route, const ActionRoute& next,
                                        std::function<void()> settled)>;
  // Asked when it is the action's turn, because an earlier action can change it.
  using Route = std::function<ActionRoute()>;

  explicit ActionOrder(Settle settle) : settle_(std::move(settle)) {}
  ActionOrder(const ActionOrder&) = delete;
  ActionOrder& operator=(const ActionOrder&) = delete;

  void Dispatch(Route route, std::function<void()> action);
  // Something was sent on |route| outside this order. Later actions follow it.
  void Sent(const ActionRoute& route);
  // The waiting actions are void. The page is still the same, so what it was sent
  // before still counts. The question under way was asked for a void action: its
  // answer says nothing about another one.
  void DropWaiting();
  // The page is gone, and with it every route to it.
  void Reset();

 private:
  struct Waiting {
    Route route;
    std::function<void()> action;
  };
  void Run();
  // Starts to settle one route other than |route|. False if there is none.
  bool SettleBefore(const ActionRoute& route);

  const Settle settle_;
  std::deque<Waiting> waiting_;
  // The last use of every route that may still have work the page has not seen.
  std::map<ActionRoute, uint64_t> unsettled_;
  uint64_t uses_ = 0;
  uint64_t settling_ = 0;  // Zero, or the attempt that is under way.
  Question question_;  // What that attempt asked.
  uint64_t attempts_ = 0;
  bool running_ = false;
};

// How a feature hands an action to its view's order. |target| is what the
// feature knows about the way: the kind of input, or the tree of an element.
using InOrder = std::function<void(const std::string& target, std::function<void()> action)>;

// Counts the actions of a route that have not been answered by the page.
class UnansweredActions {
 public:
  // An action leaves for |target|; the result must run when the page answers or
  // its pipe closes. It is safe to run late or twice.
  std::function<void()> Sent(const std::string& target);
  // Runs |answered| when no action for |target| is open, possibly at once.
  [[nodiscard]] Question WhenAnswered(const std::string& target, std::function<void()> answered);
  // Every pipe is gone: nothing will be answered any more.
  void Reset();

 private:
  struct Target {
    uint64_t open = 0;
    std::map<uint64_t, std::function<void()>> waiting;
  };
  using Targets = std::map<std::string, Target>;
  std::shared_ptr<Targets> targets_ = std::make_shared<Targets>();
  uint64_t questions_ = 0;
};
}  // namespace alloy::guest
#endif  // BRAVE_ALLOY_GUEST_SESSION_ACTION_ORDER_H_
