// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/device_requests.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/microphone_broker.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Endpoint = DeviceRequests::Endpoint;
using Result = base::expected<DeviceRequests::Granted, CaptureStartFailure>;

const VideoStreamFormat kFormat{{640, 480, VideoPixelFormat::kNv12}, 30.0f};

// One provider object for both kinds, as the public binder will bind it.
class Provider final : public MicrophoneProvider, public CameraProvider {
 public:
  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> value) override {
    events.push_back("request");
    requests.push_back(info);
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    events.push_back("request-ended");
    outcomes.push_back(outcome);
    if (outcome == CaptureRequestOutcome::kCancelled) {
      cancelled.push_back(reason);
    }
  }
  void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                          scoped_refptr<AudioStreamStart> start) override {
    events.push_back("microphone-start");
    microphone = info;
    microphone_reply = std::move(start);
  }
  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<VideoStreamStart> start) override {
    events.push_back("camera-start");
    camera = info;
    camera_reply = std::move(start);
  }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    events.push_back(id == microphone.owner.generation ? "microphone-end"
                                                       : "camera-end");
    endings[id].push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::vector<std::string> events;
  std::vector<DeviceRequestInfo> requests;
  std::shared_ptr<DeviceConsent> consent;
  std::vector<CaptureRequestOutcome> outcomes;
  std::vector<CaptureEndReason> cancelled;
  MicrophoneStreamInfo microphone;
  scoped_refptr<AudioStreamStart> microphone_reply;
  CameraStreamInfo camera;
  scoped_refptr<VideoStreamStart> camera_reply;
  std::map<uint64_t, std::vector<CaptureEndReason>> endings;
};

class AudioTransport final : public MicrophoneTransport {
 public:
  void Register(Endpoint endpoint,
                int,
                size_t,
                RecordingEvents,
                base::OnceCallback<void(bool)> reply) override {
    registered.push_back(endpoint);
    std::move(reply).Run(true);
  }
  bool Push(Endpoint, MicrophonePacket) override { return true; }
  size_t FreeSlots(Endpoint) const override { return 0; }
  void Revoke(Endpoint endpoint) override { revoked.push_back(endpoint); }

  std::vector<Endpoint> registered;
  std::vector<Endpoint> revoked;
};

class VideoTransport final : public CameraTransport {
 public:
  scoped_refptr<VideoStreamFront> MakeFront(Endpoint,
                                            const CameraStreamInfo&) override {
    return nullptr;
  }
  void Register(Endpoint endpoint,
                const CameraStreamInfo&,
                VideoStartSettings,
                scoped_refptr<VideoStreamFront>,
                base::OnceCallback<void(bool)> ready) override {
    registered.push_back(endpoint);
    pending = std::move(ready);
  }
  void Reconfigure(Endpoint,
                   const CameraStreamInfo&,
                   VideoStartSettings,
                   scoped_refptr<VideoStreamFront>,
                   base::OnceCallback<void(bool)> ready) override {
    std::move(ready).Run(false);
  }
  void Revoke(Endpoint endpoint) override { revoked.push_back(endpoint); }

  std::vector<Endpoint> registered;
  std::vector<Endpoint> revoked;
  base::OnceCallback<void(bool)> pending;
};

class DeviceRequestsTest : public testing::Test {
 protected:
  void SetUp() override {
    auto audio = std::make_unique<AudioTransport>();
    audio_ = audio.get();
    microphone_ = base::MakeRefCounted<MicrophoneBroker>(owner_, std::move(audio));
    binding_ = microphone_->Bind(provider_);
    ASSERT_TRUE(microphone_->SetCatalog(binding_, {{"mic", "Microphone", 1}}));
    microphone_id_ = microphone_->Catalog().front().id;
    auto video = std::make_unique<VideoTransport>();
    video_ = video.get();
    camera_ = std::make_unique<CameraBroker>(provider_, std::move(video), owner_);
    requests_.SetMicrophone(microphone_->GetWeakPtr());
    requests_.SetCamera(camera_->GetWeakPtr());
  }

  void TearDown() override {
    owner_->CloseView();
    tasks_.RunUntilIdle();
    audio_ = nullptr;
    video_ = nullptr;
    camera_.reset();
  }

