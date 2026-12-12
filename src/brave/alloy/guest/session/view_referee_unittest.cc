// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/view_referee.h"

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};
constexpr ViewReferee::Kind kKinds[] = {
    ViewReferee::Kind::kInteraction, ViewReferee::Kind::kHeldTouch,
    ViewReferee::Kind::kMouseCapture, ViewReferee::Kind::kPublication,
    ViewReferee::Kind::kFrame, ViewReferee::Kind::kLease,
    ViewReferee::Kind::kTiming, ViewReferee::Kind::kCpuObservation, ViewReferee::Kind::kHeldKey};
using Outcome = ViewReferee::Outcome;
using Kind = ViewReferee::Kind;

TEST(GuestViewReferee, AdmissionIndexesFullKeysAndReleasesThemOnErase) {
  ViewReferee::WorkForTesting work;
  ViewReferee referee(kOwner.view, false, &work);
  for (uint64_t id = 1; id <= 512; ++id)
    ASSERT_NE(0u, referee.Admit({kOwner, 1, Kind::kFrame, id}, {}));

  const ViewReferee::Key duplicate{kOwner, 1, Kind::kFrame, 512};
  work.admission_comparisons = 0;
  EXPECT_EQ(0u, referee.Admit(duplicate, {}));
  EXPECT_LE(work.admission_comparisons, 32u);

  const ViewReferee::Key fresh{kOwner, 1, Kind::kFrame, 513};
  work.admission_comparisons = 0;
  EXPECT_NE(0u, referee.Admit(fresh, {}));
  EXPECT_LE(work.admission_comparisons, 32u);

  for (const ViewReferee::Key key : {
           ViewReferee::Key{{1, 9, 3, 4}, 1, Kind::kFrame, 512},
           ViewReferee::Key{{1, 2, 9, 4}, 1, Kind::kFrame, 512},
           ViewReferee::Key{{1, 2, 3, 9}, 1, Kind::kFrame, 512},
           ViewReferee::Key{kOwner, 2, Kind::kFrame, 512},
           ViewReferee::Key{kOwner, 1, Kind::kLease, 512}}) {
    const auto ticket = referee.Admit(key, {});
    ASSERT_NE(0u, ticket);
    EXPECT_TRUE(referee.Resolve(ticket, Outcome::kDelivered));
    EXPECT_NE(0u, referee.Admit(key, {}));
  }

  const ViewReferee::Key rolled_back{kOwner, 1, Kind::kLease, 513};
  EXPECT_EQ(0u, referee.AdmitPair(rolled_back, {}, duplicate, {}).first);
  EXPECT_NE(0u, referee.Admit(rolled_back, {}));
  EXPECT_EQ(0u, referee.Admit(duplicate, {}));
}

TEST(GuestViewReferee, ResolutionVisitsOnlyReadyInteractionPrefix) {
  ViewReferee::WorkForTesting work;
  ViewReferee referee(kOwner.view, false, &work);
  std::vector<uint64_t> delivered;
  auto admit = [&](Kind kind, uint64_t id) {
    return referee.Admit({kOwner, 1, kind, id},
                         [&, id](Outcome) { delivered.push_back(id); });
  };
  const auto head = admit(Kind::kInteraction, 1);
  const auto immediate = admit(Kind::kFrame, 2);
  const auto next = admit(Kind::kInteraction, 3);
  const auto gap = admit(Kind::kInteraction, 4);
  std::vector<ViewReferee::Ticket> backlog;
  for (uint64_t id = 5; id <= 516; ++id) {
    const auto ticket = admit(Kind::kInteraction, id);
    ASSERT_NE(0u, ticket);
    backlog.push_back(ticket);
  }

  work.drain_visits = 0;
  ASSERT_TRUE(referee.Resolve(next, Outcome::kDelivered));
  for (auto ticket : backlog)
    ASSERT_TRUE(referee.Resolve(ticket, Outcome::kDelivered));
  EXPECT_LE(work.drain_visits, backlog.size() + 1);
  EXPECT_TRUE(delivered.empty());
  EXPECT_EQ(0u, admit(Kind::kInteraction, 3));

  work.drain_visits = 0;
  ASSERT_TRUE(referee.Resolve(immediate, Outcome::kDelivered));
  ASSERT_TRUE(referee.Resolve(head, Outcome::kDelivered));
  EXPECT_LE(work.drain_visits, 6u);
  EXPECT_EQ((std::vector<uint64_t>{2, 1, 3}), delivered);

  work.drain_visits = 0;
  ASSERT_TRUE(referee.Resolve(gap, Outcome::kDelivered));
  EXPECT_LE(work.drain_visits, backlog.size() + 1);
  ASSERT_EQ(516u, delivered.size());
  for (uint64_t id = 4; id <= delivered.size(); ++id)
    EXPECT_EQ(id, delivered[id - 1]);
}

