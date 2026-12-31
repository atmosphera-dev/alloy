// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/session/session.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/providers.h"
#include "brave/alloy/guest/session/control_queue.h"
#include "brave/alloy/guest/session/event_scope.h"
#include "brave/alloy/guest/session/extensions.h"
#include "brave/alloy/status/data_readiness.h"
#include "brave/alloy/guest/session/view_referee.h"
#include "cef/include/internal/alloy_guest_navigation_types.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <cstring>
#include <utility>

#include "testing/gtest/include/gtest/gtest.h"
#include "base/functional/bind.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/task_environment.h"

namespace alloy::guest {
namespace {
SessionId Id(uint8_t byte = 1) {
  SessionId id = {};
  id[0] = byte;
  return id;
}
ProtectionReport Facts() {
  ProtectionReport report;
  report.bootstrap_before_engine = true;
  report.inherited_handles_closed = true;
  report.runtime_supervision = true;
  return report;
}
Session Active() {
  Session session;
  EXPECT_TRUE(session.Prepared(Facts()));
  EXPECT_TRUE(session.Accept(Protection::kUnavailable, true));
  EXPECT_TRUE(session.Activate());
  return session;
}
class Channel {
 public:
  Channel() { EXPECT_EQ(0, socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds)); }
  ~Channel() { close(fds[0]); close(fds[1]); }
  int fds[2] = {-1, -1};
};
size_t OpenDescriptors() {
  DIR* directory = opendir("/proc/self/fd");
  EXPECT_NE(nullptr, directory);
  size_t count = 0;
  while (auto* entry = readdir(directory))
    if (entry->d_name[0] != '.') ++count;
  closedir(directory);
  return count;
}

TEST(GuestProtocol, ExplicitBigEndianEnvelopeRoundTrips) {
  Envelope input{Message::kNavigate, Id(), 0x1020304050607080,
                  {11, 12, 13, 14}, std::string("a\0b", 3)};
  std::vector<uint8_t> wire;
  ASSERT_TRUE(Encode(input, &wire));
  EXPECT_EQ(kEnvelopeSize + 3, wire.size());
  EXPECT_EQ(0x10, wire[32]);
  EXPECT_EQ(0x80, wire[39]);
  Envelope output;
  ASSERT_TRUE(Decode(wire, &output));
  EXPECT_EQ(input.message, output.message);
  EXPECT_EQ(input.session, output.session);
  EXPECT_EQ(input.owner, output.owner);
  EXPECT_EQ(input.payload, output.payload);
}
TEST(GuestProtocol, VersionFlagsLengthUnknownKindAndZeroIdentityFailClosed) {
  Envelope input{Message::kHello, Id(), 1, {}, "fixture"};
  std::vector<uint8_t> wire;
  ASSERT_TRUE(Encode(input, &wire));
  Envelope output;
  for (size_t offset : {size_t{0}, size_t{5}, size_t{7}, size_t{8}, size_t{12}}) {
    auto bad = wire;
    bad[offset] = 255;
    EXPECT_FALSE(Decode(bad, &output)) << offset;
  }
  wire.resize(kEnvelopeSize - 1);
  EXPECT_FALSE(Decode(wire, &output));
  input.session = {};
  EXPECT_FALSE(Encode(input, &wire));
  input.session = Id();
  input.sequence = 0;
  EXPECT_FALSE(Encode(input, &wire));
}
TEST(GuestProtocol, FieldsRejectTrailingAndTruncatedInputWithoutPartialResult) {
  std::string payload;
  ASSERT_TRUE(PackFields({"one", std::string("\0two", 4)}, &payload));
  std::vector<std::string> fields;
  ASSERT_TRUE(UnpackFields(payload, 2, &fields));
  EXPECT_EQ(std::string("\0two", 4), fields[1]);
  EXPECT_FALSE(UnpackFields(payload, 1, &fields));
  EXPECT_FALSE(UnpackFields(payload.substr(0, payload.size() - 1), 2, &fields));
  EXPECT_EQ("one", fields[0]);
  EXPECT_FALSE(PackFields({std::string(kMaxControlPayload, 'x')}, &payload));
}

TEST(GuestProtocol, GuardTrafficSettingsPreserveManagedProvenance) {
  const GuardTrafficSettings settings = {{{true, true, false},
                                          {false, false, true},
                                          {true, false, true},
                                          {false, false, false}}};
  std::string wire;
  ASSERT_TRUE(PackGuardTrafficSettings(settings, &wire));
  GuardTrafficSettings received = {};
  ASSERT_TRUE(UnpackGuardTrafficSettings(wire, &received));
  EXPECT_EQ(settings, received);
  EXPECT_FALSE(UnpackGuardTrafficSettings(wire + 'x', &received));
  EXPECT_EQ(settings, received);
}

TEST(GuestProtocol, GuardBlockEventPreservesDropCountAndSubscription) {
  const GuardBlockEvent event{42, 1, 0, 2, "https://blocked.example/",
                              "ResolveHost", UINT32_MAX, 0, 0};
  std::string wire;
  ASSERT_TRUE(PackGuardBlockEvent(event, &wire));
  GuardBlockEvent received;
  ASSERT_TRUE(UnpackGuardBlockEvent(wire, &received));
  EXPECT_EQ(event, received);

  ASSERT_TRUE(PackFields({"42", "1", "0", "2", "blocked.example", "ResolveHost",
                          "4294967296", "0", "0"}, &wire));
  EXPECT_FALSE(UnpackGuardBlockEvent(wire, &received));
  ASSERT_TRUE(PackFields({"0", "1", "0", "2", "blocked.example", "ResolveHost",
                          "0", "0", "0"}, &wire));
  EXPECT_FALSE(UnpackGuardBlockEvent(wire, &received));
  EXPECT_EQ(event, received);
}

TEST(GuestProtocol, ReadinessPreservesProviderAndDictionaryEvidence) {
  using status::DataProvider;
  using status::DataState;
  status::DataReadinessSnapshot snapshot;
  snapshot.providers[static_cast<size_t>(DataProvider::kLocalDataFiles)] =
      {DataState::kReady, 7, "1.2.3"};
  snapshot.providers[static_cast<size_t>(DataProvider::kSpellcheckDictionary)] =
      {DataState::kLoading, 13, std::nullopt};
  snapshot.dictionaries.emplace(
      "en-US", status::ProviderReadiness{DataState::kReady, 4, std::nullopt});
  snapshot.dictionaries.emplace(
      "fr", status::ProviderReadiness{DataState::kLoading, 2, std::nullopt});
  std::string wire;
  ASSERT_TRUE(PackStatusReadiness(19, snapshot, &wire));
  uint64_t subscription = 0;
  status::DataReadinessSnapshot received;
  ASSERT_TRUE(UnpackStatusReadiness(wire, &subscription, &received));
  EXPECT_EQ(19u, subscription);
  EXPECT_EQ(snapshot.providers, received.providers);
  EXPECT_EQ(snapshot.dictionaries, received.dictionaries);
  EXPECT_FALSE(UnpackStatusReadiness(wire + 'x', &subscription, &received));
}

TEST(GuestProtocol, ReadinessObserverRetiresOnUnbindReplacementAndClose) {
  StatusSubscription slot;
  const auto first = slot.Replace(true);
  ASSERT_TRUE(first);
  EXPECT_TRUE(slot.Matches(*first));
  EXPECT_EQ(0u, slot.Replace(false));
  EXPECT_FALSE(slot.Matches(*first));
  EXPECT_FALSE(slot.Matches(0));
  const auto second = slot.Replace(true);
  ASSERT_TRUE(second);
  EXPECT_GT(*second, *first);
  EXPECT_FALSE(slot.Matches(*first));
  EXPECT_TRUE(slot.Matches(*second));
  slot.Retire();
  EXPECT_FALSE(slot.Matches(*second));
  EXPECT_FALSE(slot.Replace(true));
}

TEST(GuestProtocol, StatusRequestsKeepTheirSessionOrViewAuthority) {
  EXPECT_TRUE(IsSessionScopedCall(Feature::kStatus, kGetStatusReadiness));
  EXPECT_TRUE(IsSessionScopedCall(Feature::kStatus, kObserveStatusReadiness));
  EXPECT_FALSE(IsSessionScopedCall(Feature::kStatus, kGetStatusProtection));
  EXPECT_TRUE(IsSessionScopedCall(Feature::kCertificates, "answer"));
  EXPECT_FALSE(IsViewScopedCall(Feature::kCertificates, "answer"));
  EXPECT_TRUE(IsViewScopedCall(Feature::kStatus, kGetStatusProtection));
  EXPECT_FALSE(IsViewScopedCall(Feature::kStatus, kGetStatusReadiness));
}

TEST(GuestProtocol, ProtectionPreservesNativeValuesAndRejectsInvalidModes) {
  const StatusProtection protection{true, 1, 2, true, 1, true, false, 2};
  std::string wire;
  ASSERT_TRUE(PackStatusProtection(protection, &wire));
  StatusProtection received;
  ASSERT_TRUE(UnpackStatusProtection(wire, &received));
  EXPECT_EQ(protection, received);
  EXPECT_FALSE(UnpackStatusProtection("19000000", &received));
}

TEST(GuestProtocol, GuardParentalPolicyPreservesDenyOnlyMaskAndClear) {
  const GuardParentalPolicy policy{1u << 5, {"example.test", "127.0.0.1"}};
  std::string wire;
  ASSERT_TRUE(PackGuardParentalPolicy(policy, &wire));
  GuardParentalPolicy received;
  ASSERT_TRUE(UnpackGuardParentalPolicy(wire, &received));
  EXPECT_EQ(policy, received);
  ASSERT_TRUE(PackFields({"512", "0", ""}, &wire));
  EXPECT_FALSE(UnpackGuardParentalPolicy(wire, &received));
  EXPECT_EQ(policy, received);
  ASSERT_TRUE(PackGuardParentalPolicy({}, &wire));
  ASSERT_TRUE(UnpackGuardParentalPolicy(wire, &received));
  EXPECT_EQ(GuardParentalPolicy{}, received);
}

TEST(GuestProtocol, ControlFieldsAreNotLimitedToOneSocketPacket) {
  // Chromium's pinned URL limit is 2 MiB, not a 16-bit string/packet limit.
  std::string payload;
  ASSERT_TRUE(PackFields({std::string(192 * 1024, 'x')}, &payload));
  Envelope input{Message::kNavigate, Id(), 1, {1, 1, 1, 1}, payload};
  std::vector<uint8_t> bytes;
  ASSERT_TRUE(Encode(input, &bytes));
  Envelope output;
  ASSERT_TRUE(Decode(bytes, &output));
  EXPECT_EQ(input.payload, output.payload);
}
TEST(GuestProtocol, NonblockingChunkedControlPreservesEnvelopeAndSequence) {
  Channel channel;
  ASSERT_EQ(0, fcntl(channel.fds[0], F_SETFL, O_NONBLOCK));
  ASSERT_EQ(0, fcntl(channel.fds[1], F_SETFL, O_NONBLOCK));
  Peer sender(Id()), receiver(Id());
  Envelope input{Message::kNavigate, {}, 0, {1, 2, 3, 4}, {}};
  ASSERT_TRUE(PackFields({std::string(2 * 1024 * 1024, 'x')}, &input.payload));
  bool sent = false, received = false;
  Envelope output;
  while (!sent || !received) {
    if (!sent) {
      sent = sender.Send(channel.fds[0], input);
      if (!sent) {
        ASSERT_EQ(EAGAIN, errno);
      }
    }
    if (!received) {
      received = receiver.Receive(channel.fds[1], &output);
      if (!received) {
        ASSERT_EQ(EAGAIN, errno);
      }
    }
  }
  EXPECT_EQ(1u, output.sequence);
  EXPECT_EQ(input.payload, output.payload);
  ASSERT_TRUE(sender.Send(channel.fds[0], {Message::kClose, {}, 0, {}, {}}));
  ASSERT_TRUE(receiver.Receive(channel.fds[1], &output));
  EXPECT_EQ(2u, output.sequence);
  EXPECT_EQ(Message::kClose, output.message);
}
TEST(GuestProtocol, PeerRejectsWrongSessionAndRepeatedSequence) {
  Channel channel;
  Peer peer(Id());
  Envelope output;
  EXPECT_TRUE(SendEnvelope(channel.fds[0], {Message::kHello, Id(2), 1, {}, {}}));
  EXPECT_FALSE(peer.Receive(channel.fds[1], &output));
  EXPECT_TRUE(SendEnvelope(channel.fds[0], {Message::kHello, Id(), 1, {}, {}}));
  EXPECT_TRUE(peer.Receive(channel.fds[1], &output));
  EXPECT_TRUE(SendEnvelope(channel.fds[0], {Message::kHello, Id(), 1, {}, {}}));
  EXPECT_FALSE(peer.Receive(channel.fds[1], &output));
}
TEST(GuestProtocol, UnexpectedTransferredHandlesAreClosedNotInterpretedAsIds) {
  Channel channel;
  int handle = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(handle, 0);
  size_t before = OpenDescriptors();
  std::vector<uint8_t> wire;
  ASSERT_TRUE(Encode({Message::kHello, Id(), 1, {}, {}}, &wire));
  iovec io = {wire.data(), wire.size()};
  alignas(cmsghdr) char ancillary[CMSG_SPACE(sizeof(int))] = {};
  msghdr message = {};
  message.msg_iov = &io;
  message.msg_iovlen = 1;
  message.msg_control = ancillary;
  message.msg_controllen = sizeof(ancillary);
  cmsghdr* cmsg = CMSG_FIRSTHDR(&message);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &handle, sizeof(handle));
  ASSERT_EQ(static_cast<ssize_t>(wire.size()), sendmsg(channel.fds[0], &message, 0));
  Envelope output;
  EXPECT_FALSE(ReceiveEnvelope(channel.fds[1], &output));
  EXPECT_EQ(before, OpenDescriptors());
  close(handle);
}
TEST(GuestSession, FactsAndExplicitAcceptancePrecedeAdmission) {
  Session session;
  EXPECT_FALSE(session.CreateView());
  EXPECT_FALSE(session.Activate());
  auto report = Facts();
  report.bootstrap_before_engine = false;
  EXPECT_FALSE(session.Prepared(report));
  EXPECT_TRUE(session.Prepared(Facts()));
  EXPECT_FALSE(session.CreateView());
  EXPECT_FALSE(session.Accept(Protection::kDataWritesDenied, true));
  EXPECT_FALSE(session.Accept(Protection::kUnavailable, false));
  EXPECT_TRUE(session.Accept(Protection::kUnavailable, true));
  EXPECT_FALSE(session.Accept(Protection::kUnavailable, true));
  EXPECT_TRUE(session.Activate());
  EXPECT_TRUE(session.CreateView());
}
TEST(GuestSession, IndependentSessionsShareNoOwners) {
  auto first = Active();
  auto second = Active();
  auto view = first.CreateView();
  ASSERT_TRUE(view);
  EXPECT_FALSE(second.Owns(*view));
  auto other_view = first.CreateView();
  ASSERT_TRUE(other_view);
  EXPECT_NE(view->view, other_view->view);
  EXPECT_TRUE(first.Owns(*view));
}
TEST(GuestSession, NavigationAndStreamRecoveryRetireOriginalGeneration) {
  auto session = Active();
  auto view = session.CreateView();
  ASSERT_TRUE(view);
  auto document = session.Navigate(view->view);
  ASSERT_TRUE(document);
  EXPECT_FALSE(session.Owns(*view));
  EXPECT_TRUE(session.Owns(*document));
  auto recovery = session.RestartStream(view->view);
  ASSERT_TRUE(recovery);
  EXPECT_EQ(document->document, recovery->document);
  EXPECT_GT(recovery->generation, document->generation);
  EXPECT_FALSE(session.Owns(*document));
  EXPECT_TRUE(session.Owns(*recovery));
  EXPECT_TRUE(session.RetireView(view->view));
  EXPECT_FALSE(session.Owns(*recovery));
  EXPECT_FALSE(session.Navigate(view->view));
}
TEST(GuestSession, ClientObservesNativeDocumentsNotEnqueuedUrls) {
  auto session = Active();
  auto view = session.CreateView();
  ASSERT_TRUE(view);
  Owner native{view->view, 101, 20, 2};
  EXPECT_TRUE(session.Observe(native));
  EXPECT_FALSE(session.Observe(native));
  EXPECT_FALSE(session.Observe({view->view, 100, 21, 3}));
  EXPECT_FALSE(session.Owns(*view));
  EXPECT_TRUE(session.Owns(native));
  Owner recovery = native;
  ++recovery.generation;
  EXPECT_TRUE(session.ObserveGeneration(recovery));
  EXPECT_FALSE(session.Owns(native));
  EXPECT_TRUE(session.Owns(recovery));
  EXPECT_FALSE(session.ObserveGeneration(native));
  ++recovery.request;
  ++recovery.generation;
  EXPECT_FALSE(session.ObserveGeneration(recovery));
}
TEST(GuestSession, CloseFenceRefusesQueuedAdmissionAndCannotResurrectOwners) {
  auto session = Active();
  auto view = session.CreateView();
  ASSERT_TRUE(view);
  EXPECT_TRUE(session.BeginClose());
  EXPECT_FALSE(session.BeginClose());
  EXPECT_FALSE(session.CreateView());
  EXPECT_FALSE(session.Navigate(view->view));
  EXPECT_FALSE(session.RestartStream(view->view));
  EXPECT_FALSE(session.Owns(*view));
  session.Closed();
  EXPECT_FALSE(session.Prepared(Facts()));
  EXPECT_FALSE(session.Accept(Protection::kUnavailable, true));
}
TEST(GuestSession, ClosingControlAdmitsReceiptsAndBarriersButNotOrdinaryTraffic) {
  auto session = Active();
  EXPECT_TRUE(session.CanDispatchControl(Message::kViewCreated));
  ASSERT_TRUE(session.BeginClose());
  for (auto message : {Message::kExtensionEvent, Message::kViewClosed,
                       Message::kClosed, Message::kFailure})
    EXPECT_TRUE(session.CanDispatchControl(message));
  for (auto message : {Message::kExtensionReply, Message::kExtensionResource,
                       Message::kExtensionViewOffer, Message::kViewCreated,
                       Message::kDocumentStarted, Message::kTitle})
    EXPECT_FALSE(session.CanDispatchControl(message));
}
TEST(GuestSession, FailureRetiresEveryOutstandingOwner) {
  auto session = Active();
  auto first = session.CreateView();
  auto second = session.CreateView();
  session.Fail();
  EXPECT_EQ(State::kFailed, session.state());
  EXPECT_FALSE(session.Owns(*first));
  EXPECT_FALSE(session.Owns(*second));
  EXPECT_FALSE(session.Activate());
}
TEST(GuestSession, NavigationOwnershipIsIndependentOfGpuStreamRecovery) {
  Owner navigation{1, 2, 3, 4};
  Owner recovered = navigation;
  ++recovered.generation;
  EXPECT_TRUE(SameNavigation(navigation, recovered));
  ++recovered.document;
  EXPECT_FALSE(SameNavigation(navigation, recovered));
  recovered = navigation;
  ++recovered.request;
  EXPECT_FALSE(SameNavigation(navigation, recovered));
}
TEST(GuestSession, QueuedNavigationSurvivesCrashOrGpuGenerationRetirement) {
  auto session = Active();
  auto view = session.CreateView();
  auto document = session.Navigate(view->view);
  ASSERT_TRUE(document);
  Owner request = *document;
  ++request.request;
  ASSERT_TRUE(session.RestartStream(view->view));
  EXPECT_FALSE(session.Owns(*document));
  EXPECT_TRUE(session.CanNavigate(request));
  // The guest has started another document, and the app does not know it yet.
  // This was refused until 0.3.7, and the last command of the app was lost.
  ASSERT_TRUE(session.Navigate(view->view));
  EXPECT_TRUE(session.CanNavigate(request));
}
TEST(GuestSession, RetiredViewsNeverAdmitQueuedNavigation) {
  auto session = Active();
  auto view = session.CreateView();
  ASSERT_TRUE(view);
  EXPECT_TRUE(session.CanNavigate(*view));
  session.RetireView(view->view);
  EXPECT_FALSE(session.CanNavigate(*view));
  auto other = session.CreateView();
  ASSERT_TRUE(other);
  session.BeginClose();
  EXPECT_FALSE(session.CanNavigate(*other));
}
TEST(GuestNavigationOutcome, CrashThenLateNativeCompletionHasExactlyOneOutcome) {
  NavigationOutcome outcome;
  Owner first{1, 2, 3, 4};
  EXPECT_FALSE(outcome.Begin(first));
  Owner crashed = first;
  ++crashed.generation;
  ASSERT_TRUE(outcome.Finish(crashed));
  EXPECT_FALSE(outcome.Finish(crashed));
  EXPECT_FALSE(outcome.Begin({1, 3, 4, 6}));
  EXPECT_FALSE(outcome.Finish(first));
  EXPECT_TRUE(outcome.Finish({1, 3, 4, 6}));
}
TEST(GuestNavigationOutcome, CompletedLoadNeverAlsoAbortsOnRendererCrash) {
  NavigationOutcome outcome;
  Owner first{1, 2, 3, 4};
  outcome.Begin(first);
  EXPECT_TRUE(outcome.Finish(first));
  ++first.generation;
  EXPECT_FALSE(outcome.Finish(first));
  EXPECT_FALSE(outcome.Begin({1, 3, 4, 6}));
}
TEST(GuestNavigationOutcome, ReplacementCancelsOnlyAnUncompletedOriginal) {
  NavigationOutcome outcome;
  Owner first{1, 2, 3, 4}, second{1, 3, 4, 5};
  outcome.Begin(first);
  EXPECT_EQ(first, outcome.Begin(second));
  EXPECT_FALSE(outcome.Finish(first));
  EXPECT_TRUE(outcome.Finish(second));
  EXPECT_FALSE(outcome.Finish(second));
  outcome.Begin(first);
  outcome.Retire();
  EXPECT_FALSE(outcome.Finish(first));
}
TEST(GuestNavigationControl, EveryCommandRoundTripsAndUnknownValuesFail) {
  for (auto control : {NavigationControl::kBack, NavigationControl::kForward,
                       NavigationControl::kReload, NavigationControl::kReloadIgnoreCache,
                       NavigationControl::kStop}) {
    std::string wire;
    ASSERT_TRUE(PackNavigationControl(control, &wire));
    // Start from a different value, so the result must come from the wire.
    auto received = control == NavigationControl::kStop ? NavigationControl::kBack
                                                        : NavigationControl::kStop;
    ASSERT_TRUE(UnpackNavigationControl(wire, &received));
    EXPECT_EQ(control, received);
  }
  std::string wire;
  auto received = NavigationControl::kStop;
  for (const std::vector<std::string>& fields : std::vector<std::vector<std::string>>{
           {""}, {"Back"}, {"back "}, {"back", "back"}, {}}) {
    ASSERT_TRUE(PackFields(fields, &wire));
    EXPECT_FALSE(UnpackNavigationControl(wire, &received));
  }
  EXPECT_EQ(NavigationControl::kStop, received);
}
TEST(GuestRendererGone, LostDocumentRoundTripsAndOtherPayloadsFail) {
  for (uint64_t document : {uint64_t{0}, uint64_t{7}, std::numeric_limits<uint64_t>::max()})
    EXPECT_EQ(document, UnpackLostDocument(PackLostDocument(document)));
  for (const auto* payload : {"", "-1", "07", " 7", "7 ", "18446744073709551616"})
    EXPECT_FALSE(UnpackLostDocument(payload)) << payload;
}
TEST(GuestRendererGone, MessageIsPartOfTheProtocol) {
  Channel channel;
  Peer guest(Id()), app(Id());
  ASSERT_TRUE(guest.Send(channel.fds[0], {Message::kRendererGone, {}, 0, {1, 2, 3, 4},
                                          PackLostDocument(2)}));
  Envelope received;
  ASSERT_TRUE(app.Receive(channel.fds[1], &received));
  EXPECT_EQ(Message::kRendererGone, received.message);
  EXPECT_EQ((Owner{1, 2, 3, 4}), received.owner);
  EXPECT_EQ(2u, UnpackLostDocument(received.payload));
}
TEST(GuestAdvertsHidden, MessageIsPartOfTheProtocol) {
  Channel channel;
  Peer guest(Id()), app(Id());
  ASSERT_TRUE(guest.Send(channel.fds[0], {Message::kAdvertsHidden, {}, 0, {1, 2, 3, 4}, {}}));
  Envelope received;
  ASSERT_TRUE(app.Receive(channel.fds[1], &received));
  EXPECT_EQ(Message::kAdvertsHidden, received.message);
  EXPECT_EQ((Owner{1, 2, 3, 4}), received.owner);
}
TEST(GuestNavigationControl, OnlyStopHasNoRequest) {
  for (auto control : {NavigationControl::kBack, NavigationControl::kForward,
                       NavigationControl::kReload, NavigationControl::kReloadIgnoreCache}) {
    EXPECT_TRUE(ValidNavigationControl(control, 1));
    EXPECT_FALSE(ValidNavigationControl(control, 0));
    EXPECT_FALSE(ValidNavigationControl(control, kNativeRequestBit));
  }
  EXPECT_TRUE(ValidNavigationControl(NavigationControl::kStop, 0));
  EXPECT_FALSE(ValidNavigationControl(NavigationControl::kStop, 1));
}
TEST(GuestNavigationControl, CompletionFollowsWhatTheCallStarted) {
  EXPECT_EQ(NavigationStart::kMainFrame, ClassifyNavigationStart(true, true));
  // A tagged request that is already gone completes through its tag.
  EXPECT_EQ(NavigationStart::kMainFrame, ClassifyNavigationStart(true, false));
  EXPECT_EQ(NavigationStart::kSubframesOnly, ClassifyNavigationStart(false, true));
  EXPECT_EQ(NavigationStart::kNothing, ClassifyNavigationStart(false, false));
}
TEST(GuestNavigationLoad, IsWantedUntilItsCompletionIsUsedOrDropped) {
  int reported = 0;
  auto completion = [&reported] {
    return base::BindOnce([](int* reported, int status) { *reported = status; }, &reported);
  };
  // Stop, a newer request and close report the older one.
  base::OnceCallback<void(int)> stopped = completion();
  EXPECT_TRUE(LoadStillWanted(stopped));
  EXPECT_EQ(0, reported);
  std::move(stopped).Run(-3);
  EXPECT_EQ(-3, reported);
  EXPECT_FALSE(LoadStillWanted(stopped));
  // A started native navigation takes the completion over.
  base::OnceCallback<void(int)> started = completion();
  started.Reset();
  EXPECT_FALSE(LoadStillWanted(started));
}
TEST(GuestNavigationStatus, OnlyAnUncommittedRequestCanEndWithItsRenderer) {
  constexpr int kAborted = -3, kConnectionRefused = -102;
  EXPECT_EQ(ALLOY_GUEST_NAVIGATION_RENDERER_CRASHED, NavigationEndStatus(false, true, kAborted));
  EXPECT_EQ(ALLOY_GUEST_NAVIGATION_RENDERER_CRASHED, NavigationEndStatus(false, true, 0));
  EXPECT_EQ(kAborted, NavigationEndStatus(false, false, kAborted));
  EXPECT_EQ(kConnectionRefused, NavigationEndStatus(true, false, kConnectionRefused));
  EXPECT_EQ(0, NavigationEndStatus(true, true, 0));
}
TEST(GuestNavigationTitle, DiffersByTextAndByDocument) {
  EXPECT_TRUE(TitleDiffers(std::nullopt, 1, "one"));
  EXPECT_TRUE(TitleDiffers(std::nullopt, 1, ""));
  const SentTitle sent{1, "one"};
  EXPECT_FALSE(TitleDiffers(sent, 1, "one"));
  EXPECT_TRUE(TitleDiffers(sent, 1, "two"));
  EXPECT_TRUE(TitleDiffers(sent, 1, ""));
  EXPECT_TRUE(TitleDiffers(sent, 2, "one"));
}
TEST(GuestNavigationState, RoundTripsAndRejectsMalformedFlags) {
  for (int flags = 0; flags < 8; ++flags) {
    const NavigationState state{flags ? "https://example.test/#part" : "",
                                (flags & 1) != 0, (flags & 2) != 0, (flags & 4) != 0};
    std::string wire;
    ASSERT_TRUE(PackNavigationState(state, &wire));
    NavigationState received{"other", !state.can_go_back, !state.can_go_forward,
                             !state.is_loading};
    ASSERT_TRUE(UnpackNavigationState(wire, &received));
    EXPECT_EQ(state, received);
  }
  const NavigationState original{"kept", true, false, true};
  NavigationState received = original;
  std::string wire;
  for (const std::vector<std::string>& fields : std::vector<std::vector<std::string>>{
           {"url", "1", "0"}, {"url", "1", "0", "2"}, {"url", "", "0", "0"},
           {"url", "0", "true", "0"}, {"url", "0", "0", "0", "0"}}) {
    ASSERT_TRUE(PackFields(fields, &wire));
    EXPECT_FALSE(UnpackNavigationState(wire, &received));
  }
  EXPECT_EQ(original, received);
}
TEST(GuestNavigationState, WireMessagesAreKnownAndStateEndsWithTheSession) {
  for (auto message : {Message::kNavigationControl, Message::kNavigationState}) {
    std::vector<uint8_t> wire;
    Envelope received;
    ASSERT_TRUE(Encode({message, Id(), 1, {1, 0, 0, 1}, "payload"}, &wire));
    ASSERT_TRUE(Decode(wire, &received));
    EXPECT_EQ(message, received.message);
  }
  auto session = Active();
  EXPECT_TRUE(session.CanDispatchControl(Message::kNavigationState));
  ASSERT_TRUE(session.BeginClose());
  EXPECT_FALSE(session.CanDispatchControl(Message::kNavigationState));
}
TEST(GuestControlQueue, NavigationStateKeepsOnlyTheLatestBehindItsCauses) {
  ControlQueue queue;
  Owner first{1, 1, 1, 1}, replaced{1, 2, 2, 2}, second{2, 2, 2, 1};
  queue.Push({Message::kNavigationState, {}, 0, first, "old"});
  queue.Push({Message::kNavigationState, {}, 0, second, "other view"});
  queue.Push({Message::kDocumentStarted, {}, 0, replaced, {}});
  queue.Push({Message::kNavigationComplete, {}, 0, replaced, "200"});
  queue.Push({Message::kNavigationState, {}, 0, replaced, "latest"});
  std::vector<std::pair<Message, std::string>> sent;
  for (; !queue.empty(); queue.pop_front())
    sent.emplace_back(queue.front().message, queue.front().payload);
  EXPECT_EQ((std::vector<std::pair<Message, std::string>>{
                {Message::kNavigationState, "other view"}, {Message::kDocumentStarted, ""},
                {Message::kNavigationComplete, "200"}, {Message::kNavigationState, "latest"}}),
            sent);
}
// An app must know the address of a document before it hears that it is hidden.
TEST(GuestControlQueue, ALaterStateNeverReplacesOneFromBeforeTheHiding) {
  ControlQueue queue;
  const Owner page{1, 1, 1, 1}, other{2, 1, 1, 1};
  queue.Push({Message::kNavigationState, {}, 0, page, "address"});
  queue.Push({Message::kNavigationState, {}, 0, other, "other view"});
  queue.Push({Message::kAdvertsHidden, {}, 0, page, "hidden"});
  queue.Push({Message::kNavigationState, {}, 0, page, "loaded"});
  queue.Push({Message::kNavigationState, {}, 0, page, "latest"});
  queue.Push({Message::kNavigationState, {}, 0, other, "other latest"});
  std::vector<std::string> sent;
  for (; !queue.empty(); queue.pop_front()) sent.push_back(queue.front().payload);
  EXPECT_EQ((std::vector<std::string>{"address", "hidden", "latest", "other latest"}), sent);
}
TEST(GuestControlQueue, NavigationStateBeingSentNeverChanges) {
  ControlQueue queue;
  Owner owner{1, 1, 1, 1};
  queue.Push({Message::kNavigationState, {}, 0, owner, "in-flight"});
  queue.Push({Message::kNavigationState, {}, 0, owner, "new"}, true);
  queue.Push({Message::kNavigationState, {}, 0, owner, "newest"}, true);
  ASSERT_EQ(2u, queue.size());
  EXPECT_EQ("in-flight", queue.front().payload);
  queue.pop_front();
  EXPECT_EQ("newest", queue.front().payload);
}
// Apps ask something to learn that they have heard every state until then.
TEST(GuestControlQueue, ALaterStateNeverReplacesOneFromBeforeAnAnswer) {
  base::test::SingleThreadTaskEnvironment tasks;
  ControlQueue queue;
  const std::pair<Message, std::string> produced[] = {
      {Message::kNavigationState, "before"}, {Message::kExtensionReply, "answer"},
      {Message::kNavigationState, "after"}};
  for (const auto& [message, payload] : produced) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce([](ControlQueue* queue, Message message, std::string payload) {
          queue->Push({message, {}, 0, Owner{1, 1, 1, 1}, std::move(payload)});
        }, base::Unretained(&queue), message, payload));
  }
  for (const auto& [message, payload] : produced) {
    // However often the host turns while the app is slow, nothing joins the queue.
    for (int turn = 0; turn < 10; ++turn) queue.Pump();
    ASSERT_EQ(1u, queue.size());
    EXPECT_EQ(message, queue.front().message);
    EXPECT_EQ(payload, queue.front().payload);
    queue.pop_front();
  }
}
TEST(GuestControlQueue, SlowConsumerStopsFurtherProducerBatches) {
  base::test::SingleThreadTaskEnvironment tasks;
  ControlQueue queue;
  int batches = 0;
  for (int task = 0; task < 10000; ++task) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce([](ControlQueue* queue, int* batches) {
          ++*batches;
          queue->Push({Message::kActive, {}, 0, {}, {}});
        }, base::Unretained(&queue), base::Unretained(&batches)));
  }
  for (int attempt = 0; attempt < 10000; ++attempt) {
    queue.Pump();
  }
  EXPECT_EQ(1, batches);
  EXPECT_EQ(1u, queue.size());
  queue.pop_front();
  EXPECT_TRUE(queue.CanProduce());
  queue.Pump();
  EXPECT_EQ(2, batches);
  // Pending tasks capture local owners. Retire them before those owners die.
  while (!queue.empty()) queue.pop_front();
  tasks.RunUntilIdle();
}
TEST(GuestControlQueue, InterleavedTitlesCoalesceButReliableControlStaysOrdered) {
  ControlQueue queue;
  Owner first{1, 1, 1, 1}, second{2, 2, 2, 1};
  queue.Push({Message::kTitle, {}, 0, first, "old"});
  queue.Push({Message::kTitle, {}, 0, second, "other"});
  queue.Push({Message::kNavigationComplete, {}, 0, first, "200"});
  queue.Push({Message::kTitle, {}, 0, first, "latest"});
  EXPECT_EQ(3u, queue.size());
  EXPECT_EQ("latest", queue.front().payload);
  queue.pop_front();
  EXPECT_EQ("other", queue.front().payload);
  queue.pop_front();
  EXPECT_EQ(Message::kNavigationComplete, queue.front().message);
}
TEST(GuestControlQueue, PartiallySentFramesNeverChange) {
  ControlQueue queue;
  Owner owner{1, 1, 1, 1};
  queue.Push({Message::kTitle, {}, 0, owner, "in-flight"});
  queue.Push({Message::kTitle, {}, 0, owner, "new"}, true);
  queue.Push({Message::kTitle, {}, 0, owner, "newest"}, true);
  EXPECT_EQ(2u, queue.size());
  EXPECT_EQ("in-flight", queue.front().payload);
  queue.pop_front();
  EXPECT_EQ("newest", queue.front().payload);
}
TEST(GuestControlQueue, DrainedOutputReadsCommandsBeforeProducingAgain) {
  base::test::SingleThreadTaskEnvironment tasks;
  ControlQueue queue;
  Channel channel;
  int batches = 0;
  auto produce = [&] {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce([](ControlQueue* queue, int* batches) {
          ++*batches;
          queue->Push({Message::kTitle, {}, 0, {1, 1, 1, 1}, "busy"});
        }, base::Unretained(&queue), base::Unretained(&batches)));
  };
  produce();
  queue.Pump(channel.fds[0]);
  ASSERT_EQ(1, batches);
  queue.pop_front();
  produce();
  Peer app(Id()), host(Id());
  ASSERT_TRUE(app.Send(channel.fds[1], {Message::kClose, {}, 0, {}, {}}));
  queue.Pump(channel.fds[0]);
  EXPECT_EQ(1, batches);
  EXPECT_TRUE(queue.empty());
  Envelope command;
  ASSERT_TRUE(host.Receive(channel.fds[0], &command));
  EXPECT_EQ(Message::kClose, command.message);
  queue.Pump(channel.fds[0]);
  EXPECT_EQ(2, batches);
}
TEST(GuestProviders, UnsupportedNeverInvokesNativeFallback) {
  auto session = Active();
  auto owner = session.CreateView();
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                       [](std::function<void()> task) { task(); });
  providers.Admit();
  for (auto feature : {Feature::kLinuxLock, Feature::kStream, Feature::kMedia,
                        Feature::kIntegration, Feature::kAccessibility,
                        Feature::kNamespaceLock, Feature::kCapture}) {
    EXPECT_FALSE(providers.Available(feature));
    int count = 0;
    providers.Invoke(feature, *owner, "fixture", {},
                      [&](ProviderResult result, std::string value) {
      ++count;
      EXPECT_EQ(ProviderResult::kUnavailable, result);
      EXPECT_TRUE(value.empty());
    });
    EXPECT_EQ(1, count);
  }
}
TEST(GuestProviders, GuardCommandsBelongToTheAdmittedSession) {
  std::deque<std::function<void()>> posted;
  ProviderReply complete;
  Providers providers(
      [](const Owner&) { return true; }, [](uint64_t view) { return Owner{view, 2, 3, 4}; },
      [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  ASSERT_TRUE(providers.Install(Feature::kGuard, Provider{
      [&](const Owner& owner, const std::string& operation,
          const std::string&, ProviderReply reply) {
        EXPECT_EQ(Owner{}, owner);
        EXPECT_EQ(kGetGuardTraffic, operation);
        complete = std::move(reply);
      }}));
  std::vector<ProviderResult> results;
  auto reply = [&](ProviderResult result, std::string) {
    results.push_back(result);
  };
  providers.Invoke(Feature::kGuard, {}, kGetGuardTraffic, {}, reply);
  providers.Admit();
  const Owner view{1, 2, 3, 4};
  providers.Invoke(Feature::kGuard, view, kGetGuardTraffic, {}, reply);
  EXPECT_FALSE(complete);
  EXPECT_EQ((std::vector{ProviderResult::kCancelled, ProviderResult::kCancelled}),
            results);

  providers.Invoke(Feature::kGuard, {}, kGetGuardTraffic, {}, reply);
  ASSERT_TRUE(complete);
  providers.Cancel(view);
  providers.CancelView(view.view);
  complete(ProviderResult::kOk, "native-snapshot");
  ASSERT_EQ(posted.size(), 1u);
  posted.front()();
  posted.pop_front();
  ASSERT_EQ(results.size(), 3u);
  EXPECT_EQ(ProviderResult::kOk, results.back());

  providers.Invoke(Feature::kGuard, {}, kGetGuardTraffic, {}, reply);
  providers.Close();
  ASSERT_EQ(results.size(), 4u);
  EXPECT_EQ(ProviderResult::kCancelled, results.back());
}

TEST(GuestProviders, LateAndDuplicateRepliesStayWithOriginalOwner) {
  auto session = Active();
  auto owner = session.CreateView();
  ProviderReply delayed;
  std::deque<std::function<void()>> posted;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                       [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  ASSERT_TRUE(providers.Install(Feature::kStream, StreamProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
    delayed = std::move(reply);
  })));
  providers.Admit();
  int replies = 0;
  providers.Invoke(Feature::kStream, *owner, "fixture", {},
      [&](ProviderResult result, std::string value) {
    ++replies;
    EXPECT_EQ(ProviderResult::kCancelled, result);
    EXPECT_TRUE(value.empty());
  });
  delayed(ProviderResult::kOk, "old pixels");
  delayed(ProviderResult::kOk, "duplicate");
  EXPECT_EQ(0, replies);
  session.Navigate(owner->view);
  while (!posted.empty()) {
    auto task = std::move(posted.front());
    posted.pop_front();
    task();
  }
  EXPECT_EQ(1, replies);
}
// Capture calls belong to the view (their hosts/brokers enforce exact inner
// stream/document ownership), so an outer-owner navigation or stream restart
// neither refuses nor cancels them; document-scoped calls on other features
// still end.
constexpr char kBinding[] = "microphone-packet";    // IsViewScopedCall
constexpr char kDocument[] = "input";               // document-scoped (kStream)
TEST(GuestProviders, BindingCallsSurviveNavigationAndRestart) {
  ASSERT_TRUE(IsViewScopedCall(Feature::kCapture, kBinding));
  ASSERT_FALSE(IsViewScopedCall(Feature::kStream, kDocument));
  auto session = Active();
  const auto blank = session.CreateView();
  ASSERT_TRUE(blank);
  std::deque<std::function<void()>> posted;
  std::vector<std::pair<std::string, ProviderReply>> held;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                      [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  ASSERT_TRUE(providers.Install(Feature::kCapture, CaptureProvider(
      [&](const Owner&, const std::string& operation, const std::string&,
          ProviderReply reply) { held.emplace_back(operation, std::move(reply)); })));
  ASSERT_TRUE(providers.Install(Feature::kStream, StreamProvider(
      [&](const Owner&, const std::string& operation, const std::string&,
          ProviderReply reply) { held.emplace_back(operation, std::move(reply)); })));
  providers.Admit();
  std::map<std::string, std::vector<ProviderResult>> results;
  const auto invoke = [&](const std::string& name, Feature feature,
                          const std::string& operation) {
    providers.Invoke(feature, *blank, operation, {},
        [&results, name](ProviderResult result, std::string) {
          results[name].push_back(result);
        });
  };
  const auto navigate = [&] {  // As the host does at DidStartNavigation.
    providers.Cancel(*session.Find(blank->view));
    ASSERT_TRUE(session.Navigate(blank->view));
  };
  const auto drain = [&] {
    while (!posted.empty()) {
      auto task = std::move(posted.front());
      posted.pop_front();
      task();
    }
  };
  invoke("bound-before", Feature::kCapture, kBinding);
  invoke("document-before", Feature::kStream, kDocument);
  navigate();
  // Sent before the app observed the navigation: still the blank owner.
  invoke("bound-after", Feature::kCapture, kBinding);
  invoke("document-after", Feature::kStream, kDocument);
  providers.Cancel(*session.Find(blank->view));
  ASSERT_TRUE(session.RestartStream(blank->view));
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results["document-before"]);
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results["document-after"]);
  EXPECT_FALSE(results.contains("bound-before"));
  EXPECT_FALSE(results.contains("bound-after"));
  for (auto& [operation, reply] : held) {
    if (operation == kBinding) reply(ProviderResult::kOk, {});
  }
  drain();
  EXPECT_EQ((std::vector{ProviderResult::kOk}), results["bound-before"]);
  EXPECT_EQ((std::vector{ProviderResult::kOk}), results["bound-after"]);
  // The view's retirement ends its binding calls once.
  held.clear();
  invoke("bound-retired", Feature::kCapture, kBinding);
  ASSERT_EQ(1u, held.size());
  providers.CancelView(blank->view);
  ASSERT_TRUE(session.RetireView(blank->view));
  held.front().second(ProviderResult::kOk, {});
  drain();
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results["bound-retired"]);
  invoke("bound-gone", Feature::kCapture, kBinding);
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results["bound-gone"]);
}
// The start of an endpoint and its settings, sent before the app has heard of a
// navigation, run once for the document of now. A refused start would leave the
// app with an endpoint that it cannot start again.
TEST(GuestProviders, EndpointSetupRunsForTheDocumentOfNow) {
  const std::pair<Feature, const char*> setup[] = {
      {Feature::kStream, "start"}, {Feature::kStream, "configure"},
      {Feature::kAccessibility, "start"}, {Feature::kAccessibility, "resync"},
      {Feature::kAccessibility, "taken"}, {Feature::kAccessibility, "pause"},
      {Feature::kAccessibility, "resume"},
      {Feature::kIntegration, "start"}, {Feature::kIntegration, "stop"},
      {Feature::kIntegration, "clipboard-changed"},
      {Feature::kMedia, "start"}, {Feature::kMedia, "clock"}};
  const std::pair<Feature, const char*> content[] = {
      {Feature::kStream, "input"}, {Feature::kStream, "presentation-timing"},
      {Feature::kStream, "picture-observed"}, {Feature::kAccessibility, "action"},
      {Feature::kIntegration, "ui"}, {Feature::kIntegration, "complete-ui"},
      {Feature::kIntegration, "respond"}, {Feature::kIntegration, "read"}};
  auto session = Active();
  const auto view = session.CreateView();
  ASSERT_TRUE(view);
  const auto known = session.Navigate(view->view);
  ASSERT_TRUE(known);
  std::deque<std::function<void()>> posted;
  std::vector<std::pair<std::string, Owner>> received;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t id) { return session.Find(id); },
                      [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  for (auto feature : {Feature::kStream, Feature::kAccessibility,
                       Feature::kIntegration, Feature::kMedia}) {
    ASSERT_TRUE(providers.Install(feature, Provider{
        [&](const Owner& owner, const std::string& operation, const std::string&,
            ProviderReply reply) {
          received.emplace_back(operation, owner);
          reply(ProviderResult::kOk, {});
        }}));
  }
  providers.Admit();
  providers.Cancel(*known);
  const auto replacement = session.Navigate(view->view);
  ASSERT_TRUE(replacement);
  std::vector<ProviderResult> results;
  const auto invoke = [&](Feature feature, const char* operation) {
    received.clear(); results.clear();
    providers.Invoke(feature, *known, operation, {},
        [&](ProviderResult result, std::string) { results.push_back(result); });
    while (!posted.empty()) {
      auto task = std::move(posted.front());
      posted.pop_front();
      task();
    }
  };
  for (const auto& [feature, operation] : setup) {
    SCOPED_TRACE(operation);
    invoke(feature, operation);
    ASSERT_EQ(1u, received.size());
    EXPECT_EQ(operation, received.front().first);
    EXPECT_EQ(*replacement, received.front().second);
    EXPECT_EQ((std::vector{ProviderResult::kOk}), results);
  }
  for (const auto& [feature, operation] : content) {
    SCOPED_TRACE(operation);
    EXPECT_FALSE(IsViewScopedCall(feature, operation));
    invoke(feature, operation);
    EXPECT_TRUE(received.empty());
    EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results);
  }
  ASSERT_TRUE(session.RetireView(view->view));
  for (const auto& [feature, operation] : setup) {
    SCOPED_TRACE(operation);
    invoke(feature, operation);
    EXPECT_TRUE(received.empty());
    EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results);
  }
}
// Capture resources (rings and frames) are view-scoped so outer-owner
// navigation does not cancel in-flight replies or release frames early, while
// non-resource capture operations with an FD are still refused.
TEST(GuestProviders, PlayoutReferenceRingIsAViewScopedResource) {
  for (const char* operation :
       {kPlayoutReferenceRingOperation, kPlayoutReferencePacketOperation,
        kPlayoutReferenceMarkOperation, kPlayoutReferenceDetachOperation,
        kMicrophoneRingOperation, kCameraFrameOperation, kDisplayFrameOperation,
        kDisplayAudioRingOperation}) {
    EXPECT_TRUE(IsViewScopedCall(Feature::kCapture, operation)) << operation;
  }
  EXPECT_TRUE(IsCaptureResource(Feature::kCapture, kPlayoutReferenceRingOperation));
  EXPECT_TRUE(IsCaptureResource(Feature::kCapture, kMicrophoneRingOperation));
  EXPECT_FALSE(IsCaptureResource(Feature::kCapture, kMicrophoneCatalogOperation));
  auto session = Active();
  const auto view = session.CreateView();
  ASSERT_TRUE(view);
  const Owner stale = *view;
  ASSERT_TRUE(session.Navigate(view->view));
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t id) { return session.Find(id); },
                      [](std::function<void()> task) { task(); });
  auto capture = CaptureProvider(
      [](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
        reply(ProviderResult::kOk, {});
      });
  std::vector<std::string> received;
  capture.resource_call = [&](const Owner&, const std::string& operation,
                              const std::string&, ProviderReply reply,
                              base::ScopedFD fd) {
    received.push_back(operation);
    reply(fd.is_valid() ? ProviderResult::kOk : ProviderResult::kFailed, {});
  };
  ASSERT_TRUE(providers.Install(Feature::kCapture, std::move(capture)));
  providers.Admit();
  std::map<std::string, std::vector<ProviderResult>> results;
  for (const char* operation :
       {kPlayoutReferenceRingOperation, kMicrophoneRingOperation,
        kMicrophoneCatalogOperation}) {
    int pipe_ends[2];
    ASSERT_EQ(0, pipe(pipe_ends));
    close(pipe_ends[1]);
    providers.Invoke(Feature::kCapture, stale, operation, {},
        [&results, operation](ProviderResult result, std::string) {
          results[operation].push_back(result);
        }, {}, base::ScopedFD(pipe_ends[0]));
  }
  EXPECT_EQ((std::vector<std::string>{kPlayoutReferenceRingOperation,
                                      kMicrophoneRingOperation}),
            received);
  EXPECT_EQ((std::vector{ProviderResult::kOk}),
            results[kPlayoutReferenceRingOperation]);
  EXPECT_EQ((std::vector{ProviderResult::kOk}),
            results[kMicrophoneRingOperation]);
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}),
            results[kMicrophoneCatalogOperation]);
}
// A binding call admitted across a navigation, whose view then retired
// without CancelView, ends at completion; and only plain calls are
// binding-scoped: a guarded one keeps its owner.
TEST(GuestProviders, BindingCallsEndWithTheViewAndStayPlain) {
  auto session = Active();
  const auto view = session.CreateView();
  ASSERT_TRUE(view);
  ASSERT_TRUE(session.Navigate(view->view));
  std::deque<std::function<void()>> posted;
  ProviderReply delayed;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t id) { return session.Find(id); },
                      [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  auto capture = CaptureProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
        delayed = std::move(reply);
      });
  capture.guarded_call = [](const Owner&, const std::string&, const std::string&,
                            ProviderReply reply, DeliveryCheck) {
    reply(ProviderResult::kOk, {});
  };
  ASSERT_TRUE(providers.Install(Feature::kCapture, std::move(capture)));
  providers.Admit();
  std::vector<ProviderResult> results;
  providers.Invoke(Feature::kCapture, *view, kBinding, {},
      [&](ProviderResult result, std::string) { results.push_back(result); });
  ASSERT_TRUE(delayed);
  ASSERT_TRUE(session.RetireView(view->view));
  delayed(ProviderResult::kOk, "late");
  ASSERT_EQ(1u, posted.size());
  posted.front()();
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results);
  const auto other = session.CreateView();
  ASSERT_TRUE(other);
  const Owner stale = *other;
  ASSERT_TRUE(session.Navigate(other->view));
  providers.Invoke(Feature::kCapture, stale, kBinding, {},
      [&](ProviderResult result, std::string) { results.push_back(result); },
      [] { return true; });
  EXPECT_EQ((std::vector{ProviderResult::kCancelled, ProviderResult::kRetired}), results);
}
// The app side of Note (6): a matched reply to a view-scoped call reaches
// its caller while the view lives, whatever the current document.
TEST(GuestExtensions, SettledReplyFollowsTheCallsScope) {
  ExtensionReplies::Pending document{{1, 1, 1, 1}, Feature::kCapture, {}, false};
  ExtensionReplies::Pending binding{{1, 1, 1, 1}, Feature::kCapture, {}, true};
  // The owner moved (a navigation), the view lives.
  EXPECT_EQ(ProviderResult::kCancelled,
            SettleExtensionReply(document, ProviderResult::kOk, false, true));
  EXPECT_EQ(ProviderResult::kRetired,
            SettleExtensionReply(document, ProviderResult::kRetired, false, true));
  EXPECT_EQ(ProviderResult::kOk,
            SettleExtensionReply(binding, ProviderResult::kOk, false, true));
  EXPECT_EQ(ProviderResult::kFailed,
            SettleExtensionReply(binding, ProviderResult::kFailed, false, true));
  // The view is gone.
  EXPECT_EQ(ProviderResult::kCancelled,
            SettleExtensionReply(binding, ProviderResult::kOk, false, false));
  // The owner is current.
  EXPECT_EQ(ProviderResult::kOk,
            SettleExtensionReply(document, ProviderResult::kOk, true, true));
}
// Clarification 8: a finished capture binding frees its view's slot, and
// only its own; another view's or feature's sink stays.
TEST(GuestExtensions, OnlyTheAttachedSinkDetachesItsSlot) {
  class Sink final : public ExtensionSink {
   public:
    void Event(Owner, std::string, std::string) override {}
    void Resource(stream::Resource) override {}
    void OwnerChanged(Owner) override {}
    void ViewRetired(uint64_t) override {}
    void Retire() override {}
    void Wait() override {}
  };
  auto old_binding = std::make_shared<Sink>();
  auto binding = std::make_shared<Sink>();
  auto other_view = std::make_shared<Sink>();
  auto media = std::make_shared<Sink>();
  ExtensionSinks sinks;
  sinks[{1, Feature::kCapture}] = binding;
  sinks[{2, Feature::kCapture}] = other_view;
  sinks[{1, Feature::kMedia}] = media;
  EXPECT_FALSE(DetachExtensionSink(sinks, 1, Feature::kCapture, old_binding.get()));
  EXPECT_FALSE(DetachExtensionSink(sinks, 1, Feature::kCapture, nullptr));
  EXPECT_FALSE(DetachExtensionSink(sinks, 3, Feature::kCapture, binding.get()));
  EXPECT_EQ(3u, sinks.size());
  EXPECT_TRUE(DetachExtensionSink(sinks, 1, Feature::kCapture, binding.get()));
  EXPECT_FALSE(sinks.contains({1, Feature::kCapture}));
  EXPECT_EQ(other_view, (sinks[{2, Feature::kCapture}]));
  EXPECT_EQ(media, (sinks[{1, Feature::kMedia}]));
  EXPECT_FALSE(DetachExtensionSink(sinks, 1, Feature::kCapture, binding.get()));
}
TEST(GuestProviders, OnlyItsReplacementTakesOverAnAttachedSink) {
  class Sink final : public ExtensionSink {
   public:
    explicit Sink(const ExtensionSink* replaces = nullptr) : replaces_(replaces) {}
    void Event(Owner, std::string, std::string) override {}
    void Resource(stream::Resource) override {}
    void OwnerChanged(Owner) override {}
    void ViewRetired(uint64_t) override {}
    void Retire() override {}
    void Wait() override {}
    bool Replaces(const ExtensionSink* attached) override {
      return replaces_ && attached == replaces_;
    }
   private:
    const ExtensionSink* const replaces_;
  };
  auto first = std::make_shared<Sink>();
  auto stranger = std::make_shared<Sink>();
  auto next = std::make_shared<Sink>(first.get());
  ExtensionSinks sinks;
  EXPECT_TRUE(AttachExtensionSink(sinks, 1, Feature::kDevTools, first));
  EXPECT_FALSE(AttachExtensionSink(sinks, 1, Feature::kDevTools, stranger));
  EXPECT_EQ(first, (sinks[{1, Feature::kDevTools}]));
  EXPECT_TRUE(AttachExtensionSink(sinks, 2, Feature::kDevTools, stranger));
  EXPECT_TRUE(AttachExtensionSink(sinks, 1, Feature::kDevTools, next));
  EXPECT_EQ(next, (sinks[{1, Feature::kDevTools}]));
  // The finished sink's own detach can't free its replacement's slot.
  EXPECT_FALSE(DetachExtensionSink(sinks, 1, Feature::kDevTools, first.get()));
  EXPECT_EQ(2u, sinks.size());
}
TEST(GuestProviders, ViewScopedEventsOutliveTheirDocumentButNotTheView) {
  for (const char* operation : {"message-part", "detached"}) {
    EXPECT_TRUE(DeliversExtensionEvent(Feature::kDevTools, operation, true, false));
    EXPECT_TRUE(DeliversExtensionEvent(Feature::kDevTools, operation, true, true));
    EXPECT_FALSE(DeliversExtensionEvent(Feature::kDevTools, operation, false, true));
  }
  EXPECT_TRUE(DeliversExtensionEvent(Feature::kCapture, capture::kMicrophoneEnd, true, false));
  EXPECT_FALSE(DeliversExtensionEvent(Feature::kCapture, capture::kMicrophoneEnd, false, true));
  EXPECT_FALSE(DeliversExtensionEvent(Feature::kCapture, capture::kMicrophoneStop, true, false));
  EXPECT_TRUE(DeliversExtensionEvent(Feature::kStream, "configured", true, true));
  EXPECT_FALSE(DeliversExtensionEvent(Feature::kStream, "configured", true, false));
}
TEST(GuestProviders, DevToolsCallsBelongToTheView) {
  for (const char* operation : {"attach", "send-part", "detach"}) {
    EXPECT_TRUE(IsViewScopedCall(Feature::kDevTools, operation)) << operation;
    EXPECT_FALSE(IsSessionScopedCall(Feature::kDevTools, operation)) << operation;
  }
  EXPECT_FALSE(IsViewScopedCall(Feature::kDevTools, ""));
}
TEST(GuestProviders, ReceiptBearingOperationsExcludeOrdinaryProviderCalls) {
  EXPECT_TRUE(HasInteractionReceipt(Feature::kStream, "input"));
  EXPECT_TRUE(HasInteractionReceipt(Feature::kStream, kGuardedInputOperation));
  EXPECT_TRUE(HasInteractionReceipt(Feature::kIntegration, "ui"));
  EXPECT_TRUE(HasInteractionReceipt(Feature::kIntegration, "complete-ui"));
  EXPECT_TRUE(HasInteractionReceipt(Feature::kIntegration, kGuardedPublicationOperation));
  EXPECT_TRUE(HasInteractionReceipt(Feature::kAccessibility, "action"));
  EXPECT_FALSE(HasInteractionReceipt(Feature::kStream, "presentation-timing"));
  EXPECT_FALSE(HasInteractionReceipt(Feature::kIntegration, "cancel-publication"));
  EXPECT_FALSE(HasInteractionReceipt(Feature::kAccessibility, "resync"));
  EXPECT_FALSE(HasInteractionReceipt(Feature::kMedia, "input"));
}
TEST(GuestProviders, ReceiptOperationWithoutNativeAdmissionIsCancelled) {
  auto session = Active();
  const auto owner = session.CreateView();
  ASSERT_TRUE(owner);
  std::deque<std::function<void()>> posted;
  ProviderReply delayed;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                      [&](std::function<void()> task) { posted.push_back(std::move(task)); });
  ASSERT_TRUE(providers.Install(Feature::kAccessibility, AccessibilityProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
        delayed = std::move(reply);
      })));
  providers.Admit();
  std::vector<ProviderResult> results;
  providers.Invoke(Feature::kAccessibility, *owner, "action", {},
      [&](ProviderResult result, std::string) { results.push_back(result); });
  ASSERT_TRUE(delayed);
  providers.Cancel(*owner);
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results);
  delayed(ProviderResult::kOk, {});
  ASSERT_EQ(1u, posted.size());
  posted.front()();
  EXPECT_EQ((std::vector{ProviderResult::kCancelled}), results);
}
TEST(GuestProviders, NavigationKeepsNativeWinnerBehindEarlierCrossFeatureAction) {
  auto session = Active();
  const auto view = session.CreateView();
  ASSERT_TRUE(view);
  const auto owner = session.Navigate(view->view);
  ASSERT_TRUE(owner);
  ViewReferee sdk(view->view), native(view->view);
  std::vector<std::string> received;
  uint64_t dispatch_us = 0;
  const auto receive = [&](ViewReferee::Action action) {
    received.push_back(action.input.outcome);
    if (action.input.id == 2) dispatch_us = action.input.dispatch_us;
  };
  const stream::InteractionData edit{1, owner->document, 5, 0, 7, 0, "app", "edit", {}, "{}"};
  const stream::InteractionData input{2, owner->document, 5, 0, 8, 0, "app", "key", {}, "{}"};
  ASSERT_TRUE(sdk.AdmitInteraction(Feature::kIntegration, *owner, edit, receive));
  ASSERT_TRUE(sdk.AdmitInteraction(Feature::kStream, *owner, input, receive));

  auto admit = [&](Feature feature, stream::InteractionData action, ProviderReply reply) {
    return native.AdmitNativeInteraction(feature, {*owner, 5, ViewReferee::Kind::kInteraction, action.id},
        [&, feature, action, reply](const ViewReferee::Claim& claim) mutable {
          action.outcome = claim.result ? claim.result->outcome : "retired";
          action.dispatch_us = claim.result ? claim.result->dispatch_us : 0;
          sdk.ResolveInteraction(feature, *owner, action);
          reply(ProviderResult::kOk, {});
        }, reply);
  };
  bool dispatched = false;
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                      [](std::function<void()> task) { task(); });
  ASSERT_TRUE(providers.Install(Feature::kIntegration, IntegrationProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
        EXPECT_NE(0u, admit(Feature::kIntegration, edit, std::move(reply)));
      })));
  ASSERT_TRUE(providers.Install(Feature::kStream, StreamProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
        const auto ticket = admit(Feature::kStream, input, std::move(reply));
        EXPECT_TRUE(native.CommitWithClaim(ticket, {ViewReferee::Outcome::kDelivered,
            ViewReferee::ActionResult{42, "accepted", ProviderResult::kOk}},
            {}, [&] { dispatched = true; }));
      })));
  providers.Admit();
  unsigned replies = 0;
  auto complete = [&](uint64_t id) {
    return [&, id](ProviderResult result, std::string) {
      ++replies;
      sdk.CompleteInteraction(id, result, 17, session.Find(view->view));
    };
  };
  providers.Invoke(Feature::kIntegration, *owner, "ui", {}, complete(edit.id));
  providers.Invoke(Feature::kStream, *owner, "input", {}, complete(input.id));
  ASSERT_TRUE(dispatched);
  ASSERT_TRUE(received.empty());

  // Navigation cancels provider transport before advancing the native owner.
  providers.Cancel(*owner);
  const auto replacement = session.Navigate(owner->view);
  ASSERT_TRUE(replacement);
  native.Advance(*replacement, 6);
  EXPECT_EQ((std::vector<std::string>{"retired", "accepted"}), received);
  EXPECT_EQ(42u, dispatch_us);
  EXPECT_EQ(2u, replies);
}
TEST(GuestProviders, CloseCancelsBeforeOwnerRetirementAndIsReentrant) {
  auto session = Active();
  auto owner = session.CreateView();
  ProviderReply delayed;
  auto providers = std::make_unique<Providers>(
      [&](const Owner& value) { return session.Owns(value); },
      [&](uint64_t view) { return session.Find(view); },
      [](std::function<void()> task) { task(); });
  ASSERT_TRUE(providers->Install(Feature::kCapture, CaptureProvider(
      [&](const Owner&, const std::string&, const std::string&, ProviderReply reply) {
    delayed = std::move(reply);
  })));
  providers->Admit();
  int replies = 0;
  providers->Invoke(Feature::kCapture, *owner, "fixture", {},
      [&](ProviderResult result, std::string) {
    ++replies;
    EXPECT_TRUE(session.Owns(*owner));
    EXPECT_EQ(ProviderResult::kCancelled, result);
    providers->Close();
  });
  providers->Close();
  session.BeginClose();
  providers.reset();
  delayed(ProviderResult::kOk, "too late");
  EXPECT_EQ(1, replies);
}