  DeviceRequests::Candidates Both() const {
    return {{microphone_id_}, {{{}, "cam", kFormat, {kFormat}}}};
  }

  DeviceRequests::Releases Request(DeviceRequests::Candidates candidates,
                                   RequestedDevices requested = {}) {
    DeviceRequestInfo info;
    info.origin = "https://example.test";
    info.requested = std::move(requested);
    auto releases = requests_.Request(
        document_, std::move(info), std::move(candidates),
        base::BindLambdaForTesting([this](Result result) {
          ++ready_count_;
          ready_ = std::move(result);
        }));
    tasks_.RunUntilIdle();
    return releases;
  }

  void StartMicrophone() {
    ASSERT_TRUE(provider_->microphone_reply);
    ASSERT_TRUE(std::exchange(provider_->microphone_reply, nullptr)->Started(1, 8));
    tasks_.RunUntilIdle();
  }

  void StartCamera() {
    ASSERT_TRUE(provider_->camera_reply);
    ASSERT_TRUE(
        std::exchange(provider_->camera_reply, nullptr)->Started(kFormat, 2));
    tasks_.RunUntilIdle();
    ASSERT_TRUE(video_->pending);
    std::move(video_->pending).Run(true);
    tasks_.RunUntilIdle();
  }

  std::vector<CaptureEndReason> Endings(uint64_t id) {
    return provider_->endings[id];
  }

  base::test::TaskEnvironment tasks_;
  const std::shared_ptr<guest::ViewReferee> referee_ =
      std::make_shared<guest::ViewReferee>(1);
  const std::shared_ptr<CaptureViewOwner> owner_ =
      std::make_shared<CaptureViewOwner>(1, referee_);
  const CaptureViewOwner::Document document_ = owner_->OpenDocument();
  const std::shared_ptr<Provider> provider_ = std::make_shared<Provider>();
  DeviceRequests requests_{owner_};
  scoped_refptr<MicrophoneBroker> microphone_;
  MicrophoneBroker::Binding binding_;
  std::string microphone_id_;
  std::unique_ptr<CameraBroker> camera_;
  raw_ptr<AudioTransport> audio_;
  raw_ptr<VideoTransport> video_;
  std::optional<Result> ready_;
  int ready_count_ = 0;
};

TEST(DeviceSelectionTest, GrantsEveryRequestedKindOrNone) {
  const std::vector<std::string> mics{"mic"};
  const std::vector<std::string> cams{"cam"};
  EXPECT_TRUE(IsValidDeviceSelection(mics, cams, {"mic", "cam"}));
  EXPECT_FALSE(IsValidDeviceSelection(mics, cams, {"mic", ""}));
  EXPECT_FALSE(IsValidDeviceSelection(mics, cams, {"", "cam"}));
  EXPECT_FALSE(IsValidDeviceSelection(mics, cams, {"other", "cam"}));
  EXPECT_TRUE(IsValidDeviceSelection(mics, {}, {"mic", ""}));
  EXPECT_FALSE(IsValidDeviceSelection(mics, {}, {"mic", "cam"}));
  EXPECT_FALSE(IsValidDeviceSelection({}, {}, {"", ""}));
}

// Decision (f): every eligible catalog microphone, in Blink's order; the
// whole catalog when Blink lists none.
TEST(MicrophoneCandidatesTest, EligibleCatalogDevicesElseTheWholeCatalog) {
  const std::vector<std::string> catalog{"a", "b", "c"};
  EXPECT_EQ((std::vector<std::string>{"c", "a"}),
            MicrophoneCandidates(catalog, std::vector<std::string>{"c", "x", "a"}));
  EXPECT_EQ(catalog, MicrophoneCandidates(catalog, {}));
  EXPECT_TRUE(MicrophoneCandidates({}, {}).empty());
  EXPECT_TRUE(
      MicrophoneCandidates(catalog, std::vector<std::string>{"x"}).empty());
}

