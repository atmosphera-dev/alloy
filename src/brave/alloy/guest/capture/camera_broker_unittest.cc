// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_broker.h"

#include "brave/alloy/guest/capture/device_requests.h"

#include <optional>
#include <utility>

#include "base/memory/raw_ptr.h"
#include "base/functional/callback_helpers.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

const VideoStreamFormat kFormat{{640, 480, VideoPixelFormat::kNv12}, 30.0f};
const VideoStreamFormat kOtherFormat{{1280, 720, VideoPixelFormat::kNv12}, 30.0f};
constexpr guest::Owner kOwner{1, 1, 1, 1};

class TestProvider final : public CameraProvider {
 public:
  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> value) override {
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(std::vector<std::string>{"test-camera"}, info.cameras);
    EXPECT_TRUE(info.microphones.empty());
    request_id = info.owner.request;
    events.push_back("request");
    consent = std::move(value);
  }

  void OnCaptureRequestEnded(uint64_t id, CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    EXPECT_EQ(request_id, id);
    events.push_back("request-ended");
    request_outcomes.push_back(outcome);
    if (outcome == CaptureRequestOutcome::kCancelled) {
      cancelled.push_back(reason);
    }
  }

  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<VideoStreamStart> start_reply) override {
    EXPECT_EQ(kOwner.view, info.owner.view);
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(info.owner.request, info.owner.generation);
    EXPECT_GT(info.owner.generation, last_generation);
    last_generation = info.owner.generation;
    EXPECT_EQ("test-camera", info.device);
    started_formats.push_back(info.requested_format);
    events.push_back("start");
    reply = std::move(start_reply);
  }

  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    EXPECT_EQ(last_generation, id);
    events.push_back("end");
    endings.push_back(reason);
  }

  void OnUnbound() override { events.push_back("unbind"); }

  scoped_refptr<VideoStreamStart> reply;
  std::shared_ptr<DeviceConsent> consent;
  std::vector<VideoStreamFormat> started_formats;
  uint64_t request_id = 0;
  uint64_t last_generation = 0;
  std::vector<CaptureEndReason> endings;
  std::vector<std::string> events;
  std::vector<CaptureRequestOutcome> request_outcomes;
  std::vector<CaptureEndReason> cancelled;
};

class TestTransport final : public CameraTransport {
 public:
  scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const CameraStreamInfo& info) override {
    std::vector<VideoFrameFormat> frames;
    for (const auto& format : info.formats) {
      frames.push_back(format.frame);
    }
    fronts.push_back(base::MakeRefCounted<VideoStreamFront>(
        base::SequencedTaskRunner::GetCurrentDefault(), info.owner,
        std::move(frames),
        base::DoNothingAs<void(scoped_refptr<VideoStreamFront>,
                               SubmittedVideoFrame)>()));
    return fronts.back();
  }

  void Register(Endpoint endpoint,
                const CameraStreamInfo& info,
                VideoStartSettings settings,
                scoped_refptr<VideoStreamFront> front,
                base::OnceCallback<void(bool)> ready) override {
    EXPECT_EQ(kOwner.view, info.owner.view);
    EXPECT_EQ(kOwner.document, info.owner.document);
    EXPECT_EQ(kFormat, settings.actual_format);
    EXPECT_EQ(2u, settings.capacity);
    EXPECT_EQ(fronts.back(), front);
    registrations.push_back(endpoint);
    registered = std::move(ready);
  }

  void Reconfigure(Endpoint endpoint,
                   const CameraStreamInfo& info,
                   VideoStartSettings settings,
                   scoped_refptr<VideoStreamFront> front,
                   base::OnceCallback<void(bool)> ready) override {
    EXPECT_EQ(info.requested_format, settings.actual_format);
    EXPECT_EQ(fronts.back(), front);
    reconfigurations.push_back(endpoint);
    registered = std::move(ready);
  }

  std::vector<scoped_refptr<VideoStreamFront>> fronts;

  void Revoke(Endpoint endpoint) override { revocations.push_back(endpoint); }

  std::vector<Endpoint> reconfigurations;
  std::vector<Endpoint> registrations;
  std::vector<Endpoint> revocations;
  base::OnceCallback<void(bool)> registered;
};

class CameraBrokerTest : public testing::Test {
 protected:
  using ReadyResult = base::expected<CameraBroker::Endpoint, CaptureStartFailure>;