TEST(GuestProviders, OnlyALostConnectionEndsSinksAsDisconnected) {
  EXPECT_EQ(ViewEnd::kDisconnected, ViewEndForCancelReason("failed"));
  EXPECT_EQ(ViewEnd::kClosed, ViewEndForCancelReason("closed"));
  EXPECT_EQ(ViewEnd::kClosed, ViewEndForCancelReason("cancelled"));
}

TEST(GuestProviders, MicrophoneResourcePairRequiresExactCall) {
  const Owner owner{1, 2, 3, 4};
  const ExtensionRequest call{Feature::kCapture, 5, kMicrophoneRingOperation,
                              "lease metadata"};
  stream::Resource resource;
  resource.envelope.owner = owner;
  resource.handles.emplace_back();
  auto pair = [&](ExtensionRequest binding) {
    return PackExtension(binding, &resource.envelope.payload);
  };
  ASSERT_TRUE(pair({call.feature, call.id, call.operation, {}}));
  EXPECT_TRUE(IsCaptureResource(call.feature, call.operation));
  EXPECT_TRUE(IsCaptureResource(Feature::kCapture, kCameraFrameOperation));
  EXPECT_TRUE(IsCaptureResource(Feature::kCapture, kDisplayFrameOperation));
  EXPECT_TRUE(IsCaptureResource(Feature::kCapture, kDisplayAudioRingOperation));
  EXPECT_FALSE(IsCaptureResource(Feature::kMedia, kDisplayAudioRingOperation));
  EXPECT_FALSE(IsCaptureResource(Feature::kCapture, "display-audio-packet"));
  EXPECT_FALSE(IsCaptureResource(Feature::kMedia, call.operation));
  EXPECT_FALSE(IsCaptureResource(Feature::kMedia, kCameraFrameOperation));
  EXPECT_FALSE(IsCaptureResource(Feature::kCapture, "microphone-packet"));
  EXPECT_FALSE(IsCaptureResource(Feature::kCapture, "camera-started"));
  EXPECT_TRUE(MatchesResourcePair(resource, owner, call, 1));
  EXPECT_FALSE(MatchesResourcePair(resource, Owner{1, 2, 3, 9}, call, 1));
  EXPECT_FALSE(MatchesResourcePair(resource, owner, call, 0));
  ASSERT_TRUE(pair({call.feature, call.id + 1, call.operation, {}}));
  EXPECT_FALSE(MatchesResourcePair(resource, owner, call, 1));
  ASSERT_TRUE(pair({Feature::kMedia, call.id, call.operation, {}}));
  EXPECT_FALSE(MatchesResourcePair(resource, owner, call, 1));
  ASSERT_TRUE(pair({call.feature, call.id, "microphone-gap", {}}));
  EXPECT_FALSE(MatchesResourcePair(resource, owner, call, 1));
  ASSERT_TRUE(pair(call));
  EXPECT_FALSE(MatchesResourcePair(resource, owner, call, 1));
}

