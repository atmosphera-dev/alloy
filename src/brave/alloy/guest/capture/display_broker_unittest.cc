// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_broker.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{1, 1, 1, 1};
const VideoStreamFormat kInitial{{1280, 720, VideoPixelFormat::kArgb8888}, 30};
const DisplaySource kScreen{"pipewire-node-42", "Screen 1",
                            DisplaySurface::kMonitor};

class TestProvider final : public DisplayProvider {
 public:
  void OnCaptureRequest(const DisplayRequestInfo& info,
                        std::shared_ptr<DisplayConsent> value) override {
    EXPECT_EQ(kOwner.document, info.owner.document);
    request_ids.push_back(info.owner.request);
    events.push_back("request");
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    EXPECT_EQ(request_ids.back(), id);
    events.push_back("request-ended");
    outcomes.push_back(outcome);
    if (outcome == CaptureRequestOutcome::kCancelled) {
      cancelled.push_back(reason);
    }
  }
  void OnVideoStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<VideoStreamStart> start) override {
    EXPECT_EQ(kScreen, info.source);
    EXPECT_EQ(request_ids.back(), info.request_id);
    EXPECT_NE(info.request_id, info.owner.generation);
    stream_id = info.owner.generation;
    events.push_back("start");
    reply = std::move(start);
  }
  void OnRefreshRequested(uint64_t id) override {
    EXPECT_EQ(stream_id, id);
    events.push_back("refresh");
  }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    ended_ids.push_back(id);
    events.push_back("end");
    endings.push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::shared_ptr<DisplayConsent> consent;
  scoped_refptr<VideoStreamStart> reply;
  std::vector<uint64_t> request_ids;
  uint64_t stream_id = 0;
  std::vector<uint64_t> ended_ids;
  std::vector<std::string> events;
  std::vector<CaptureRequestOutcome> outcomes;
  std::vector<CaptureEndReason> cancelled;
  std::vector<CaptureEndReason> endings;
};

class TestTransport final : public DisplayTransport {
 public:
  void Register(Endpoint endpoint,
                const DisplayStreamInfo& info,
                VideoStartSettings settings,
                base::OnceCallback<void(bool)> ready) override {
    EXPECT_EQ(kScreen, info.source);
    EXPECT_EQ(kInitial, settings.actual_format);
    registrations.push_back(endpoint);
    registered = std::move(ready);
  }
  void Revoke(Endpoint endpoint) override { revocations.push_back(endpoint); }

  std::vector<Endpoint> registrations;
  std::vector<Endpoint> revocations;
  base::OnceCallback<void(bool)> registered;
};

class DisplayBrokerTest : public testing::Test {
 protected:
  using ReadyResult =
      base::expected<DisplayBroker::Granted, CaptureStartFailure>;

  DisplayBrokerTest() {
    auto transport = std::make_unique<TestTransport>();
    transport_ = transport.get();
    broker_ = std::make_unique<DisplayBroker>(provider_, std::move(transport),
                                              owner_,
                                              /*audio_supported=*/false);
  }

  CaptureRelease Request(bool audio = false) {
    DisplayRequestInfo info;
    info.origin = "https://example.test";
    info.embedding_origin = info.origin;
    info.main_frame = true;
    info.user_gesture = true;
    info.audio_requested = audio;
    auto release = broker_->Request(
        document_, std::move(info),
        base::BindLambdaForTesting([this](ReadyResult result) {
          ++ready_count_;
          ready_ = std::move(result);
        }));
    task_environment_.RunUntilIdle();
    return release;
  }

  // Consent, start and registration of one live stream.
  CaptureRelease Live() {
    auto release = Request();
    EXPECT_TRUE(provider_->consent->Allow({kScreen, false}));
    task_environment_.RunUntilIdle();
    EXPECT_TRUE(provider_->reply->Started(kInitial, 3));
    task_environment_.RunUntilIdle();
    std::move(transport_->registered).Run(true);
    EXPECT_TRUE(ready_ && ready_->has_value());
    return release;
  }

  void TearDown() override {
    broker_->Unbind();
    task_environment_.RunUntilIdle();
    transport_ = nullptr;
    broker_.reset();
  }

  base::test::TaskEnvironment task_environment_;
  std::shared_ptr<guest::ViewReferee> referee_ =
      std::make_shared<guest::ViewReferee>(kOwner.view);
  std::shared_ptr<CaptureViewOwner> owner_ =
      std::make_shared<CaptureViewOwner>(kOwner.view, referee_);
  const CaptureViewOwner::Document document_ = owner_->OpenDocument();
  std::shared_ptr<TestProvider> provider_ = std::make_shared<TestProvider>();
  raw_ptr<TestTransport> transport_;
  std::unique_ptr<DisplayBroker> broker_;
  std::optional<ReadyResult> ready_;
  int ready_count_ = 0;
};

TEST(DisplaySelectionTest, RequiresSourceKnownSurfaceAndAllowedAudio) {
  EXPECT_TRUE(IsValidDisplaySelection({kScreen, false}, false));
  EXPECT_TRUE(IsValidDisplaySelection({kScreen, true}, true));
  EXPECT_FALSE(IsValidDisplaySelection({kScreen, true}, false));
  EXPECT_FALSE(IsValidDisplaySelection({{"", "Screen", DisplaySurface::kWindow},
                                        false},
                                       true));
  EXPECT_FALSE(IsValidDisplaySelection(
      {{"id", "Screen", static_cast<DisplaySurface>(7)}, false}, true));
}