TEST(GuestViewReferee, BatchRetirementMergesReadyEffectsInTicketOrder) {
  ViewReferee referee(kOwner.view);
  std::vector<uint64_t> delivered;
  auto admit = [&](Kind kind, uint64_t id) {
    return referee.Admit({kOwner, 1, kind, id},
                         [&, id](Outcome) { delivered.push_back(id); });
  };
  const auto first = admit(Kind::kFrame, 1);
  const auto head = admit(Kind::kInteraction, 2);
  const auto middle = admit(Kind::kTiming, 3);
  const auto claimed = admit(Kind::kInteraction, 4);
  const auto gap = admit(Kind::kInteraction, 5);
  const auto final = admit(Kind::kFrame, 6);
  ASSERT_TRUE(referee.Resolve(claimed, Outcome::kDelivered));
  ASSERT_TRUE(delivered.empty());
  referee.RetireTickets({final, middle, head, first, middle});
  EXPECT_EQ((std::vector<uint64_t>{1, 2, 3, 4, 6}), delivered);
  ASSERT_TRUE(referee.Resolve(gap, Outcome::kDelivered));
  EXPECT_EQ((std::vector<uint64_t>{1, 2, 3, 4, 6, 5}), delivered);
}

TEST(GuestViewReferee, FailedInputGateRefusesViewAdmission) {
  ViewReferee referee(kOwner.view);
  EXPECT_FALSE(referee.OpenInputGate([](int*, int) {
    errno = EMFILE;
    return -1;
  }));
  EXPECT_FALSE(referee.InputGuard());
}

TEST(GuestViewReferee, AttachedPopupWaitsForCurrentCpuReadback) {
  ViewReferee referee(kOwner.view, /*pending_popup=*/true);
  constexpr uint64_t generation = 5, epoch = 6, token = 7;
  referee.ArmCpu(kOwner, generation, epoch);
  EXPECT_TRUE(referee.AwaitingPopupAttachment());
  EXPECT_TRUE(referee.CpuBarrierSatisfied(kOwner, generation, epoch, true));
  ASSERT_TRUE(referee.AttachPopup());
  EXPECT_FALSE(referee.AwaitingPopupAttachment());
  EXPECT_FALSE(referee.AttachPopup());
  EXPECT_TRUE(referee.CpuBarrierSatisfied(kOwner, generation, epoch, false));
  EXPECT_FALSE(referee.CpuBarrierSatisfied(kOwner, generation, epoch, true));
  ASSERT_TRUE(referee.CpuPicture(kOwner, generation, epoch, token));
  EXPECT_FALSE(referee.CpuBarrierSatisfied(kOwner, generation, epoch, true));
  EXPECT_FALSE(referee.ObserveCpu(kOwner, generation, epoch - 1, token));
  ASSERT_TRUE(referee.ObserveCpu(kOwner, generation, epoch, token));
  EXPECT_TRUE(referee.CpuBarrierSatisfied(kOwner, generation, epoch, true));
  EXPECT_FALSE(referee.CpuBarrierSatisfied(kOwner, generation, epoch + 1, true));
  referee.BeginClose();
  EXPECT_TRUE(referee.CpuBarrierSatisfied(kOwner, generation, epoch + 1, true));
}

