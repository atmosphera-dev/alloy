// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_broker.h"

#include <optional>
#include <utility>

#include "base/memory/raw_ptr.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

const CameraFormat kFormat{{640, 480, VideoPixelFormat::kNv12}, 30.0f};
constexpr guest::Owner kOwner{1, 1, 1, 1};

class TestProvider final : public CameraProvider {
 public:
  void OnCaptureRequest(const CameraRequestInfo& info,
                        std::shared_ptr<CameraConsent> value) override {
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(std::vector<std::string>{"test-camera"}, info.candidates);
    request_id = info.owner.request;
    events.push_back("request");
    consent = std::move(value);
  }

  void OnCaptureRequestEnded(uint64_t id, CameraRequestOutcome outcome,
                             CameraEndReason reason) override {
    EXPECT_EQ(request_id, id);
    events.push_back("request-ended");
    request_outcomes.push_back(outcome);
    if (outcome == CameraRequestOutcome::kCancelled) {
      cancelled.push_back(reason);
    }
  }

  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<CameraStreamStart> start_reply) override {
    EXPECT_EQ(kOwner.view, info.owner.view);
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(info.owner.request, info.owner.generation);
    EXPECT_GT(info.owner.generation, last_generation);
    last_generation = info.owner.generation;
    EXPECT_EQ("test-camera", info.device);
    EXPECT_EQ(kFormat, info.requested_format);
    events.push_back("start");
    reply = std::move(start_reply);
  }

  void OnStreamEnded(uint64_t id, CameraEndReason reason) override {
    EXPECT_EQ(last_generation, id);
    events.push_back("end");
    endings.push_back(reason);
  }

  void OnUnbound() override { events.push_back("unbind"); }

  scoped_refptr<CameraStreamStart> reply;
  std::shared_ptr<CameraConsent> consent;
  uint64_t request_id = 0;
  uint64_t last_generation = 0;
  std::vector<CameraEndReason> endings;
  std::vector<std::string> events;
  std::vector<CameraRequestOutcome> request_outcomes;
  std::vector<CameraEndReason> cancelled;
};

class TestTransport final : public CameraTransport {
 public:
  void Register(Endpoint endpoint,
                const CameraStreamInfo& info,
                CameraStartSettings settings,
                base::OnceCallback<void(bool)> ready) override {
    EXPECT_EQ(kOwner.view, info.owner.view);
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(kFormat, settings.actual_format);
    EXPECT_EQ(2u, settings.capacity);
    registrations.push_back(endpoint);
    registered = std::move(ready);
  }

  void Revoke(Endpoint endpoint) override { revocations.push_back(endpoint); }

  std::vector<Endpoint> registrations;
  std::vector<Endpoint> revocations;
  base::OnceCallback<void(bool)> registered;
};

class CameraBrokerTest : public testing::Test {
 protected:
  using ReadyResult = base::expected<CameraBroker::Endpoint, CameraStartFailure>;

  CameraBrokerTest() {
    auto transport = std::make_unique<TestTransport>();
    transport_ = transport.get();
    broker_ = std::make_unique<CameraBroker>(provider_, std::move(transport),
                                             owner_);
  }

  void Start() {
    endpoint_ = broker_->Start(
        document_, {{}, "test-camera", kFormat, {kFormat}},
        base::BindLambdaForTesting([this](ReadyResult result) {
          ++ready_count_;
          ready_ = std::move(result);
        }));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->reply);
    ASSERT_FALSE(ready_);
  }

  CaptureRelease Request() {
    return broker_->Request(
        document_, {{}, "https://example.test", "https://example.test", true,
                    false, {"test-camera"}},
        {{{}, "test-camera", kFormat, {kFormat}}},
        base::BindLambdaForTesting([this](ReadyResult result, std::string id) {
          if (result.has_value()) {
            EXPECT_EQ("test-camera", id);
          }
          ++ready_count_;
          ready_ = std::move(result);
        }));
  }

  void VerifyCancelled(CameraEndReason reason) {
    task_environment_.RunUntilIdle();
    EXPECT_EQ(std::vector{reason}, provider_->endings);
    ASSERT_TRUE(ready_);
    EXPECT_FALSE(ready_->has_value());
    EXPECT_EQ(1, ready_count_);
    EXPECT_FALSE(provider_->reply->Started(kFormat, 2));
    EXPECT_FALSE(provider_->reply->Fail(CameraStartFailure::kError));
    EXPECT_TRUE(transport_->registrations.empty());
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
  std::unique_ptr<CameraBroker> broker_;
  CameraBroker::Endpoint endpoint_;
  std::optional<ReadyResult> ready_;
  int ready_count_ = 0;
};

TEST_F(CameraBrokerTest, ConsentReuseOpensAFreshPrivateEndpoint) {
  auto release = Request();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->consent);
  EXPECT_FALSE(provider_->consent->Allow("outside-selection"));
  ASSERT_TRUE(provider_->consent->Allow("test-camera"));
  EXPECT_FALSE(provider_->consent->Allow("test-camera"));
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start"}),
            provider_->events);
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  const auto first = **ready_;
  release.RunAndReset();
  auto stop_second = Request();
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CameraRequestOutcome::kAdmitted},
            provider_->request_outcomes);
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_NE(first, **ready_);
  EXPECT_EQ(2, ready_count_);
}