TEST(GuestProviders, OnlyAdmittedOwnerCanDispatchMicrophoneResource) {
  auto session = Active();
  const auto owner = session.CreateView();
  ASSERT_TRUE(owner);
  Providers providers([&](const Owner& value) { return session.Owns(value); },
                      [&](uint64_t view) { return session.Find(view); },
                      [](std::function<void()> task) { task(); });
  auto provider = CaptureProvider([](const Owner&, const std::string&,
                                     const std::string&, ProviderReply reply) {
    reply(ProviderResult::kFailed, {});
  });
  unsigned copied = 0;
  provider.resource_call = [&](const Owner& actual, const std::string& op,
                              const std::string& payload, ProviderReply reply,
                              base::ScopedFD fd) {
    EXPECT_EQ(actual, *owner);
    EXPECT_EQ(op, kMicrophoneRingOperation);
    EXPECT_EQ(payload, "lease");
    char sample = 0;
    EXPECT_EQ(1, read(fd.get(), &sample, 1));
    EXPECT_EQ('p', sample);
    ++copied;
    reply(ProviderResult::kOk, {});
  };
  ASSERT_TRUE(providers.Install(Feature::kCapture, std::move(provider)));
  providers.Admit();
  auto send = [&](Owner target, ProviderResult expected, unsigned copies) {
    int ends[2];
    ASSERT_EQ(0, pipe2(ends, O_CLOEXEC));
    base::ScopedFD reader(ends[0]), writer(ends[1]);
    ASSERT_EQ(1, write(writer.get(), "p", 1));
    bool replied = false;
    providers.Invoke(Feature::kCapture, target, kMicrophoneRingOperation, "lease",
        [&](ProviderResult actual, std::string) {
          EXPECT_EQ(expected, actual);
          EXPECT_EQ(copies, copied);
          replied = true;
        }, {}, std::move(reader));
    EXPECT_TRUE(replied);
  };
  send(*owner, ProviderResult::kOk, 1);
  // Capture resources are view-scoped (PR #37 #6/#8): an outer-owner
  // navigation still admits them while the view lives; retiring the view
  // cancels them.
  ASSERT_TRUE(session.Navigate(owner->view));
  send(*owner, ProviderResult::kOk, 2);
  ASSERT_TRUE(session.RetireView(owner->view));
  send(*owner, ProviderResult::kCancelled, 2);
}
}  // namespace
}  // namespace alloy::guest