  CameraBrokerTest() {
    auto transport = std::make_unique<TestTransport>();
    transport_ = transport.get();
    broker_ = std::make_unique<CameraBroker>(provider_, std::move(transport),
                                             owner_);
    requests_.SetCamera(broker_->GetWeakPtr());
  }

  // A stream started on a granted device, as the request phase starts it:
  // ready_ records its live endpoint or, if it never went live, its failure.
  void Start() {
    endpoint_ = broker_->StartRequested(
        document_, {{}, "test-camera", kFormat, {kFormat, kOtherFormat}},
        {base::BindLambdaForTesting([this](CameraBroker::Endpoint endpoint) {
           ++ready_count_;
           ready_ = endpoint;
         }),
         base::BindLambdaForTesting(
             [this](CaptureEndReason, CaptureStartFailure failure) {
               if (!ready_) {
                 ++ready_count_;
                 ready_ = base::unexpected(failure);
               }
             })});
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->reply);
    ASSERT_FALSE(ready_);
  }

  CaptureRelease Request() {
    DeviceRequestInfo info;
    info.origin = info.embedding_origin = "https://example.test";
    info.main_frame = true;
    return std::move(
        requests_
            .Request(document_, std::move(info),
                     {{}, {{{}, "test-camera", kFormat, {kFormat}}}},
                     base::BindLambdaForTesting(
                         [this](base::expected<DeviceRequests::Granted,
                                               CaptureStartFailure> result) {
                           ++ready_count_;
                           if (!result.has_value()) {
                             ready_ = base::unexpected(result.error());
                             return;
                           }
                           EXPECT_EQ("test-camera", result->camera_id);
                           EXPECT_TRUE(result->microphone.is_empty());
                           ready_ = result->camera;
                         }))
            .camera);
  }

  void VerifyCancelled(CaptureEndReason reason) {
    task_environment_.RunUntilIdle();
    EXPECT_EQ(std::vector{reason}, provider_->endings);
    ASSERT_TRUE(ready_);
    EXPECT_FALSE(ready_->has_value());
    EXPECT_EQ(1, ready_count_);
    EXPECT_FALSE(provider_->reply->Started(kFormat, 2));
    EXPECT_FALSE(provider_->reply->Fail(CaptureStartFailure::kError));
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
  DeviceRequests requests_{owner_};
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
  EXPECT_FALSE(provider_->consent->Allow({"", "outside-selection"}));
  ASSERT_TRUE(provider_->consent->Allow({"", "test-camera"}));
  EXPECT_FALSE(provider_->consent->Allow({"", "test-camera"}));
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
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kAdmitted},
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
  EXPECT_FALSE(provider_->consent->Allow({"", "test-camera"}));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kCancelled},
            provider_->request_outcomes);
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted}, provider_->cancelled);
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
  EXPECT_FALSE(provider_->consent->Allow({"", "test-camera"}));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kCancelled},
            provider_->request_outcomes);
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->cancelled);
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
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kDenied},
            provider_->request_outcomes);
  EXPECT_FALSE(provider_->reply);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, ready_->error());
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
  VerifyCancelled(CaptureEndReason::kDeviceRemoved);
}

// v3 section 2, row 4 and decision (f): a replaced catalog removes exactly
// the devices it dropped and advances the view's generation.
TEST_F(CameraBrokerTest, ReplacedCatalogRemovesDevicesAndAdvancesGeneration) {
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  EXPECT_TRUE(broker_->Grant(document_, "other-camera"));
  const auto before = owner_->catalog_generation();
  Start();
  broker_->CatalogReplaced({"test-camera"});
  EXPECT_EQ(before + 1, owner_->catalog_generation());
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
  EXPECT_TRUE(broker_->HasGrant(document_, "other-camera"));
  VerifyCancelled(CaptureEndReason::kDeviceRemoved);
  broker_->CatalogReplaced({});
  EXPECT_EQ(before + 2, owner_->catalog_generation());
  EXPECT_TRUE(broker_->HasGrant(document_, "other-camera"));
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
  VerifyCancelled(CaptureEndReason::kPageAborted);
}

TEST_F(CameraBrokerTest, TeardownWithoutPageReasonEndsPendingStartOnce) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  broker_->PageStop(endpoint_);
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  owner_->RetireDocument(document_);
  VerifyCancelled(CaptureEndReason::kDocumentEnded);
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
  VerifyCancelled(CaptureEndReason::kDocumentEnded);
}