TEST_F(CameraBrokerTest, PageAbortCancelsUnansweredConsent) {
  auto release = Request();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->consent);
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  EXPECT_FALSE(provider_->consent->Allow("test-camera"));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CameraRequestOutcome::kCancelled},
            provider_->request_outcomes);
  EXPECT_EQ(std::vector{CameraEndReason::kPageAborted}, provider_->cancelled);
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_FALSE(provider_->reply);
  EXPECT_EQ(1, ready_count_);
}

// Decision (e): a teardown without a page reason means the renderer side went
// away, so the request is cancelled because its document ended.
TEST_F(CameraBrokerTest, TeardownWithoutPageReasonCancelsConsentAsDocumentEnd) {
  {
    auto release = Request();
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->consent);
  }
  EXPECT_FALSE(provider_->consent->Allow("test-camera"));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CameraRequestOutcome::kCancelled},
            provider_->request_outcomes);
  EXPECT_EQ(std::vector{CameraEndReason::kDocumentEnded}, provider_->cancelled);
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_FALSE(provider_->reply);
  EXPECT_EQ(1, ready_count_);
}

TEST_F(CameraBrokerTest, DroppingConsentDeniesWithoutStarting) {
  auto release = Request();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->consent);
  provider_->consent.reset();
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CameraRequestOutcome::kDenied},
            provider_->request_outcomes);
  EXPECT_FALSE(provider_->reply);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CameraStartFailure::kNotAllowed, ready_->error());
}

TEST_F(CameraBrokerTest, GrantsBelongToExactLiveDocumentAndDevice) {
  const auto other_document = owner_->OpenDocument();
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  EXPECT_FALSE(broker_->HasGrant(other_document, "test-camera"));
  EXPECT_FALSE(broker_->HasGrant(document_, "other-camera"));

  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  broker_->PageStop(endpoint_);
  EXPECT_TRUE(broker_->HasGrant(document_, "test-camera"));

  EXPECT_TRUE(broker_->Grant(other_document, "test-camera"));
  owner_->RetireDocument(document_);
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_FALSE(broker_->Grant(document_, "test-camera"));
  EXPECT_TRUE(broker_->HasGrant(other_document, "test-camera"));
}

TEST_F(CameraBrokerTest, DeviceRemovalInvalidatesConsentAndPendingStart) {
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  EXPECT_TRUE(broker_->Grant(document_, "other-camera"));
  Start();
  broker_->RemoveDevice("test-camera");
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_TRUE(broker_->HasGrant(document_, "other-camera"));
  VerifyCancelled(CameraEndReason::kDeviceRemoved);
}

TEST_F(CameraBrokerTest, RevocationClearsIdleGrantsOnlyForTargetDocument) {
  const auto other_document = owner_->OpenDocument();
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  EXPECT_TRUE(broker_->Grant(other_document, "test-camera"));
  broker_->RevokeGrants(document_);
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_TRUE(broker_->HasGrant(other_document, "test-camera"));
  broker_->Unbind();
  EXPECT_FALSE(broker_->HasGrant(other_document, "test-camera"));
}

TEST_F(CameraBrokerTest, PageAbortCancelsQueuedStartWithoutPublishing) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  owner_->RetireDocument(document_);
  VerifyCancelled(CameraEndReason::kPageAborted);
}

TEST_F(CameraBrokerTest, TeardownWithoutPageReasonEndsPendingStartOnce) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  broker_->PageStop(endpoint_);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  owner_->RetireDocument(document_);
  VerifyCancelled(CameraEndReason::kDocumentEnded);
}

TEST_F(CameraBrokerTest, ExactDocumentEndingCancelsPendingStart) {
  Start();
  owner_->RetireDocument(owner_->OpenDocument());
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->endings.empty());
  EXPECT_FALSE(ready_);
  owner_->RetireDocument(document_);
  owner_->RetireDocument(document_);
  broker_->PageStop(endpoint_);
  VerifyCancelled(CameraEndReason::kDocumentEnded);
}

TEST_F(CameraBrokerTest, RefereeRetiresPendingStartExactlyOnce) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  referee_->RetireCaptureDocument(kOwner.document);
  // The retirement, not this later stop, must own the ending.
  broker_->PageStop(endpoint_);
  VerifyCancelled(CameraEndReason::kDocumentEnded);
}

TEST_F(CameraBrokerTest, UnbindCancelsPendingStartBeforeNotifyingUnbound) {
  Start();
  ASSERT_TRUE(provider_->reply->Fail(CameraStartFailure::kBusy));
  broker_->Unbind();
  broker_->Unbind();
  broker_->PageStop(endpoint_);
  VerifyCancelled(CameraEndReason::kUnbound);
  EXPECT_EQ((std::vector<std::string>{"start", "end", "unbind"}),
            provider_->events);
}