TEST(GuestViewReferee, RevocationSignalsReaderWhileAnotherWriterIsOpen) {
  base::ScopedFD other_writer;
  ViewReferee referee(kOwner.view);
  ASSERT_TRUE(referee.OpenInputGate([&](int* ends, int flags) {
    if (pipe2(ends, flags) != 0) return -1;
    other_writer.reset(fcntl(ends[1], F_DUPFD_CLOEXEC, 0));
    return 0;
  }));
  ASSERT_TRUE(other_writer.is_valid());
  auto reader = referee.InputGuard();
  ASSERT_TRUE(reader);
  pollfd check{reader->get(), POLLIN, 0};
  EXPECT_EQ(0, poll(&check, 1, 0));
  referee.RevokeInputGate();
  EXPECT_FALSE(referee.InputGuard());
  EXPECT_FALSE(referee.OpenInputGate());
  EXPECT_EQ(1, poll(&check, 1, 0));
  EXPECT_TRUE(check.revents & POLLIN);
  EXPECT_FALSE(check.revents & POLLHUP);
}

TEST(GuestViewReferee, BufferedClaimOwnsAllTerminalData) {
  ViewReferee referee(kOwner.view);
  const auto a = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 1}, {});
  std::vector<ViewReferee::Claim> results;
  const auto b = referee.AdmitWithClaim({kOwner, 5, ViewReferee::Kind::kInteraction, 2},
      [&](const auto& claim) { results.push_back(claim); });
  EXPECT_TRUE(referee.ResolveWithClaim(b, {Outcome::kDelivered,
      ViewReferee::ActionResult{19, "offered", ProviderResult::kOk}}));
  EXPECT_FALSE(referee.ResolveWithClaim(b, {Outcome::kFailed,
      ViewReferee::ActionResult{42, "rejected:invalid", ProviderResult::kFailed}}));
  EXPECT_TRUE(results.empty());
  EXPECT_TRUE(referee.Resolve(a, Outcome::kRetired));
  ASSERT_EQ(1u, results.size());
  EXPECT_EQ(Outcome::kDelivered, results.front().outcome);
  ASSERT_TRUE(results.front().result);
  EXPECT_EQ(19u, results.front().result->dispatch_us);
  EXPECT_EQ("offered", results.front().result->outcome);
  EXPECT_EQ(ProviderResult::kOk, results.front().result->provider);
}