TEST_F(CameraBrokerTest, RefereeRetiresPendingStartExactlyOnce) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  referee_->RetireCaptureDocument(kOwner.document);
  // The retirement, not this later stop, must own the ending.
  broker_->PageStop(endpoint_);
  VerifyCancelled(CaptureEndReason::kDocumentEnded);
}

TEST_F(CameraBrokerTest, UnbindCancelsPendingStartBeforeNotifyingUnbound) {
  Start();
  ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
  broker_->Unbind();
  broker_->Unbind();
  broker_->PageStop(endpoint_);
  VerifyCancelled(CaptureEndReason::kUnbound);
  EXPECT_EQ((std::vector<std::string>{"start", "end", "unbind"}),
            provider_->events);
}

TEST_F(CameraBrokerTest, ForwardsAllStartFailuresExactlyOnce) {
  for (auto failure : {CaptureStartFailure::kBusy, CaptureStartFailure::kNotFound,
                       CaptureStartFailure::kNotAllowed,
                       CaptureStartFailure::kError}) {
    Start();
    ASSERT_TRUE(provider_->reply->Fail(failure));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(ready_);
    ASSERT_FALSE(ready_->has_value());
    EXPECT_EQ(failure, ready_->error());
    EXPECT_EQ(1, ready_count_);
    EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed}, provider_->endings);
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
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted}, provider_->endings);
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
  EXPECT_EQ(std::vector{CaptureEndReason::kTrackStopped}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

// Decision (e): a killed renderer destroys the UI request without a reason.
TEST_F(CameraBrokerTest, TeardownWithoutPageReasonEndsLiveStreamOnce) {
  {
    auto release = Request();
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(provider_->consent && provider_->consent->Allow({"", "test-camera"}));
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
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

TEST_F(CameraBrokerTest, RendererTeardownBeforeDocumentRetirement) {
  auto release = Request();
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->consent && provider_->consent->Allow({"", "test-camera"}));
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
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->endings);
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
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider_->endings);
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
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, provider_->endings);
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
  EXPECT_FALSE(provider_->reply->Fail(CaptureStartFailure::kBusy));
  broker_->DeviceError(endpoint_);
  broker_->PageStop(endpoint_);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

// v3 section 4, rows 2 and 6: the app's End() ends the stream REVOKED and
// revokes the document's grant for the device; a later Fail ends a live
// stream DEVICE_ERROR and keeps the grant. Each names the stream by ID.
TEST_F(CameraBrokerTest, AppEndRevokesTheGrantButDeviceErrorKeepsIt) {
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  Start();
  const auto first = provider_->last_generation;
  EXPECT_FALSE(broker_->DeviceError(first));  // Not live yet.
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_FALSE(broker_->EndStream(first + 100));
  ASSERT_TRUE(broker_->DeviceError(first));
  EXPECT_FALSE(broker_->DeviceError(first));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
  EXPECT_TRUE(broker_->HasGrant(document_, "test-camera"));

  ready_.reset();
  ready_count_ = 0;
  Start();
  const auto second = provider_->last_generation;
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(broker_->EndStream(second));
  EXPECT_FALSE(broker_->EndStream(second));
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureEndReason::kDeviceError,
                         CaptureEndReason::kRevoked}),
            provider_->endings);
  EXPECT_FALSE(broker_->HasGrant(document_, "test-camera"));
}

// v3 section 4, row 9: an applyConstraints restart in another device format
// ends the stream RECONFIGURE and starts a new one on the same endpoint; the
// page's track (its release and its observer) carries on.
TEST_F(CameraBrokerTest, ReconfigureStartsANewStreamOnTheSameEndpoint) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  const auto first = provider_->last_generation;
  const auto requested = *ToChromiumCameraFormat(kOtherFormat);
  EXPECT_FALSE(broker_->Reconfigure(endpoint_, *ToChromiumCameraFormat(kFormat)));
  EXPECT_FALSE(broker_->Reconfigure(
      endpoint_, *ToChromiumCameraFormat(
                     {{320, 240, VideoPixelFormat::kNv12}, 30.0f})));
  EXPECT_TRUE(provider_->endings.empty());
  ASSERT_TRUE(broker_->Reconfigure(endpoint_, requested));
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"start", "end", "start"}),
            provider_->events);
  EXPECT_EQ(std::vector{CaptureEndReason::kReconfigure}, provider_->endings);
  EXPECT_NE(first, provider_->last_generation);
  EXPECT_EQ(kOtherFormat, provider_->started_formats.back());
  EXPECT_TRUE(transport_->revocations.empty());
  EXPECT_FALSE(provider_->reply->Started(kFormat, 2));  // Exactly the new one.
  ASSERT_TRUE(provider_->reply->Started(kOtherFormat, 2));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{endpoint_}, transport_->reconfigurations);
  std::move(transport_->registered).Run(true);
  EXPECT_EQ(1, ready_count_);  // The page already has the track.
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureEndReason::kReconfigure,
                         CaptureEndReason::kTrackStopped}),
            provider_->endings);
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
}

