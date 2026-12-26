// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/question_lane.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "brave/alloy/guest/protocol/session.h"
#include "net/base/net_errors.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::certificates {
namespace {
using testing::IsEmpty;
using testing::SizeIs;

const Asker kPage{.view = 4,
                  .document = 40,
                  .page = 7,
                  .scheme = "wss",
                  .top_level_origin = "https://page.test"};

Error Untrusted() {
  Error error;
  error.key.host = "nas.home";
  error.key.port = 8443;
  error.key.address = net::IPAddress(192, 168, 1, 5);
  error.net_error = net::ERR_CERT_AUTHORITY_INVALID;
  error.status = net::CERT_STATUS_AUTHORITY_INVALID;
  error.complete = true;
  error.certificates = {"leaf", "issuer"};
  return error;
}

class QuestionLaneTest : public testing::Test {
 protected:
  void Ask(const Asker& asker, const Error& error) {
    answers_.emplace_back();
    decisions_.Ask(asker, error,
                   base::BindOnce(
                       [](std::vector<std::optional<bool>>* answers,
                          size_t index, bool accepted) {
                         (*answers)[index] = accepted;
                       },
                       &answers_, answers_.size() - 1));
  }
  bool SetHandler(uint64_t handler) {
    return lane_.Call(kSetHandlerOperation, PackHandler(handler));
  }
  bool Reply(uint64_t id, Answer answer) {
    return lane_.Call(kAnswerOperation, PackAnswer({id, answer}));
  }
  QuestionMessage Question(size_t index) {
    EXPECT_EQ(kQuestionEvent, sent_.at(index).first);
    return *UnpackQuestion(sent_.at(index).second);
  }

  std::vector<std::optional<bool>> answers_;
  std::vector<std::pair<std::string, std::string>> sent_;
  CertificateDecisions decisions_{CertificateDecisions::Lifetime::kSession};
  QuestionLane lane_{
      decisions_,
      base::BindRepeating(
          [](std::vector<std::pair<std::string, std::string>>* sent,
             std::string operation, std::string payload) {
            sent->emplace_back(std::move(operation), std::move(payload));
          },
          &sent_)};
};

TEST_F(QuestionLaneTest, NobodyIsAskedBeforeAHandlerIsSet) {
  Ask(kPage, Untrusted());
  EXPECT_EQ(false, answers_[0]);
  EXPECT_THAT(sent_, IsEmpty());
}

TEST_F(QuestionLaneTest, QuestionCarriesWhatTheNetworkReported) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  ASSERT_THAT(sent_, SizeIs(1));
  const auto question = Question(0);
  EXPECT_EQ((QuestionMessage{.handler = 1,
                             .id = question.id,
                             .view = 4,
                             .document = 7,
                             .main_frame = false,
                             .top_level_origin = "https://page.test",
                             .scheme = "wss",
                             .host = "nas.home",
                             .port = 8443,
                             .address = "192.168.1.5",
                             .error = -202,
                             .cert_status = net::CERT_STATUS_AUTHORITY_INVALID,
                             .can_accept = true,
                             .certificates = {"leaf", "issuer"}}),
            question);
  EXPECT_FALSE(answers_[0].has_value());
  EXPECT_TRUE(Reply(question.id, Answer::kAccept));
  EXPECT_EQ(true, answers_[0]);
}

TEST_F(QuestionLaneTest, UnknownAddressIsEmpty) {
  ASSERT_TRUE(SetHandler(1));
  auto error = Untrusted();
  error.key.address.reset();
  Ask(kPage, error);
  EXPECT_EQ("", Question(0).address);
}

TEST_F(QuestionLaneTest, AnswersForOtherIdsChangeNothing) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  const auto id = Question(0).id;
  EXPECT_TRUE(Reply(id + 1, Answer::kAccept));
  EXPECT_FALSE(lane_.Call(kAnswerOperation, "x"));
  EXPECT_FALSE(lane_.Call("accept", PackAnswer({id, Answer::kAccept})));
  EXPECT_FALSE(answers_[0].has_value());
  EXPECT_TRUE(Reply(id, Answer::kRefuse));
  EXPECT_TRUE(Reply(id, Answer::kAccept));
  EXPECT_EQ(false, answers_[0]);
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
}