TEST(GuestViewReferee, EveryKindHasOneWinnerAcrossCloseAndSwitch) {
  for (auto kind : kKinds) for (bool close : {false, true})
      for (bool resolve_first : {false, true}) {
    SCOPED_TRACE(static_cast<int>(kind));
    SCOPED_TRACE(close);
    SCOPED_TRACE(resolve_first);
    ViewReferee referee(kOwner.view);
    std::vector<Outcome> outcomes;
    const auto ticket = referee.Admit({kOwner, 5, kind, 7},
        [&](Outcome outcome) { outcomes.push_back(outcome); });
    ASSERT_NE(0u, ticket);
    EXPECT_TRUE(referee.Pending(ticket));
    EXPECT_EQ(0u, referee.Admit({kOwner, 5, kind, 7}, {}));
    if (resolve_first) EXPECT_TRUE(referee.Resolve(ticket, Outcome::kDelivered));
    if (close) referee.BeginClose();
    else referee.Advance(kOwner, 6);
    EXPECT_FALSE(referee.Resolve(ticket, Outcome::kDelivered));
    EXPECT_FALSE(referee.Resolve(ticket, Outcome::kFailed));
    EXPECT_FALSE(referee.Pending(ticket));
    ASSERT_EQ(1u, outcomes.size());
    EXPECT_EQ(resolve_first ? Outcome::kDelivered : Outcome::kRetired, outcomes[0]);
    if (close) EXPECT_EQ(0u, referee.Admit({kOwner, 6, kind, 8}, {}));
  }
}
TEST(GuestViewReferee, AdvanceRetainsOnlyTheExactCurrentOwnerAndEpoch) {
  ViewReferee referee(kOwner.view);
  auto replacement = kOwner; ++replacement.document;
  unsigned retired = 0, delivered = 0;
  for (auto owner : {kOwner, replacement}) for (uint64_t epoch : {5u, 6u}) {
    referee.Admit({owner, epoch, ViewReferee::Kind::kFrame, epoch},
        [&](Outcome outcome) {
          if (outcome == Outcome::kRetired) ++retired;
          else ++delivered;
        });
  }
  EXPECT_EQ(0u, referee.Admit({Owner{9}, 6, ViewReferee::Kind::kFrame, 7}, {}));
  referee.Advance(replacement, 6);
  EXPECT_EQ(3u, retired);
  referee.BeginClose();
  EXPECT_EQ(4u, retired);
  EXPECT_EQ(0u, delivered);
}
TEST(GuestViewReferee, FrameAndLeaseAdmissionIsAtomicAgainstRetirementAndFailure) {
  ViewReferee referee(kOwner.view);
  const ViewReferee::Key frame{kOwner, 5, ViewReferee::Kind::kFrame, 1};
  const ViewReferee::Key lease{kOwner, 5, ViewReferee::Kind::kLease, 1};
  std::vector<Outcome> frames, leases;
  auto frame_effect = [&](Outcome outcome) { frames.push_back(outcome); };
  auto lease_effect = [&](Outcome outcome) { leases.push_back(outcome); };
  // A failed second admission must leave no first ticket to retire or deliver.
  auto invalid = frame; invalid.owner.view = 9;
  EXPECT_EQ((std::pair<ViewReferee::Ticket, ViewReferee::Ticket>{}),
      referee.AdmitPair(lease, lease_effect, invalid, frame_effect));
  auto pair = referee.AdmitPair(lease, lease_effect, frame, frame_effect);
  ASSERT_NE(0u, pair.first);
  ASSERT_NE(0u, pair.second);
  EXPECT_TRUE(referee.Resolve(pair.second, Outcome::kDelivered));
  referee.Advance(kOwner, 6);
  EXPECT_EQ((std::vector<Outcome>{Outcome::kDelivered}), frames);
  EXPECT_EQ((std::vector<Outcome>{Outcome::kRetired}), leases);
  referee.BeginClose();
  EXPECT_EQ((std::pair<ViewReferee::Ticket, ViewReferee::Ticket>{}),
      referee.AdmitPair(lease, lease_effect, frame, frame_effect));
  EXPECT_EQ(1u, frames.size());
  EXPECT_EQ(1u, leases.size());
}
TEST(GuestViewReferee, CommitAndCancellationKeepTheFirstOutcomeAcrossReentry) {
  for (bool cancel_first : {false, true}) for (bool admitted : {false, true}) {
    ViewReferee referee(kOwner.view);
    std::vector<Outcome> outcomes;
    unsigned native = 0;
    auto ticket = referee.Admit({kOwner, 5, ViewReferee::Kind::kPublication, 7},
        [&](Outcome outcome) {
          outcomes.push_back(outcome);
          referee.BeginClose();
          EXPECT_FALSE(referee.Resolve(1, Outcome::kFailed));
        });
    if (cancel_first) EXPECT_TRUE(referee.Resolve(ticket, Outcome::kCancelled));
    EXPECT_EQ(!cancel_first && admitted, referee.Commit(ticket, [=] { return admitted; }, [&] {
      ++native;
      // Closing inside the native call cannot change its claimed outcome.
      referee.BeginClose();
      EXPECT_FALSE(referee.Resolve(ticket, Outcome::kCancelled));
    }));
    EXPECT_EQ(!cancel_first && admitted ? 1u : 0u, native);
    ASSERT_EQ(1u, outcomes.size());
    EXPECT_EQ(cancel_first ? Outcome::kCancelled :
        admitted ? Outcome::kDelivered : Outcome::kRetired, outcomes[0]);
  }
}
TEST(GuestViewReferee, ReentrantNativeCloseAndSwitchBoundariesFollowAllClaimedEffects) {
  ViewReferee referee(kOwner.view);
  std::vector<std::string> events;
  const auto ticket = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 1},
      [&](Outcome) { events.push_back("receipt"); });
  EXPECT_TRUE(referee.Commit(ticket, {}, [&] {
    events.push_back("native");
    referee.Advance(kOwner, 6);
    referee.Boundary([&] {
      events.push_back("configured");
      referee.Boundary([&] { events.push_back("nested"); });
    });
    referee.BeginClose();
    referee.Boundary([&] { events.push_back("closed"); });
    EXPECT_EQ((std::vector<std::string>{"native"}), events);
  }));
  EXPECT_EQ((std::vector<std::string>{"native", "receipt", "configured", "closed", "nested"}), events);
  referee.Boundary([&] { events.push_back("immediate"); });
  EXPECT_EQ("immediate", events.back());
}
TEST(GuestViewReferee, ReentrantResolveCannotOvertakeAnEarlierReadyReceipt) {
  ViewReferee referee(kOwner.view);
  std::vector<int> delivery;
  ViewReferee::Ticket c = 0;
  const auto a = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 1},
      [&](Outcome) {
        delivery.push_back(1);
        EXPECT_TRUE(referee.Resolve(c, Outcome::kDelivered));
      });
  const auto b = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 2},
      [&](Outcome) { delivery.push_back(2); });
  c = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 3},
      [&](Outcome) { delivery.push_back(3); });
  EXPECT_TRUE(referee.Resolve(b, Outcome::kDelivered));
  EXPECT_TRUE(delivery.empty());
  EXPECT_TRUE(referee.Resolve(a, Outcome::kDelivered));
  EXPECT_EQ((std::vector<int>{1, 2, 3}), delivery);
}
TEST(GuestViewReferee, AdvanceInsideNativeCommitCannotOvertakeClaimedReceipts) {
  ViewReferee referee(kOwner.view);
  std::vector<std::string> delivery;
  const auto admit = [&](uint64_t id, Outcome expected) {
    return referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, id},
        [&, id, expected](Outcome outcome) {
          EXPECT_EQ(expected, outcome);
          delivery.push_back(std::to_string(id));
        });
  };
  const auto a = admit(1, Outcome::kDelivered);
  const auto b = admit(2, Outcome::kDelivered);
  const auto c = admit(3, Outcome::kRetired);
  EXPECT_TRUE(referee.Resolve(b, Outcome::kDelivered));
  EXPECT_TRUE(referee.Commit(a, {}, [&] {
    delivery.push_back("native");
    referee.Advance(kOwner, 6);
    EXPECT_FALSE(referee.Pending(c));
    referee.Boundary([&] { delivery.push_back("configured"); });
    EXPECT_EQ((std::vector<std::string>{"native"}), delivery);
  }));
  EXPECT_EQ((std::vector<std::string>{"native", "1", "2", "3", "configured"}), delivery);
}
TEST(GuestViewReferee, NativeCleanupRemainsSynchronousInsideCommit) {
  ViewReferee referee(kOwner.view);
  std::vector<std::string> delivery;
  const auto action = referee.Admit({kOwner, 5, ViewReferee::Kind::kInteraction, 1},
      [&](Outcome outcome) {
        EXPECT_EQ(Outcome::kDelivered, outcome);
        delivery.push_back("receipt");
      });
  const auto held = referee.AdmitNativeCleanup({kOwner, 5, ViewReferee::Kind::kHeldTouch, 1},
      [&](Outcome outcome) {
        EXPECT_EQ(Outcome::kRetired, outcome);
        delivery.push_back("cleanup");
        referee.Boundary([&] { delivery.push_back("closed"); });
      });
  ASSERT_NE(0u, held);
  EXPECT_TRUE(referee.Commit(action, {}, [&] {
    referee.BeginClose();
    EXPECT_EQ((std::vector<std::string>{"cleanup"}), delivery);
  }));
  EXPECT_EQ((std::vector<std::string>{"cleanup", "receipt", "closed"}), delivery);
  EXPECT_FALSE(referee.Resolve(held, Outcome::kDelivered));
}
TEST(GuestViewReferee, TerminalDrainPreservesNativeResultsAndOrdersMissingReceipts) {
  for (bool peer_closed : {false, true}) {
    ViewReferee referee(kOwner.view);
    std::vector<ViewReferee::Action> delivered;
    for (uint64_t id : {1u, 2u}) {
      stream::InteractionData input{id, kOwner.document, 5, 0, 7, 0, "app", "key", {}, "{}"};
      ASSERT_TRUE(referee.AdmitInteraction(Feature::kStream, kOwner, input,
          [&](ViewReferee::Action action) { delivered.push_back(std::move(action)); }));
      if (id == 2) {
        input.outcome = "accepted"; input.dispatch_us = 42;
        EXPECT_EQ(ViewReferee::Receipt::kPending,
            referee.ResolveInteraction(Feature::kStream, kOwner, input));
      }
    }
    referee.BeginClose(true);
    EXPECT_FALSE(referee.CompleteInteraction(1, ProviderResult::kCancelled, 17, kOwner));
    EXPECT_TRUE(delivered.empty());
    EXPECT_FALSE(referee.NextInteraction());
    referee.EndDrain(peer_closed);
    ASSERT_EQ(2u, delivered.size());
    EXPECT_EQ(peer_closed ? "retired" : "cancelled-unobserved", delivered[0].input.outcome);
    EXPECT_EQ("accepted", delivered[1].input.outcome);
    EXPECT_EQ(42u, delivered[1].input.dispatch_us);
    referee.EndDrain(peer_closed);
    EXPECT_EQ(2u, delivered.size());
  }
}
TEST(GuestViewReferee, ReentrantSdkTerminalDrainKeepsReceiverThroughOrderedReceipts) {
  ViewReferee referee(kOwner.view);
  std::vector<std::string> delivery;
  bool receiver = true;
  const auto receive = [&](ViewReferee::Action action) {
    EXPECT_TRUE(receiver);
    delivery.push_back(std::to_string(action.input.id) + ':' + action.input.outcome);
    if (action.input.id == 1) {
      referee.EndDrain(true, [&] {
        receiver = false;
        delivery.push_back("closed");
      });
      EXPECT_TRUE(receiver);
    }
  };
  stream::InteractionData first{1, kOwner.document, 5, 0, 7, 0, "app", "key", {}, "{}"};
  auto second = first;
  second.id = 2;
  auto third = first;
  third.id = 3;
  for (const auto& action : {first, second, third})
    ASSERT_TRUE(referee.AdmitInteraction(Feature::kStream, kOwner, action, receive));
  second.outcome = "accepted";
  second.dispatch_us = 42;
  EXPECT_EQ(ViewReferee::Receipt::kPending, referee.ResolveInteraction(Feature::kStream, kOwner, second));
  EXPECT_FALSE(referee.CompleteInteraction(2, ProviderResult::kRetired, 99, kOwner));
  first.outcome = "accepted";
  first.dispatch_us = 41;
  EXPECT_EQ(ViewReferee::Receipt::kReady, referee.ResolveInteraction(Feature::kStream, kOwner, first));
  EXPECT_EQ((std::vector<std::string>{"1:accepted", "2:accepted", "3:retired", "closed"}), delivery);
  EXPECT_FALSE(receiver);
}
TEST(GuestViewReferee, LiveTransportCancellationCannotStrandOrderedReceipts) {
  ViewReferee referee(kOwner.view);
  std::vector<ViewReferee::Action> delivered;
  const auto deliver = [&](ViewReferee::Action action) { delivered.push_back(std::move(action)); };
  auto current = kOwner;
  ++current.document;
  stream::InteractionData stale{1, kOwner.document, 5, 0, 7, 0, "agent", "ax", {}, "{}"};
  stream::InteractionData live{2, current.document, 6, 0, 9, 0, "app", "key", {}, "{}"};
  ASSERT_TRUE(referee.AdmitInteraction(Feature::kAccessibility, kOwner, stale, deliver));
  ASSERT_TRUE(referee.AdmitInteraction(Feature::kStream, current, live, deliver));
  EXPECT_FALSE(referee.CompleteInteraction(2, ProviderResult::kOk, 11, current));
  live.outcome = "accepted";
  live.dispatch_us = 42;
  EXPECT_EQ(ViewReferee::Receipt::kPending, referee.ResolveInteraction(Feature::kStream, current, live));
  ASSERT_TRUE(referee.CompleteInteraction(1, ProviderResult::kCancelled, 17, current));
  ASSERT_EQ(2u, delivered.size());
  EXPECT_EQ(kOwner, delivered[0].owner);
  EXPECT_EQ("retired", delivered[0].input.outcome);
  EXPECT_EQ(0u, delivered[0].input.dispatch_us);
  EXPECT_EQ("accepted", delivered[1].input.outcome);
  EXPECT_EQ(42u, delivered[1].input.dispatch_us);
  EXPECT_FALSE(referee.CompleteInteraction(1, ProviderResult::kCancelled, 18, current));
  live.id = 3;
  live.outcome.clear();
  live.dispatch_us = 0;
  ASSERT_TRUE(referee.AdmitInteraction(Feature::kStream, current, live, deliver));
  ASSERT_TRUE(referee.CompleteInteraction(3, ProviderResult::kCancelled, 50, current));
  ASSERT_EQ(3u, delivered.size());
  EXPECT_EQ("cancelled-unobserved", delivered[2].input.outcome);
  EXPECT_EQ(50u, delivered[2].input.dispatch_us);
}
TEST(GuestViewReferee, CpuObservationRequiresTheExactEligibleLiveEpochAndToken) {
  ViewReferee referee(kOwner.view);
  referee.ArmCpu(kOwner, 5, 9);
  EXPECT_FALSE(referee.HasCpu(kOwner, 5, 9));
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 5, 9, 1));
  EXPECT_TRUE(referee.CpuPicture(kOwner, 5, 9, 1));
  EXPECT_FALSE(referee.CpuPicture(kOwner, 5, 9, 1));
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 5, 8, 1));
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 4, 9, 1));
  auto other = kOwner; ++other.document;
  EXPECT_FALSE(referee.ObserveCpu(other, 5, 9, 1));
  referee.ForgetCpu(other, 1);
  referee.ForgetCpu(kOwner, 1);
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 5, 9, 1));
  EXPECT_TRUE(referee.CpuPicture(kOwner, 5, 9, 2));
  EXPECT_TRUE(referee.ObserveCpu(kOwner, 5, 9, 2));
  EXPECT_TRUE(referee.HasCpu(kOwner, 5, 9));
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 5, 9, 2));
  referee.ArmCpu(kOwner, 5, 9);
  EXPECT_TRUE(referee.HasCpu(kOwner, 5, 9));
  referee.Advance(kOwner, 6);
  EXPECT_FALSE(referee.HasCpu(kOwner, 5, 9));
  referee.ArmCpu(kOwner, 6, 9);
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 6, 9, 2));
  EXPECT_TRUE(referee.CpuPicture(kOwner, 6, 9, 3));
  referee.ArmCpu(kOwner, 6, 10);
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 6, 9, 3));
  EXPECT_TRUE(referee.CpuPicture(kOwner, 6, 10, 4));
  referee.BeginClose();
  referee.ArmCpu(kOwner, 6, 10);
  EXPECT_FALSE(referee.ObserveCpu(kOwner, 6, 10, 4));
  EXPECT_FALSE(referee.HasCpu(kOwner, 6, 10));
}
TEST(GuestViewReferee, RecoveryMembershipUsesEveryCurrentProducingViewsOwnObservation) {
  ViewReferee a(1), b(2);
  const Owner owner_b{2, 2, 3, 4};
  a.ArmCpu(kOwner, 5, 9);
  a.CpuPicture(kOwner, 5, 9, 1);
  b.ArmCpu(owner_b, 5, 9);
  a.BeginClose();
  EXPECT_FALSE(a.ObserveCpu(kOwner, 5, 9, 1));
  EXPECT_FALSE(b.HasCpu(owner_b, 5, 9));
  EXPECT_TRUE(b.CpuPicture(owner_b, 5, 9, 1));
  EXPECT_TRUE(b.ObserveCpu(owner_b, 5, 9, 1));
  EXPECT_TRUE(b.HasCpu(owner_b, 5, 9));
}
}  // namespace
}  // namespace alloy::guest