// Decision (f): only the asked kinds report requested devices, microphones
// as the app's IDs.
TEST(ScopeRequestedDevicesTest, OnlyAskedKindsWithTheAppsIds) {
  const RequestedDevices requested{{"m1", "gone"}, true, {"c"}, true};
  const auto app_id = [](const std::string& id) {
    return id == "m1" ? std::string("app-mic") : std::string();
  };
  EXPECT_EQ((RequestedDevices{{"app-mic"}, true, {}, false}),
            ScopeRequestedDevices(requested, true, false, app_id));
  EXPECT_EQ((RequestedDevices{{}, false, {"c"}, true}),
            ScopeRequestedDevices(requested, false, true, app_id));
  EXPECT_EQ((RequestedDevices{{"app-mic"}, true, {"c"}, true}),
            ScopeRequestedDevices(requested, true, true, app_id));
}

TEST(DeviceRequestFailureTest, OnlyAFailedAnswerIsNotFound) {
  EXPECT_EQ(CaptureStartFailure::kNotFound,
            RequestFailure(CaptureRequestOutcome::kFailed));
  EXPECT_EQ(CaptureStartFailure::kNotAllowed,
            RequestFailure(CaptureRequestOutcome::kDenied));
  EXPECT_EQ(CaptureStartFailure::kNotAllowed,
            RequestFailure(CaptureRequestOutcome::kCancelled));
}

// v3 section 3: one request asks once for both kinds; the page gets both
// streams only when both are live.
TEST_F(DeviceRequestsTest, MixedRequestAsksOnceAndPublishesBothLive) {
  auto releases = Request(Both());
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_EQ(std::vector<std::string>{"mic"}, provider_->requests[0].microphones);
  EXPECT_EQ(std::vector<std::string>{"cam"}, provider_->requests[0].cameras);
  EXPECT_FALSE(provider_->consent->Allow({"mic", ""}));
  EXPECT_FALSE(provider_->consent->Allow({"", "cam"}));
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended",
                                      "microphone-start", "camera-start"}),
            provider_->events);
  const auto request_id = provider_->requests[0].owner.request;
  EXPECT_EQ(request_id, provider_->microphone.request_id);
  EXPECT_EQ(request_id, provider_->camera.request_id);
  EXPECT_NE(provider_->microphone.owner.generation,
            provider_->camera.owner.generation);

  StartMicrophone();
  EXPECT_FALSE(ready_);
  StartCamera();
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_EQ(1, ready_count_);
  EXPECT_EQ(audio_->registered.front(), (*ready_)->microphone);
  EXPECT_EQ(video_->registered.front(), (*ready_)->camera);
  EXPECT_EQ(microphone_id_, (*ready_)->microphone_id);
  EXPECT_EQ("cam", (*ready_)->camera_id);
  EXPECT_TRUE(microphone_->HasConsent(document_, microphone_id_));
  EXPECT_TRUE(camera_->HasGrant(document_, "cam"));
}

// Clarification 6: a start failure before the page has its streams ends
// every stream of the request START_FAILED, once each, and the page gets the
// failing start's error.
TEST_F(DeviceRequestsTest, StartFailureEndsEveryStreamStartFailed) {
  auto releases = Request(Both());
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  auto microphone_reply = provider_->microphone_reply;
  ASSERT_TRUE(provider_->camera_reply->Fail(CaptureStartFailure::kBusy));
  tasks_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kBusy, ready_->error());
  EXPECT_EQ(1, ready_count_);
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed},
            Endings(provider_->microphone.owner.generation));
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed},
            Endings(provider_->camera.owner.generation));
  EXPECT_FALSE(microphone_reply->Started(1, 8));
  releases = {};
  tasks_.RunUntilIdle();
  EXPECT_EQ(2u, provider_->endings.size());
  EXPECT_TRUE(audio_->registered.empty());
}

// The same when the other stream was already live, but not yet the page's.
TEST_F(DeviceRequestsTest, StartFailureEndsALiveUnpublishedSibling) {
  auto releases = Request(Both());
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  StartMicrophone();
  ASSERT_EQ(1u, audio_->registered.size());
  ASSERT_TRUE(provider_->camera_reply->Fail(CaptureStartFailure::kNotFound));
  tasks_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed},
            Endings(provider_->microphone.owner.generation));
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed},
            Endings(provider_->camera.owner.generation));
  EXPECT_EQ(audio_->registered, audio_->revoked);
}