TEST_F(DisplayBrokerTest, EveryRequestAsksAndStartsAFreshStream) {
  auto first = Live();
  const auto first_endpoint = ready_->value().video;
  EXPECT_EQ(kScreen, ready_->value().source);
  const auto first_stream = provider_->stream_id;
  // Display never reuses consent: a second request from the same document
  // asks the provider again and gets its own stream.
  provider_->consent.reset();
  auto second = Live();
  EXPECT_EQ(2u, provider_->request_ids.size());
  EXPECT_NE(first_endpoint, ready_->value().video);
  EXPECT_NE(first_stream, provider_->stream_id);
  EXPECT_EQ((std::vector{CaptureRequestOutcome::kAdmitted,
                         CaptureRequestOutcome::kAdmitted}),
            provider_->outcomes);
}

TEST_F(DisplayBrokerTest, InvalidSelectionDoesNotConsumeTheRequest) {
  auto release = Request(/*audio=*/true);
  // Audio isn't supported by this binding's transport yet.
  EXPECT_FALSE(provider_->consent->Allow({kScreen, true}));
  EXPECT_FALSE(provider_->consent->Allow({{"", "x", DisplaySurface::kMonitor},
                                          false}));
  EXPECT_TRUE(provider_->consent->Allow({kScreen, false}));
  EXPECT_FALSE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start"}),
            provider_->events);
}

TEST_F(DisplayBrokerTest, DenyAndDroppedConsentEndTheRequestOnce) {
  auto release = Request();
  provider_->consent->Deny();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, ready_->error());
  auto second = Request();
  provider_->consent.reset();
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureRequestOutcome::kDenied,
                         CaptureRequestOutcome::kDenied}),
            provider_->outcomes);
  EXPECT_EQ(2, ready_count_);
  EXPECT_TRUE(provider_->endings.empty());
}

TEST_F(DisplayBrokerTest, StartFailureReachesThePageAndEndsTheStreamOnce) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  // Any valid initial format; invalid arguments leave the start pending.
  EXPECT_FALSE(provider_->reply->Started({{0, 0, VideoPixelFormat::kNv12}, 30}, 3));
  EXPECT_FALSE(provider_->reply->Started(kInitial, 9));
  ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kBusy, ready_->error());
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed}, provider_->endings);
  EXPECT_TRUE(transport_->registrations.empty());
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(1u, provider_->endings.size());
  EXPECT_EQ(1, ready_count_);
}

TEST_F(DisplayBrokerTest, PageAbortBeforeStartedIsPageAborted) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted}, provider_->endings);
  EXPECT_FALSE(provider_->reply->Started(kInitial, 3));
}

TEST_F(DisplayBrokerTest, RefreshReachesTheProviderOnlyWhileLive) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  // Not live yet: no endpoint has been published.
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  broker_->RequestRefresh(transport_->registrations.front());
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  const auto endpoint = ready_->value().video;
  broker_->RequestRefresh(endpoint);
  task_environment_.RunUntilIdle();
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  broker_->RequestRefresh(endpoint);
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start",
                                      "refresh", "end"}),
            provider_->events);
  EXPECT_EQ(std::vector{CaptureEndReason::kTrackStopped}, provider_->endings);
  EXPECT_EQ(std::vector{endpoint}, transport_->revocations);
}

TEST_F(DisplayBrokerTest, AppEndRevokesAndLaterStopsAreNoOps) {
  auto release = Live();
  EXPECT_FALSE(broker_->EndStream(provider_->stream_id + 100));
  EXPECT_TRUE(broker_->EndStream(provider_->stream_id));
  EXPECT_FALSE(broker_->EndStream(provider_->stream_id));
  EXPECT_FALSE(broker_->DeviceError(provider_->stream_id));
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, provider_->endings);
  EXPECT_EQ(std::vector{provider_->stream_id}, provider_->ended_ids);
}

TEST_F(DisplayBrokerTest, LateFailIsADeviceError) {
  auto release = Live();
  EXPECT_TRUE(broker_->DeviceError(provider_->stream_id));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
}

TEST_F(DisplayBrokerTest, RevocationAndDocumentEndRetireExactlyThatDocument) {
  auto release = Live();
  const auto other = owner_->OpenDocument();
  broker_->RevokeDocument(other);
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->endings.empty());
  broker_->RevokeDocument(document_);
  owner_->RetireDocument(document_);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, provider_->endings);
}

TEST_F(DisplayBrokerTest, DocumentEndCancelsPendingConsentAndLiveStream) {
  auto live = Live();
  provider_->consent.reset();
  auto pending = Request();
  owner_->RetireDocument(document_);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->endings);
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->cancelled);
  EXPECT_FALSE(provider_->consent->Allow({kScreen, false}));
}

TEST_F(DisplayBrokerTest, ViewCloseEndsEverythingBeforeUnbound) {
  auto live = Live();
  owner_->CloseView();
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, provider_->endings);
  EXPECT_EQ("unbound", provider_->events.back());
  EXPECT_EQ("end", provider_->events[provider_->events.size() - 2]);
  live.RunAndReset(CaptureStopReason::kDocumentEnded);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(1u, provider_->endings.size());
}

TEST_F(DisplayBrokerTest, RegistrationFailureIsAStartFailure) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(false);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(CaptureStartFailure::kError, ready_->error());
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed}, provider_->endings);
  EXPECT_EQ(transport_->registrations, transport_->revocations);
}

}  // namespace
}  // namespace alloy::capture