// Gap 5: each stream's start carries the transport's front, whose pool
// Started creates at once; the front reaches the registration and ends
// with its stream, also across RECONFIGURE.
TEST_F(CameraBrokerTest, EachStreamCarriesTheTransportsFront) {
  Start();
  ASSERT_EQ(1u, transport_->fronts.size());
  const auto first = transport_->fronts[0];
  EXPECT_EQ(first, provider_->reply->front());
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  EXPECT_TRUE(first->Acquire(kFormat.frame));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(broker_->Reconfigure(endpoint_, *ToChromiumCameraFormat(kOtherFormat)));
  EXPECT_TRUE(first->ended());
  ASSERT_EQ(2u, transport_->fronts.size());
  const auto second = transport_->fronts[1];
  task_environment_.RunUntilIdle();
  EXPECT_EQ(second, provider_->reply->front());
  ASSERT_TRUE(provider_->reply->Started(kOtherFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_FALSE(second->ended());
  broker_->PageStop(endpoint_, CaptureStopReason::kTrackStopped);
  EXPECT_TRUE(second->ended());
}

// A failed restart ends the new stream START_FAILED and takes the page's
// device with it.
TEST_F(CameraBrokerTest, AFailedReconfigureEndsTheDevice) {
  Start();
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(broker_->Reconfigure(endpoint_, *ToChromiumCameraFormat(kOtherFormat)));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureEndReason::kReconfigure,
                         CaptureEndReason::kStartFailed}),
            provider_->endings);
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
  EXPECT_TRUE(transport_->reconfigurations.empty());
}

// Decision 2026-12-13 (g): HasAnyGrant reflects only active grants for that
// exact document, returning false after revoke, stream End(), Unbind or
// document retirement.
TEST_F(CameraBrokerTest, HasAnyGrantReflectsActiveDocumentGrantsOnly) {
  const auto other = owner_->OpenDocument();
  EXPECT_FALSE(broker_->HasAnyGrant(document_));
  EXPECT_FALSE(broker_->HasAnyGrant(other));
  ASSERT_TRUE(broker_->Grant(document_, "test-camera"));
  EXPECT_TRUE(broker_->HasAnyGrant(document_));
  EXPECT_FALSE(broker_->HasAnyGrant(other));

  broker_->RevokeGrants(document_);
  EXPECT_FALSE(broker_->HasAnyGrant(document_));

  ASSERT_TRUE(broker_->Grant(document_, "test-camera"));
  Start();
  const auto id = provider_->last_generation;
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_TRUE(broker_->HasAnyGrant(document_));
  ASSERT_TRUE(broker_->EndStream(id));
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(broker_->HasAnyGrant(document_));

  ASSERT_TRUE(broker_->Grant(document_, "test-camera"));
  owner_->RetireDocument(document_);
  EXPECT_FALSE(broker_->HasAnyGrant(document_));

  ASSERT_TRUE(broker_->Grant(other, "test-camera"));
  EXPECT_TRUE(broker_->HasAnyGrant(other));
  broker_->Unbind();
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(broker_->HasAnyGrant(other));
}

TEST_F(CameraBrokerTest,
       DeviceErrorDuringRegistrationRetiresInsteadOfPublishing) {
  EXPECT_TRUE(broker_->Grant(document_, "test-camera"));
  Start();
  const auto id = provider_->last_generation;
  ASSERT_TRUE(provider_->reply->Started(kFormat, 2));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(broker_->DeviceError(id));
  EXPECT_FALSE(broker_->DeviceError(id));
  std::move(transport_->registered).Run(true);
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
  EXPECT_EQ(1, ready_count_);
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
  EXPECT_EQ(std::vector{endpoint_}, transport_->revocations);
}

}  // namespace
}  // namespace alloy::capture
