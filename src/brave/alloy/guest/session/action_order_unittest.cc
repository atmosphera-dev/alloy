// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/action_order.h"

#include <memory>
#include <tuple>
#include <utility>

#include "brave/alloy/guest/session/view_referee.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest {
namespace {
using Way = ActionRoute::Way;
const ActionRoute kInput{Way::kInput, ""};
const ActionRoute kButton{Way::kElement, "tree"};
const ActionRoute kEdit{Way::kEdit, "frame"};

class GuestActionOrder : public testing::Test {
 protected:
  void Send(const ActionRoute& route, const std::string& name) {
    order_->Dispatch([route] { return route; }, [this, name] { sent_.push_back(name); });
  }
  std::vector<std::string> Sent() { return std::exchange(sent_, {}); }
  std::vector<std::pair<ActionRoute, std::function<void()>>> asked_;
  std::vector<ActionRoute> next_;  // What each question was asked for.
  std::vector<std::string> sent_;
  std::shared_ptr<ActionOrder> order_ = std::make_shared<ActionOrder>(
      [this](const ActionRoute& route, const ActionRoute& next, std::function<void()> settled) {
        asked_.emplace_back(route, std::move(settled)); next_.push_back(next);
        return Question();
      });
};
using Names = std::vector<std::string>;

TEST_F(GuestActionOrder, OneRouteNeverWaitsAndCostsNoQuestion) {
  for (const char* name : {"key", "move", "key"}) Send(kInput, name);
  EXPECT_EQ((Names{"key", "move", "key"}), Sent());
  EXPECT_TRUE(asked_.empty());
}
TEST_F(GuestActionOrder, AnotherRouteWaitsUntilThePageHasHandledTheEarlierOne) {
  Send(kInput, "text"); Send(kButton, "press"); Send(kInput, "more text");
  EXPECT_EQ((Names{"text"}), Sent());
  ASSERT_EQ(1u, asked_.size());
  EXPECT_EQ(kInput, asked_[0].first);
  asked_[0].second();
  EXPECT_EQ((Names{"press"}), Sent());
  ASSERT_EQ(2u, asked_.size());
  EXPECT_EQ(kButton, asked_[1].first);
  asked_[1].second();
  EXPECT_EQ((Names{"more text"}), Sent());
  Send(kInput, "again");
  EXPECT_EQ((Names{"again"}), Sent());
  EXPECT_EQ(2u, asked_.size());
}
TEST_F(GuestActionOrder, ThreeRoutesInARowKeepTheirOrder) {
  Send(kInput, "click"); Send(kEdit, "select all"); Send(kButton, "press"); Send(kInput, "key");
  for (size_t turn = 0; turn < 3; ++turn) { ASSERT_EQ(turn + 1, asked_.size()); asked_[turn].second(); }
  EXPECT_EQ((Names{"click", "select all", "press", "key"}), Sent());
}
TEST_F(GuestActionOrder, OnlyTheCurrentAnswerCounts) {
  Send(kInput, "text"); Send(kButton, "press");
  const auto answer = asked_[0].second;
  answer(); answer();
  EXPECT_EQ((Names{"text", "press"}), Sent());
  Send(kInput, "more");
  answer();  // The answer to an older question settles nothing.
  EXPECT_TRUE(Sent().empty());
  asked_[1].second();
  EXPECT_EQ((Names{"more"}), Sent());
}
TEST_F(GuestActionOrder, AClosedPipeAnswersAtOnce) {
  std::vector<ActionRoute> asked;
  order_ = std::make_shared<ActionOrder>([&](const ActionRoute& route, const ActionRoute&, std::function<void()> settled) {
    asked.push_back(route); settled();
    return Question();
  });
  Send(kInput, "text"); Send(kButton, "press"); Send(kEdit, "copy");
  EXPECT_EQ((Names{"text", "press", "copy"}), Sent());
  EXPECT_EQ((std::vector{kInput, kButton}), asked);
}
TEST_F(GuestActionOrder, AnActionSentFromInsideAnotherFollowsIt) {
  order_->Dispatch([] { return kInput; }, [this] {
    Send(kInput, "inner");
    sent_.push_back("outer");
  });
  EXPECT_EQ((Names{"outer", "inner"}), Sent());
}
TEST_F(GuestActionOrder, TheRouteIsChosenWhenItsTurnComes) {
  // A click moves the focus; the edit that follows goes to the new frame.
  ActionRoute focused = kEdit;
  Send(kInput, "click");
  order_->Dispatch([&] { return focused; }, [this] { sent_.push_back("edit"); });
  focused = {Way::kEdit, "other frame"};
  asked_[0].second();
  EXPECT_EQ((Names{"click", "edit"}), Sent());
  Send(kButton, "press");
  ASSERT_EQ(2u, asked_.size());
  EXPECT_EQ("other frame", asked_[1].first.target);
}
TEST_F(GuestActionOrder, WorkSentOutsideTheOrderIsFollowedToo) {
  Send(kInput, "click");
  order_->Sent(kEdit);  // For example an edit that a menu chose.
  Send(kInput, "key");
  EXPECT_EQ((Names{"click"}), Sent());
  ASSERT_EQ(1u, asked_.size());
  EXPECT_EQ(kEdit, asked_[0].first);
  order_->Sent(kEdit);  // After the question, so its answer does not cover it.
  asked_[0].second();
  EXPECT_TRUE(Sent().empty());
  ASSERT_EQ(2u, asked_.size());
  asked_[1].second();
  EXPECT_EQ((Names{"key"}), Sent());
}
TEST_F(GuestActionOrder, DroppedActionsNeverLeaveButTheOldRouteStillCounts) {
  Send(kInput, "text"); Send(kButton, "void");
  order_->DropWaiting();
  Send(kButton, "press");
  EXPECT_EQ((Names{"text"}), Sent());
  ASSERT_EQ(2u, asked_.size());
  EXPECT_EQ(kInput, asked_[1].first);
  asked_[1].second();
  EXPECT_EQ((Names{"press"}), Sent());
}
// Input behind input needs less than an edit does: only that the first has left
// the browser. An answer to that question must not count for the edit.
TEST_F(GuestActionOrder, TheAnswerForADroppedActionCountsForNoOther) {
  const ActionRoute pointer{Way::kInput, InputPart(true)}, keys{Way::kInput, InputPart(false)};
  Send(pointer, "click"); Send(keys, "void");
  order_->DropWaiting();
  Send(kEdit, "copy");
  ASSERT_EQ(2u, asked_.size());
  EXPECT_EQ(pointer, asked_[1].first);
  EXPECT_EQ(kEdit, next_[1]);
  asked_[0].second();
  EXPECT_EQ((Names{"click"}), Sent());
  asked_[1].second();
  EXPECT_EQ((Names{"copy"}), Sent());
}
TEST_F(GuestActionOrder, TheQuestionForADroppedActionHoldsNothingUp) {
  Send(kInput, "text"); Send(kButton, "void");
  order_->DropWaiting();
  Send(kInput, "more text");
  EXPECT_EQ((Names{"text", "more text"}), Sent());
  asked_[0].second();
  EXPECT_TRUE(Sent().empty());
  Send(kButton, "press");
  ASSERT_EQ(2u, asked_.size());
  EXPECT_TRUE(Sent().empty());
}
TEST_F(GuestActionOrder, ANewPageOwesNothingToTheOldOne) {
  Send(kInput, "text"); Send(kButton, "void");
  order_->Reset();
  Send(kEdit, "new page");
  EXPECT_EQ((Names{"text", "new page"}), Sent());
  asked_[0].second();
  Send(kButton, "press");
  EXPECT_TRUE(Sent().empty());
  EXPECT_EQ(2u, asked_.size());
}
TEST_F(GuestActionOrder, AnswersAfterTheViewAreHarmless) {
  Send(kInput, "text"); Send(kButton, "void");
  order_.reset();
  asked_[0].second();
  EXPECT_EQ((Names{"text"}), Sent());
}
TEST_F(GuestActionOrder, OnlySomeInputHasToBeHandledByThePageFirst) {
  const ActionRoute keys{Way::kInput, InputPart(false)}, pointer{Way::kInput, InputPart(true)};
  EXPECT_NE(keys, pointer);
  // Typing after a click in a simple page costs no question to the page.
  EXPECT_FALSE(PageMustHandleInput(keys, 1, false));
  EXPECT_FALSE(PageMustHandleInput(pointer, 1, false));
  // The click can move the focus to another widget, which the key has to follow.
  EXPECT_TRUE(PageMustHandleInput(keys, 2, false));
  // Wheel events leave one by one, each when the page has answered the last.
  EXPECT_TRUE(PageMustHandleInput(keys, 1, true));
  EXPECT_TRUE(PageMustHandleInput(kButton, 1, false));
  EXPECT_TRUE(PageMustHandleInput(kEdit, 1, false));
}
// The referee ends a waiting action; the order must not send it afterwards.
TEST_F(GuestActionOrder, AWaitingActionOfAnOldGeometryIsRetiredOnceAndNeverSent) {
  const Owner owner{1, 2, 3, 4};
  for (bool navigate : {false, true}) {
    order_->Reset(); asked_.clear(); sent_.clear();
    ViewReferee referee(owner.view);
    std::vector<ViewReferee::Outcome> outcomes;
    const auto ticket = referee.Admit({owner, 5, ViewReferee::Kind::kInteraction, 1},
        [&](ViewReferee::Outcome outcome) { outcomes.push_back(outcome); });
    Send(kInput, "text");
    order_->Dispatch([] { return kButton; }, [&] {
      if (referee.Commit(ticket, {}, [&] { sent_.push_back("press"); })) sent_.push_back("claimed");
    });
    Owner next = owner;
    if (navigate) { ++next.document; ++next.generation; }
    referee.Advance(next, 6);
    asked_[0].second();
    EXPECT_EQ((Names{"text"}), Sent());
    EXPECT_EQ((std::vector{ViewReferee::Outcome::kRetired}), outcomes);
  }
}

TEST(GuestUnansweredActions, WaitsForEveryAnswerOfItsTarget) {
  UnansweredActions actions;
  int answered = 0;
  const auto count = [&] { ++answered; };
  std::ignore = actions.WhenAnswered("tree", count);
  EXPECT_EQ(1, answered);
  const auto first = actions.Sent("tree"), second = actions.Sent("tree"), other = actions.Sent("other");
  const auto of_tree = actions.WhenAnswered("tree", count);
  first(); first();
  EXPECT_EQ(1, answered);
  second();
  EXPECT_EQ(2, answered);
  const auto of_other = actions.WhenAnswered("other", count);
  EXPECT_EQ(2, answered);
  actions.Reset();
  EXPECT_EQ(3, answered);
  const auto next = actions.Sent("other");
  other();  // An answer from before the reset.
  const auto of_next = actions.WhenAnswered("other", count);
  EXPECT_EQ(3, answered);
  next();
  EXPECT_EQ(4, answered);
}
TEST(GuestUnansweredActions, ADroppedQuestionTakesItsCallbackAlong) {
  UnansweredActions actions;
  const auto held = std::make_shared<int>(0);
  const auto answer = actions.Sent("tree");
  auto dropped = actions.WhenAnswered("tree", [held] { ++*held; });
  const auto kept = actions.WhenAnswered("tree", [held] { *held += 10; });
  EXPECT_EQ(3, held.use_count());
  dropped = {};
  EXPECT_EQ(2, held.use_count());
  answer();
  EXPECT_EQ(10, *held);
  EXPECT_EQ(1, held.use_count());
}
// A page that hangs, and an app that changes the geometry again and again.
TEST(GuestUnansweredActions, RoundsOfAskingAndDroppingLeaveNothingBehind) {
  UnansweredActions elements;
  const auto held = std::make_shared<int>(0);
  const auto order = std::make_shared<ActionOrder>(
      [&](const ActionRoute& route, const ActionRoute&, std::function<void()> settled) {
        return elements.WhenAnswered(route.target, [held, settled = std::move(settled)] { settled(); });
      });
  std::vector<std::string> sent;
  const auto send = [&](const std::string& name) {
    order->Dispatch([] { return kInput; }, [&sent, name] { sent.push_back(name); });
  };
  order->Sent(kButton);
  const auto answer = elements.Sent(kButton.target);
  for (int round = 0; round < 100; ++round) {
    send("void");
    EXPECT_EQ(2, held.use_count());
    order->DropWaiting();
    EXPECT_EQ(1, held.use_count()) << round;
  }
  send("text");
  EXPECT_TRUE(sent.empty());
  answer();  // It comes late, but the question that is open now gets it.
  EXPECT_EQ((Names{"text"}), sent);
  EXPECT_EQ(1, held.use_count());
  answer();
  EXPECT_EQ((Names{"text"}), sent);
}
TEST(GuestUnansweredActions, AnAnswerAfterTheDropDoesNoHarm) {
  UnansweredActions elements;
  const auto order = std::make_shared<ActionOrder>(
      [&](const ActionRoute& route, const ActionRoute&, std::function<void()> settled) {
        return elements.WhenAnswered(route.target, std::move(settled));
      });
  std::vector<std::string> sent;
  const auto send = [&](const std::string& name) {
    order->Dispatch([] { return kInput; }, [&sent, name] { sent.push_back(name); });
  };
  for (bool reset : {false, true}) {
    sent.clear();
    order->Sent(kButton);
    const auto answer = elements.Sent(kButton.target);
    send("void");
    if (reset) { order->Reset(); elements.Reset(); } else { order->DropWaiting(); }
    answer();
    EXPECT_TRUE(sent.empty());
    send("text");
    EXPECT_EQ((Names{"text"}), sent);
  }
}
}  // namespace
}  // namespace alloy::guest