TEST_F(CameraBrokerTest, ForwardsAllStartFailuresExactlyOnce) {
  for (auto failure : {CameraStartFailure::kBusy, CameraStartFailure::kNotFound,
                       CameraStartFailure::kNotAllowed,
                       CameraStartFailure::kError}) {
    Start();
    ASSERT_TRUE(provider_->reply->Fail(failure));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(ready_);
    ASSERT_FALSE(ready_->has_value());
    EXPECT_EQ(failure, ready_->error());
    EXPECT_EQ(1, ready_count_);
    EXPECT_EQ(std::vector{CameraEndReason::kStartFailed}, provider_->endings);
    EXPECT_TRUE(transport_->registrations.empty());
    EXPECT_FALSE(provider_->reply->Fail(failure));
    ready_.reset();
    ready_count_ = 0;
    provider_->endings.clear();
  }
}

TEST_F(CameraBrokerTest, LateRegistrationDoesNotPublishAfterPageAbort) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  EXPECT_FALSE(ready_);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  std::move(transport_->registered).Run(true);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kPageAborted}, provider_->endings);
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
  EXPECT_EQ(1, ready_count_);
}

TEST_F(CameraBrokerTest, TrackStopOnlyAfterLive) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  EXPECT_FALSE(ready_);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_EQ(endpoint_, ready_->value());
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kTrackStopped}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

// Decision (e): a killed renderer destroys the UI request without a reason.
TEST_F(CameraBrokerTest, TeardownWithoutPageReasonEndsLiveStreamOnce) {
  {
    auto release = Request();
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->consent && provider_->consent->Allow("test-camera"));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->reply && provider_->reply->Started(kFormat, 2));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(transport_->registered);
    std::move(transport_->registered).Run(true);
    ASSERT_TRUE(ready_ && ready_->has_value());
  }
  broker_->PageStop(ready_->value(), CaptureStopReason::kTrackStopped);
  owner_->RetireDocument(document_);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{ready_->value()}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kDocumentEnded}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

TEST(CameraPageStopReasonTest, MapsEveryRendererReason) {
  using Stop = CaptureStopReason;
  using End = CameraEndReason;
  EXPECT_EQ(End::kDocumentEnded, CameraEndForPageStop(Stop::kUnspecified, true));
  EXPECT_EQ(End::kDocumentEnded, CameraEndForPageStop(Stop::kUnspecified, false));
  EXPECT_EQ(End::kTrackStopped, CameraEndForPageStop(Stop::kTrackStopped, true));
  EXPECT_EQ(End::kPageAborted, CameraEndForPageStop(Stop::kTrackStopped, false));
  EXPECT_EQ(End::kDocumentEnded, CameraEndForPageStop(Stop::kDocumentEnded, true));
  EXPECT_EQ(End::kDeviceError, CameraEndForPageStop(Stop::kDeviceError, true));
  EXPECT_EQ(End::kViewClosed, CameraEndForPageStop(Stop::kViewClosed, true));
  EXPECT_EQ(End::kDocumentEnded, CameraRequestCancelForPageStop(Stop::kUnspecified));
  EXPECT_EQ(End::kDocumentEnded, CameraRequestCancelForPageStop(Stop::kDocumentEnded));
  EXPECT_EQ(End::kViewClosed, CameraRequestCancelForPageStop(Stop::kViewClosed));
  EXPECT_EQ(End::kPageAborted, CameraRequestCancelForPageStop(Stop::kTrackStopped));
  EXPECT_EQ(End::kPageAborted, CameraRequestCancelForPageStop(Stop::kDeviceError));
}

TEST_F(CameraBrokerTest, RendererTeardownBeforeDocumentRetirement) {
  auto release = Request();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->consent && provider_->consent->Allow("test-camera"));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply && provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  const auto endpoint = ready_->value();

  release.RunAndReset(CaptureStopReason::kDocumentEnded);
  // The renderer releases this endpoint, not the whole browser document.
  EXPECT_TRUE(owner_->IsLive(document_));
  broker_->PageStop(endpoint, CaptureStopReason::kTrackStopped);
  owner_->RetireDocument(document_);
  task_environment_.RunUntilIdle();

  EXPECT_EQ(std::vector{endpoint}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kDocumentEnded}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

TEST_F(CameraBrokerTest, DocumentRetirementBeforeRendererStop) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());

  owner_->RetireDocument(document_);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();

  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kDocumentEnded}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

TEST_F(CameraBrokerTest, ViewCloseWinsOverLaterDocumentEnd) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());

  owner_->CloseView();
  owner_->RetireDocument(document_);
  broker_->PageStop(endpoint_, CaptureStopReason::kDocumentEnded);
  task_environment_.RunUntilIdle();

  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kViewClosed}, provider_->endings);
  EXPECT_EQ((std::vector<std::string>{"start", "end", "unbind"}),
            provider_->events);
}

TEST_F(CameraBrokerTest, DeviceErrorIsNotASecondStartReply) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(transport_->registered);
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_FALSE(provider_->reply->Fail(CameraStartFailure::kBusy));
  broker_->DeviceError(endpoint_);
  broker_->PageStop(endpoint_);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CameraEndReason::kDeviceError}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

}  // namespace
}  // namespace alloy::capture
