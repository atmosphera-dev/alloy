// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/integration/request_owner.h"

#include <memory>
#include <utility>
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::integration {
namespace {
constexpr Owner kOriginal{1, 2, 3, 4};
constexpr Owner kReplacement{1, 3, 4, 5};

TEST(GuestIntegrationRequests, NativeAdmissionPrecedesAppRequest) {
  RequestOwner requests;
  int completions = 0;
  EXPECT_EQ(requests.Begin(kOriginal, [] { return false; },
      [&](bool allowed, std::string details, std::vector<std::string> bytes) {
        ++completions;
        EXPECT_FALSE(allowed);
        EXPECT_TRUE(details.empty());
        EXPECT_TRUE(bytes.empty());
      }, {"private"}), 0u);
  EXPECT_EQ(completions, 1);
  EXPECT_EQ(requests.pending(), 0u);
}

TEST(GuestIntegrationRequests, ExactOwnerAndCheckedOutgoingRanges) {
  RequestOwner requests;
  auto id = requests.Begin(kOriginal, [] { return true; },
      [](bool, std::string, std::vector<std::string>) {}, {std::string("\0abc", 4)});
  ASSERT_NE(id, 0u);
  EXPECT_FALSE(requests.Read(kReplacement, id, 0, 0, 1));
  EXPECT_FALSE(requests.Read(kOriginal, id, 1, 0, 1));
  EXPECT_FALSE(requests.Read(kOriginal, id, 0, UINT64_MAX, 1));
  EXPECT_FALSE(requests.Read(kOriginal, id, 0, 1, UINT64_MAX));
  EXPECT_EQ(requests.Read(kOriginal, id, 0, 1, 3), "abc");
  EXPECT_EQ(requests.Read(kOriginal, id, 0, 4, 0), "");
  EXPECT_EQ(requests.pending(), 1u);
}

TEST(GuestIntegrationRequests, PartialDuplicateAndOverlappingDataCannotComplete) {
  RequestOwner requests;
  int completed = 0;
  auto id = requests.Begin(kOriginal, [] { return true; },
      [&](bool allowed, std::string details, std::vector<std::string> bytes) {
        ++completed;
        EXPECT_TRUE(allowed);
        EXPECT_EQ(details, "metadata");
        ASSERT_EQ(bytes.size(), 2u);
        EXPECT_EQ(bytes[0], "abcd");
        EXPECT_TRUE(bytes[1].empty());
      }, {});
  EXPECT_FALSE(requests.Finish(kOriginal, id, true, {}));
  EXPECT_TRUE(requests.Respond(kOriginal, id, {4, 0}));
  EXPECT_FALSE(requests.Respond(kOriginal, id, {1}));
  EXPECT_FALSE(requests.Append(kReplacement, id, 0, 0, "ab"));
  EXPECT_TRUE(requests.Append(kOriginal, id, 0, 0, "ab"));
  EXPECT_FALSE(requests.Append(kOriginal, id, 0, 0, "ab"));
  EXPECT_FALSE(requests.Append(kOriginal, id, 0, 2, "cde"));
  EXPECT_FALSE(requests.Finish(kOriginal, id, true, {}));
  EXPECT_EQ(completed, 0);
  EXPECT_TRUE(requests.Append(kOriginal, id, 0, 2, "cd"));
  EXPECT_TRUE(requests.Finish(kOriginal, id, true, "metadata"));
  EXPECT_FALSE(requests.Finish(kOriginal, id, true, "metadata"));
  EXPECT_EQ(completed, 1);
}

TEST(GuestIntegrationRequests, RetirementRevokesReadAndHeldPartialReply) {
  RequestOwner requests;
  bool admitted = true;
  int completed = 0;
  auto id = requests.Begin(kOriginal, [&] { return admitted; },
      [&](bool allowed, std::string, std::vector<std::string> bytes) {
        ++completed;
        EXPECT_FALSE(allowed);
        EXPECT_TRUE(bytes.empty());
      }, {"original"});
  EXPECT_TRUE(requests.Respond(kOriginal, id, {10}));
  EXPECT_TRUE(requests.Append(kOriginal, id, 0, 0, "partial"));
  admitted = false;
  EXPECT_FALSE(requests.Read(kOriginal, id, 0, 0, 8));
  EXPECT_FALSE(requests.Append(kOriginal, id, 0, 7, "end"));
  EXPECT_FALSE(requests.Finish(kOriginal, id, true, "stale"));
  EXPECT_EQ(completed, 1);
  EXPECT_EQ(requests.pending(), 0u);
}

TEST(GuestIntegrationRequests, CancelDoesNotCancelReplacement) {
  RequestOwner requests;
  int original = 0, replacement = 0;
  requests.Begin(kOriginal, [] { return true; },
      [&](bool allowed, std::string, std::vector<std::string>) {
        EXPECT_FALSE(allowed); ++original;
      }, {});
  auto id = requests.Begin(kReplacement, [] { return true; },
      [&](bool allowed, std::string, std::vector<std::string>) {
        EXPECT_FALSE(allowed); ++replacement;
      }, {});
  requests.Cancel(kOriginal);
  EXPECT_EQ(original, 1);
  EXPECT_EQ(replacement, 0);
  EXPECT_EQ(requests.pending(), 1u);
  EXPECT_TRUE(requests.Finish(kReplacement, id, false, {}));
  EXPECT_EQ(replacement, 1);
}

TEST(GuestIntegrationRequests, CompletionRetiresBeforeReentry) {
  RequestOwner requests;
  uint64_t id = 0;
  int completed = 0;
  id = requests.Begin(kOriginal, [] { return true; },
      [&](bool allowed, std::string, std::vector<std::string>) {
        ++completed;
        EXPECT_FALSE(allowed);
        EXPECT_EQ(requests.pending(), 0u);
        EXPECT_FALSE(requests.Finish(kOriginal, id, false, {}));
      }, {});
  EXPECT_TRUE(requests.Finish(kOriginal, id, false, {}));
  EXPECT_EQ(completed, 1);
}

TEST(GuestIntegrationRequests, CancellationMayDestroyRegistry) {
  auto requests = std::make_unique<RequestOwner>();
  int completed = 0;
  for (int i = 0; i < 3; ++i)
    requests->Begin(kOriginal, [] { return true; },
        [&](bool allowed, std::string, std::vector<std::string>) {
          EXPECT_FALSE(allowed);
          ++completed;
          requests.reset();
        }, {});
  requests->Cancel(kOriginal);
  EXPECT_FALSE(requests);
  EXPECT_EQ(completed, 3);
}

TEST(GuestIntegrationRequests, ProviderLossRetiresAndRefusesNewRequests) {
  RequestOwner requests;
  int completed = 0;
  auto complete = [&](bool allowed, std::string, std::vector<std::string>) {
    EXPECT_FALSE(allowed); ++completed;
  };
  auto id = requests.Begin(kOriginal, [] { return true; }, complete, {});
  requests.Close();
  EXPECT_EQ(completed, 1);
  EXPECT_FALSE(requests.Finish(kOriginal, id, false, {}));
  EXPECT_EQ(requests.Begin(kReplacement, [] { return true; }, complete, {}), 0u);
  requests.Close();
  EXPECT_EQ(completed, 2);
}

TEST(GuestIntegrationRequests, PublicationCancelAndCommitShareOneNativeEnding) {
  for (bool cancel_first : {false, true}) for (bool guard_live : {false, true}) {
    auto referee = std::make_shared<ViewReferee>(kOriginal.view);
    RequestOwner requests(referee);
    unsigned calls = 0;
    bool offered = false;
    const auto id = requests.Begin(kOriginal, [] { return true; },
        [&](bool allowed, std::string, std::vector<std::string>) {
          ++calls; offered = allowed;
          EXPECT_EQ(0u, requests.pending());
          referee->BeginClose();
        }, {}, 8, [](const std::string& details, const auto&) { return details == "valid"; });
    ASSERT_NE(0u, id);
    EXPECT_TRUE(requests.Respond(kOriginal, id, {}));
    if (cancel_first) EXPECT_TRUE(requests.CancelPublication(kOriginal, id));
    EXPECT_EQ(!cancel_first && guard_live,
        requests.Finish(kOriginal, id, true, "valid", [=] { return guard_live; }));
    EXPECT_FALSE(requests.CancelPublication(kOriginal, id));
    EXPECT_FALSE(requests.Finish(kOriginal, id, true, "valid"));
    EXPECT_EQ(1u, calls);
    EXPECT_EQ(!cancel_first && guard_live, offered);
  }
}

TEST(GuestIntegrationRequests, PublicationValidationPrecedesCommitAndRetirementDrains) {
  for (int retirement = 0; retirement < 5; ++retirement) {
    auto referee = std::make_shared<ViewReferee>(kOriginal.view);
    RequestOwner requests(referee);
    unsigned calls = 0;
    bool live = true;
    const auto id = requests.Begin(kOriginal, [&] { return live; },
        [&](bool allowed, std::string, std::vector<std::string>) {
          ++calls; EXPECT_FALSE(allowed);
        }, {}, 8, [](const auto&, const auto&) { return false; });
    if (retirement == 0) {
      EXPECT_TRUE(requests.Respond(kOriginal, id, {}));
      EXPECT_TRUE(requests.Finish(kOriginal, id, true, "invalid"));
    } else if (retirement == 1) {
      live = false; requests.Sweep();
    } else if (retirement == 2) requests.Cancel(kOriginal);
    else if (retirement == 3) requests.Close();
    else referee->Advance(kOriginal, 9);
    EXPECT_EQ(1u, calls);
    EXPECT_EQ(0u, requests.pending());
    EXPECT_FALSE(requests.CancelPublication(kReplacement, id));
    referee->BeginClose();
    EXPECT_EQ(1u, calls);
  }
}

// The host sleeps only when nothing is left to do. An ending that waits for an
// earlier effect is nothing to do: it must not keep the host awake.
TEST(GuestIntegrationRequests, SweepTellsWhetherARequestEndedNow) {
  auto referee = std::make_shared<ViewReferee>(kOriginal.view);
  RequestOwner requests(referee);
  bool live = true;
  unsigned ended = 0;
  auto admitted = [&] { return live; };
  auto complete = [&](bool, std::string, std::vector<std::string>) { ++ended; };
  ASSERT_NE(0u, requests.Begin(kOriginal, admitted, complete, {}));
  EXPECT_FALSE(requests.Sweep());
  live = false;
  EXPECT_TRUE(requests.Sweep());
  EXPECT_FALSE(requests.Sweep());
  EXPECT_EQ(1u, ended);

  live = true;
  const auto first = referee->Admit({kOriginal, 8, ViewReferee::Kind::kInteraction, 1},
      [&](ViewReferee::Outcome) {
        live = false;
        EXPECT_FALSE(requests.Sweep());
        EXPECT_FALSE(requests.Sweep());
        EXPECT_EQ(1u, ended);
      });
  ASSERT_NE(0u, requests.Begin(kOriginal, admitted, complete, {}, 8));
  EXPECT_TRUE(referee->Resolve(first, ViewReferee::Outcome::kDelivered));
  EXPECT_EQ(2u, ended);
  EXPECT_FALSE(requests.Sweep());

  live = true;
  ASSERT_NE(0u, requests.Begin(kOriginal, admitted, complete, {}, 8));
  live = false;
  EXPECT_TRUE(requests.Sweep());
  EXPECT_EQ(3u, ended);
}

TEST(GuestIntegrationRequests, ReentrantCleanupLeavesPublicationDenialToItsWinningEffect) {
  for (bool close : {false, true}) for (bool already_claimed : {false, true}) {
    SCOPED_TRACE(close);
    SCOPED_TRACE(already_claimed);
    auto referee = std::make_shared<ViewReferee>(kOriginal.view);
    std::vector<std::string> delivery;
    bool live = true;
    uint64_t publication = 0;
    RequestOwner requests(referee);
    const auto first = referee->Admit({kOriginal, 8, ViewReferee::Kind::kInteraction, 1},
        [&](ViewReferee::Outcome) {
          delivery.push_back("first");
          live = false;
          if (close) requests.Close();
          else requests.Sweep();
          EXPECT_FALSE(requests.Read(kOriginal, publication, 0, 0, 1));
          EXPECT_FALSE(requests.Finish(kOriginal, publication, false, {}));
          EXPECT_FALSE(requests.CancelPublication(kOriginal, publication));
          delivery.push_back("cleanup returned");
        });
    publication = requests.Begin(kOriginal, [&] { return live; },
        [&](bool allowed, std::string details, std::vector<std::string> bytes) {
          EXPECT_FALSE(allowed);
          EXPECT_TRUE(details.empty());
          EXPECT_TRUE(bytes.empty());
          EXPECT_EQ(0u, requests.pending());
          delivery.push_back("denied");
        }, {"original"}, 8);
    ASSERT_NE(0u, publication);
    EXPECT_TRUE(requests.Respond(kOriginal, publication, {10}));
    EXPECT_TRUE(requests.Append(kOriginal, publication, 0, 0, "partial"));
    if (already_claimed) referee->Advance(kOriginal, 9);
    else EXPECT_TRUE(referee->Resolve(first, ViewReferee::Outcome::kDelivered));
    referee->BeginClose();
    requests.Close();
    EXPECT_EQ((std::vector<std::string>{"first", "cleanup returned", "denied"}), delivery);
  }
}

TEST(GuestIntegrationRequests, PublicationDenialsSurviveRegistryDestruction) {
  auto referee = std::make_shared<ViewReferee>(kOriginal.view);
  std::vector<int> delivery;
  auto requests = std::make_unique<RequestOwner>(referee);
  const auto first = referee->Admit({kOriginal, 8, ViewReferee::Kind::kInteraction, 1},
      [&](ViewReferee::Outcome) {
        delivery.push_back(1);
        requests.reset();
        delivery.push_back(2);
      });
  for (int id : {3, 4}) {
    ASSERT_NE(0u, requests->Begin(kOriginal, [] { return true; },
        [&, id](bool allowed, std::string, std::vector<std::string>) {
          EXPECT_FALSE(allowed);
          EXPECT_FALSE(requests);
          delivery.push_back(id);
        }, {}, 8));
  }
  EXPECT_TRUE(referee->Resolve(first, ViewReferee::Outcome::kDelivered));
  referee->BeginClose();
  EXPECT_EQ((std::vector<int>{1, 2, 3, 4}), delivery);
}

TEST(GuestIntegrationRequests, BulkCancelRevokesEveryPublicationBeforeNativeReentry) {
  auto referee = std::make_shared<ViewReferee>(kOriginal.view);
  std::vector<int> delivery;
  RequestOwner requests(referee);
  uint64_t second = 0;
  const auto first = requests.Begin(kOriginal, [] { return true; },
      [&](bool allowed, std::string, std::vector<std::string>) {
        EXPECT_FALSE(allowed);
        delivery.push_back(1);
        EXPECT_FALSE(requests.Read(kOriginal, second, 0, 0, 1));
        EXPECT_FALSE(requests.Finish(kOriginal, second, true, "late"));
        EXPECT_FALSE(requests.CancelPublication(kOriginal, second));
      }, {}, 8);
  second = requests.Begin(kOriginal, [] { return true; },
      [&](bool allowed, std::string, std::vector<std::string>) {
        EXPECT_FALSE(allowed);
        delivery.push_back(2);
      }, {"original"}, 8);
  ASSERT_NE(0u, first);
  ASSERT_NE(0u, second);
  EXPECT_TRUE(requests.Respond(kOriginal, second, {}));
  requests.Cancel(kOriginal);
  EXPECT_EQ((std::vector<int>{1, 2}), delivery);
  EXPECT_EQ(0u, requests.pending());
}

}  // namespace
}  // namespace alloy::guest::integration
