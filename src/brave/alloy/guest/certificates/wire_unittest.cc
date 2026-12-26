// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/certificates/wire.h"

#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "brave/alloy/guest/protocol/session.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::certificates {
namespace {
QuestionMessage Full() {
  return {.handler = 3,
          .id = std::numeric_limits<uint64_t>::max(),
          .view = uint64_t{1} << 63,
          .document = 9,
          .main_frame = true,
          .top_level_origin = "https://page.test",
          .scheme = "wss",
          .host = "[::1]",
          .port = 65535,
          .address = "::1",
          .error = -202,
          .cert_status = std::numeric_limits<uint32_t>::max(),
          .can_accept = true,
          .certificates = {std::string("a\0b", 3), "", "issuer"}};
}

TEST(CertificateWireTest, QuestionArrivesUnchanged) {
  EXPECT_EQ(Full(), UnpackQuestion(*PackQuestion(Full())));
  const QuestionMessage least{
      .handler = 1, .id = 1, .view = 1, .error = -200};
  EXPECT_EQ(least, UnpackQuestion(*PackQuestion(least)));
}

TEST(CertificateWireTest, QuestionThatDoesNotFitIsNotSent) {
  auto question = Full();
  question.certificates = {std::string(kMaxControlPayload - 1024, 'x')};
  EXPECT_TRUE(PackQuestion(question));
  question.certificates.push_back(std::string(1024, 'x'));
  EXPECT_FALSE(PackQuestion(question));
}

TEST(CertificateWireTest, MalformedQuestionsFail) {
  const std::vector<std::function<void(QuestionMessage&)>> broken = {
      [](auto& question) { question.handler = 0; },
      [](auto& question) { question.id = 0; },
      [](auto& question) { question.view = 0; },
      [](auto& question) { question.error = 0; },
      // The app must never be asked about a certificate it can't see.
      [](auto& question) { question.certificates.clear(); },
  };
  for (size_t index = 0; index < broken.size(); ++index) {
    SCOPED_TRACE(index);
    auto question = Full();
    broken[index](question);
    EXPECT_FALSE(UnpackQuestion(*PackQuestion(question)));
  }
  std::vector<std::string> fields;
  ASSERT_TRUE(UnpackFields(*PackQuestion(Full()), 15, &fields));
  for (const auto& [index, value] : std::vector<std::pair<size_t, std::string>>{
           {4, "2"}, {8, "65536"}, {11, "4294967296"}, {12, ""}, {13, "4"},
           {13, "18446744073709551615"}, {14, "x"}}) {
    SCOPED_TRACE(testing::Message() << index << " " << value);
    auto changed = fields;
    changed[index] = value;
    std::string payload;
    ASSERT_TRUE(PackFields(changed, &payload));
    EXPECT_FALSE(UnpackQuestion(payload));
  }
  EXPECT_FALSE(UnpackQuestion(""));
  EXPECT_FALSE(UnpackQuestion(*PackQuestion(Full()) + "x"));
}

TEST(CertificateWireTest, AnswersWithdrawalsAndHandlers) {
  for (const auto answer :
       {Answer::kAccept, Answer::kRefuse, Answer::kRefuseRestOfDocument}) {
    const AnswerMessage message{7, answer};
    EXPECT_EQ(message, UnpackAnswer(PackAnswer(message)));
  }
  EXPECT_FALSE(UnpackAnswer(PackAnswer({0, Answer::kAccept})));
  std::string unknown;
  ASSERT_TRUE(PackFields({"7", "ACCEPT"}, &unknown));
  EXPECT_FALSE(UnpackAnswer(unknown));
  EXPECT_FALSE(UnpackAnswer(""));

  const WithdrawnMessage withdrawn{2, 5};
  EXPECT_EQ(withdrawn, UnpackWithdrawn(PackWithdrawn(withdrawn)));
  EXPECT_FALSE(UnpackWithdrawn(PackWithdrawn({0, 5})));
  EXPECT_FALSE(UnpackWithdrawn(PackWithdrawn({2, 0})));
  EXPECT_FALSE(UnpackWithdrawn("5"));

  EXPECT_EQ(0u, UnpackHandler(PackHandler(0)));
  EXPECT_EQ(12u, UnpackHandler(PackHandler(12)));
  for (const auto* payload : {"", "-1", "1 ", "x"}) {
    EXPECT_FALSE(UnpackHandler(payload)) << payload;
  }
}
}  // namespace
}  // namespace alloy::guest::certificates