// After publication each stream ends on its own (v3 section 4, row 10).
TEST_F(DeviceRequestsTest, PublishedStreamsEndIndependently) {
  auto releases = Request(Both());
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  StartMicrophone();
  StartCamera();
  ASSERT_TRUE(ready_ && ready_->has_value());
  camera_->DeviceError((*ready_)->camera);
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError},
            Endings(provider_->camera.owner.generation));
  EXPECT_TRUE(Endings(provider_->microphone.owner.generation).empty());
  releases.microphone.RunAndReset(CaptureStopReason::kDocumentEnded);
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded},
            Endings(provider_->microphone.owner.generation));
}

// Clarification 2: a page abort before the page has the streams.
TEST_F(DeviceRequestsTest, PageAbortEndsBothPendingStartsOnce) {
  auto releases = Request(Both());
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  releases.camera.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks_.RunUntilIdle();
  releases.microphone.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted},
            Endings(provider_->microphone.owner.generation));
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted},
            Endings(provider_->camera.owner.generation));
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
  EXPECT_EQ(1, ready_count_);
}

// Decision 21 per kind: a granted microphone isn't asked again; the request
// asks only for the camera, and still starts both.
TEST_F(DeviceRequestsTest, AGrantedKindIsNotAskedAgain) {
  ASSERT_TRUE(microphone_->Grant(document_, microphone_id_));
  auto releases = Request(Both());
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_TRUE(provider_->requests[0].microphones.empty());
  EXPECT_EQ(std::vector<std::string>{"cam"}, provider_->requests[0].cameras);
  EXPECT_FALSE(provider_->consent->Allow({"mic", "cam"}));
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"", "cam"}));
  tasks_.RunUntilIdle();
  StartMicrophone();
  StartCamera();
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_EQ(microphone_id_, (*ready_)->microphone_id);
}

// Decision (h): a kind without a bound provider denies the whole request.
TEST_F(DeviceRequestsTest, AnUnboundKindDeniesTheMixedRequest) {
  camera_->Unbind();
  tasks_.RunUntilIdle();
  provider_->events.clear();
  auto releases = Request(Both());
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, ready_->error());
  EXPECT_TRUE(provider_->events.empty());
}

TEST_F(DeviceRequestsTest, DenialEndsTheRequestWithoutStreams) {
  auto releases = Request(Both());
  std::exchange(provider_->consent, nullptr)->Deny();
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kDenied}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, ready_->error());
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended"}),
            provider_->events);
  EXPECT_FALSE(microphone_->HasConsent(document_, microphone_id_));
  EXPECT_FALSE(camera_->HasGrant(document_, "cam"));
}

// An unbind of either kind cancels a pending request that needs it, before
// that kind's OnUnbound.
TEST_F(DeviceRequestsTest, CameraUnbindCancelsAPendingMixedRequest) {
  auto releases = Request(Both());
  camera_->Unbind();
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "unbound"}),
            provider_->events);
  EXPECT_EQ(std::vector{CaptureEndReason::kUnbound}, provider_->cancelled);
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
}

// A camera that left the catalog can't be chosen any more.
TEST_F(DeviceRequestsTest, ARemovedCameraFailsTheAnswer) {
  auto releases = Request(Both());
  requests_.RemoveCamera("cam");
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", "cam"}));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kFailed}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_FALSE(provider_->microphone_reply);
}

// Decision (f): the request reports the page's requested devices (the app's
// IDs) with their exactness, and the catalog generation, which advances with
// each accepted catalog.
TEST_F(DeviceRequestsTest, RequestReportsRequestedDevicesAndGeneration) {
  auto first = Request(Both(), {{microphone_id_}, true, {"cam"}, false});
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_EQ((RequestedDevices{{"mic"}, true, {"cam"}, false}),
            provider_->requests[0].requested);
  EXPECT_EQ(1u, provider_->requests[0].catalog_generation);
  std::exchange(provider_->consent, nullptr)->Deny();
  tasks_.RunUntilIdle();

  ASSERT_TRUE(microphone_->SetCatalog(binding_, {{"mic", "Microphone", 1}}));
  auto second = Request(Both());
  ASSERT_EQ(2u, provider_->requests.size());
  EXPECT_EQ(RequestedDevices(), provider_->requests[1].requested);
  EXPECT_EQ(2u, provider_->requests[1].catalog_generation);
}

