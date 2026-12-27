// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/dialogs.h"

#include <string>
#include <vector>
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::integration {
namespace {
using Data = content::AlloyGuestIntegrationData;

// As CEF's own callback, answers "no" when it is released unanswered.
class Callback final : public CefJSDialogCallback {
 public:
  explicit Callback(std::vector<std::string>& answers) : answers_(answers) {}
  ~Callback() override { if (!answered_) answers_.push_back("released"); }
  void Continue(bool success, const CefString& input) override {
    answered_ = true;
    answers_.push_back((success ? "yes " : "no ") + input.ToString());
  }
 private:
  std::vector<std::string>& answers_;
  bool answered_ = false;
  IMPLEMENT_REFCOUNTING(Callback);
};

class GuestDialogs : public testing::Test {
 protected:
  void Ask(cef_jsdialog_type_t type) {
    bool suppress = false;
    EXPECT_TRUE(dialogs->OnJSDialog(nullptr, "https://a.test/", type, "text", "default",
                                    new Callback(answers), suppress));
    EXPECT_FALSE(suppress);
  }
  void Leave(bool reload) {
    EXPECT_TRUE(dialogs->OnBeforeUnloadDialog(nullptr, "CEF's text", reload, new Callback(answers)));
  }
  static Data Answer(bool accept, const std::string& text) {
    Data data;
    data.details.Set("accept", accept); data.details.Set("answer", text);
    return data;
  }
  std::vector<std::string> answers;
  Data asked;
  content::AlloyGuestIntegration::Reply reply;
  int ended = 0;
  CefRefPtr<Dialogs> dialogs = new Dialogs(
      [this](Data data, content::AlloyGuestIntegration::Reply answered) {
        asked = std::move(data); reply = std::move(answered);
      }, [this] { ++ended; });
};

TEST_F(GuestDialogs, StaysOpenUntilTheAppAnswers) {
  Ask(JSDIALOGTYPE_PROMPT);
  EXPECT_EQ("prompt", *asked.details.FindString("type"));
  EXPECT_EQ("text", *asked.details.FindString("text"));
  EXPECT_EQ("default", *asked.details.FindString("default-answer"));
  EXPECT_TRUE(answers.empty());
  EXPECT_TRUE(asked.admitted.Run());
  std::move(reply).Run(Answer(true, "words"));
  EXPECT_EQ(std::vector<std::string>{"yes words"}, answers);
  EXPECT_FALSE(asked.admitted.Run());
  dialogs->OnDialogClosed(nullptr);
  EXPECT_EQ(0, ended);
}

TEST_F(GuestDialogs, WithoutAnAnswerThePageHearsNoAndLeavingGoesOn) {
  for (auto type : {JSDIALOGTYPE_ALERT, JSDIALOGTYPE_CONFIRM, JSDIALOGTYPE_PROMPT}) {
    Ask(type);
    std::move(reply).Run(std::nullopt);
  }
  for (bool reload : {false, true}) {
    Leave(reload);
    EXPECT_EQ(reload ? "reload" : "leave", *asked.details.FindString("type"));
    EXPECT_FALSE(asked.details.FindString("text"));
    std::move(reply).Run(std::nullopt);
  }
  EXPECT_EQ((std::vector<std::string>{"no ", "no ", "no ", "yes ", "yes "}), answers);
}

TEST_F(GuestDialogs, ADialogThatSomebodyElseClosedEndsOnce) {
  Leave(false);
  dialogs->OnResetDialogState(nullptr);
  EXPECT_EQ(std::vector<std::string>{"released"}, answers);
  EXPECT_EQ(1, ended);
  EXPECT_FALSE(asked.admitted.Run());
  std::move(reply).Run(Answer(true, ""));  // Too late.
  dialogs->OnDialogClosed(nullptr);
  EXPECT_EQ(1u, answers.size());
  EXPECT_EQ(1, ended);
}

TEST_F(GuestDialogs, OnlyACompleteAnswerCounts) {
  Ask(JSDIALOGTYPE_CONFIRM);
  Data partial; partial.details.Set("accept", true);
  EXPECT_FALSE(asked.validate_reply.Run(partial.details, {}));
  EXPECT_FALSE(asked.validate_reply.Run(Answer(true, "").details, {"bytes"}));
  EXPECT_TRUE(asked.validate_reply.Run(Answer(false, "").details, {}));
}
}  // namespace
}  // namespace alloy::guest::integration