TEST_F(QuestionLaneTest, RestOfDocumentIsRefused) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  EXPECT_TRUE(Reply(Question(0).id, Answer::kRefuseRestOfDocument));
  auto other = Untrusted();
  other.key.host = "other.home";
  Ask(kPage, other);
  EXPECT_EQ(false, answers_[1]);
  EXPECT_THAT(sent_, SizeIs(1));
}

// A forged accept for an error that nobody may override.
TEST_F(QuestionLaneTest, AcceptOfAReportedErrorChangesNothing) {
  ASSERT_TRUE(SetHandler(1));
  auto fatal = Untrusted();
  fatal.fatal = true;
  Ask(kPage, fatal);
  EXPECT_EQ(false, answers_[0]);
  ASSERT_THAT(sent_, SizeIs(1));
  EXPECT_FALSE(Question(0).can_accept);
  EXPECT_TRUE(Reply(Question(0).id, Answer::kAccept));
  EXPECT_FALSE(decisions_.IsAccepted(fatal));
  EXPECT_FALSE(decisions_.IsAccepted(Untrusted()));
}

TEST_F(QuestionLaneTest, WithoutHandlerAcceptedStaysAndTheRestIsRefused) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  ASSERT_TRUE(Reply(Question(0).id, Answer::kAccept));
  auto other = Untrusted();
  other.key.host = "other.home";
  Ask(kPage, other);
  EXPECT_FALSE(answers_[1].has_value());
  EXPECT_TRUE(SetHandler(0));
  EXPECT_EQ(false, answers_[1]);
  Ask(kPage, other);
  EXPECT_EQ(false, answers_[2]);
  Ask(kPage, Untrusted());
  EXPECT_EQ(true, answers_[3]);
  // No event after the handler went.
  EXPECT_THAT(sent_, SizeIs(2));
}

TEST_F(QuestionLaneTest, NextHandlerIsNotAskedTheOldQuestion) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  const auto id = Question(0).id;
  ASSERT_TRUE(SetHandler(2));
  EXPECT_EQ(false, answers_[0]);
  Ask(kPage, Untrusted());
  ASSERT_THAT(sent_, SizeIs(2));
  EXPECT_EQ(2u, Question(1).handler);
  EXPECT_GT(Question(1).id, id);
  EXPECT_TRUE(Reply(id, Answer::kAccept));
  EXPECT_FALSE(answers_[1].has_value());
  // A repeated or older number is a broken call, and changes nothing.
  EXPECT_FALSE(SetHandler(2));
  EXPECT_FALSE(SetHandler(1));
  EXPECT_FALSE(lane_.Call(kSetHandlerOperation, ""));
  EXPECT_FALSE(answers_[1].has_value());
}

TEST_F(QuestionLaneTest, WithdrawnQuestionIsNamed) {
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, Untrusted());
  decisions_.StopView(kPage.view);
  EXPECT_EQ(false, answers_[0]);
  ASSERT_THAT(sent_, SizeIs(2));
  EXPECT_EQ(kWithdrawnEvent, sent_[1].first);
  EXPECT_EQ((WithdrawnMessage{1, Question(0).id}),
            UnpackWithdrawn(sent_[1].second));
}

// The app could not see all of it, so it must not be able to accept it.
TEST_F(QuestionLaneTest, QuestionThatDoesNotFitIsRefused) {
  auto huge = Untrusted();
  EXPECT_TRUE(QuestionLane::Fits(kPage, huge));
  huge.certificates.push_back(std::string(kMaxControlPayload, 'x'));
  EXPECT_FALSE(QuestionLane::Fits(kPage, huge));
  ASSERT_TRUE(SetHandler(1));
  Ask(kPage, huge);
  EXPECT_EQ(false, answers_[0]);
  EXPECT_THAT(sent_, IsEmpty());
}
}  // namespace
}  // namespace alloy::guest::certificates
