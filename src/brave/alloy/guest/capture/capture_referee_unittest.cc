// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "brave/alloy/guest/session/view_referee.h"

#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest {
namespace {

using Outcome = ViewReferee::Outcome;
constexpr Owner kCapture{1, 2, 3, 4};

TEST(CaptureReferee, AdmissionBindsViewDocumentRequestAndCaptureGeneration) {
  ViewReferee referee(kCapture.view);
  const auto end = [](Outcome) {};
  EXPECT_EQ(0u, referee.AdmitCapture({5, 2, 3, 4}, end));
  EXPECT_EQ(0u, referee.AdmitCapture({1, 0, 3, 4}, end));
  EXPECT_EQ(0u, referee.AdmitCapture({1, 2, 0, 4}, end));
  EXPECT_EQ(0u, referee.AdmitCapture({1, 2, 3, 0}, end));
  EXPECT_EQ(0u, referee.AdmitCapture(kCapture, {}));
  EXPECT_NE(0u, referee.AdmitCapture(kCapture, end));
  EXPECT_EQ(0u, referee.AdmitCapture(kCapture, end));
  EXPECT_NE(0u, referee.AdmitCapture({1, 5, 3, 4}, end));
  EXPECT_NE(0u, referee.AdmitCapture({1, 2, 5, 4}, end));
  EXPECT_NE(0u, referee.AdmitCapture({1, 2, 3, 5}, end));
}

TEST(CaptureReferee, DocumentRetirementRevokesWholeBatchBeforeFirstEffect) {
  ViewReferee referee(kCapture.view);
  ViewReferee::Ticket second = 0;
  std::vector<int> endings;
  const auto first = referee.AdmitCapture(kCapture, [&](Outcome outcome) {
    EXPECT_EQ(Outcome::kRetired, outcome);
    EXPECT_FALSE(referee.Pending(second));
    EXPECT_FALSE(referee.Resolve(second, Outcome::kDelivered));
    endings.push_back(1);
  });
  second = referee.AdmitCapture({1, 2, 5, 4}, [&](Outcome outcome) {
    EXPECT_EQ(Outcome::kRetired, outcome);
    endings.push_back(2);
  });
  const auto other_document = referee.AdmitCapture({1, 5, 3, 4}, [](Outcome) {});
  ASSERT_NE(0u, first);
  ASSERT_NE(0u, second);
  ASSERT_NE(0u, other_document);

  // Picture generation changes must not revoke a microphone grant, even if
  // the picture belongs to a different frame or document in the same view.
  referee.Advance({1, 5, 6, 7}, 8);
  EXPECT_TRUE(referee.Pending(first));
  EXPECT_TRUE(referee.Pending(second));
  EXPECT_TRUE(endings.empty());

  referee.RetireCaptureDocument(2);
  referee.RetireCaptureDocument(2);
  EXPECT_EQ((std::vector<int>{1, 2}), endings);
  EXPECT_TRUE(referee.Pending(other_document));
}

TEST(CaptureReferee, StopAndCloseCannotEndTheSameTicketTwice) {
  for (bool stop_first : {true, false}) {
    ViewReferee referee(kCapture.view);
    std::vector<Outcome> endings;
    const auto ticket = referee.AdmitCapture(
        kCapture, [&](Outcome outcome) { endings.push_back(outcome); });
    ASSERT_NE(0u, ticket);
    if (stop_first)
      EXPECT_TRUE(referee.Resolve(ticket, Outcome::kDelivered));
    referee.BeginClose();
    referee.RetireCaptureDocument(kCapture.document);
    EXPECT_FALSE(referee.Resolve(ticket, Outcome::kDelivered));
    EXPECT_EQ(0u, referee.AdmitCapture(kCapture, [](Outcome) {}));
    EXPECT_EQ((std::vector{stop_first ? Outcome::kDelivered : Outcome::kRetired}),
              endings);
  }
}

}  // namespace
}  // namespace alloy::guest