// Decision (f): unless the request is exact, the app may pick any catalog
// device that meets the page's constraints, not only the default.
TEST_F(DeviceRequestsTest, ANonExactRequestStartsANonDefaultDevice) {
  ASSERT_TRUE(microphone_->SetCatalog(
      binding_, {{"mic", "Microphone", 1}, {"mic2", "Second", 1}}));
  std::vector<std::string> catalog;
  for (const auto& entry : microphone_->Catalog()) {
    catalog.push_back(entry.id);
  }
  auto releases = Request({MicrophoneCandidates(catalog, {}), {}});
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_EQ((std::vector<std::string>{"mic", "mic2"}),
            provider_->requests[0].microphones);
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic2", ""}));
  tasks_.RunUntilIdle();
  EXPECT_EQ("mic2", provider_->microphone.device);
  StartMicrophone();
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_EQ(catalog[1], (*ready_)->microphone_id);
}

// Decision (f): an exact request offers only the requested devices (Blink's
// list); any other pick is refused and leaves the request pending.
TEST_F(DeviceRequestsTest, AnExactRequestRefusesAnyOtherDevice) {
  ASSERT_TRUE(microphone_->SetCatalog(
      binding_, {{"mic", "Microphone", 1}, {"mic2", "Second", 1}}));
  const auto exact = microphone_->Catalog()[1].id;
  std::vector<std::string> catalog;
  for (const auto& entry : microphone_->Catalog()) {
    catalog.push_back(entry.id);
  }
  auto releases = Request({MicrophoneCandidates(catalog, std::vector{exact}), {}},
                          {{exact}, true, {}, false});
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_EQ((RequestedDevices{{"mic2"}, true, {}, false}),
            provider_->requests[0].requested);
  EXPECT_FALSE(provider_->consent->Allow({"mic", ""}));
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic2", ""}));
  tasks_.RunUntilIdle();
  EXPECT_EQ("mic2", provider_->microphone.device);
}

TEST_F(DeviceRequestsTest, RemoveCameraInvalidatesReusedCameraGrant) {
  ASSERT_TRUE(camera_->Grant(document_, "cam"));
  auto releases = Request(Both());
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_TRUE(provider_->requests[0].cameras.empty());
  requests_.RemoveCamera("cam");
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", ""}));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kFailed}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_FALSE(microphone_->HasConsent(document_, microphone_id_));
}

TEST_F(DeviceRequestsTest,
       RevokedReusedMicrophoneGrantIsNotRestoredOnCameraConsent) {
  ASSERT_TRUE(microphone_->Grant(document_, microphone_id_));
  auto releases = Request(Both());
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_TRUE(provider_->requests[0].microphones.empty());
  microphone_->RevokeGrants(binding_, document_);
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"", "cam"}));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kFailed}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_FALSE(microphone_->HasConsent(document_, microphone_id_));
  EXPECT_FALSE(camera_->HasGrant(document_, "cam"));
}

TEST_F(DeviceRequestsTest,
       RevokedReusedCameraGrantIsNotRestoredOnMicrophoneConsent) {
  ASSERT_TRUE(camera_->Grant(document_, "cam"));
  auto releases = Request(Both());
  ASSERT_EQ(1u, provider_->requests.size());
  EXPECT_TRUE(provider_->requests[0].cameras.empty());
  camera_->RevokeGrants(document_);
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"mic", ""}));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kFailed}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_FALSE(microphone_->HasConsent(document_, microphone_id_));
  EXPECT_FALSE(camera_->HasGrant(document_, "cam"));
}

TEST_F(DeviceRequestsTest, MissingMicrophoneFailsWithoutCommittingCameraGrant) {
  ASSERT_TRUE(microphone_->Grant(document_, microphone_id_));
  auto releases = Request(Both());
  ASSERT_TRUE(microphone_->SetCatalog(binding_, {}));
  ASSERT_TRUE(std::exchange(provider_->consent, nullptr)->Allow({"", "cam"}));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kFailed}, provider_->outcomes);
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_FALSE(camera_->HasGrant(document_, "cam"));
}

}  // namespace
}  // namespace alloy::capture
