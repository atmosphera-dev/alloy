// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/display_broker.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/task/sequenced_task_runner.h"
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
    EXPECT_EQ(DisplayStreamKind::kVideo, info.kind);
    EXPECT_EQ(request_ids.back(), info.request_id);
    EXPECT_NE(info.request_id, info.owner.generation);
    stream_id = info.owner.generation;
    events.push_back("start");
    reply = std::move(start);
  }
  void OnAudioStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<AudioStreamStart> start) override {
    EXPECT_EQ(kScreen, info.source);
    EXPECT_EQ(DisplayStreamKind::kAudio, info.kind);
    audio_id = info.owner.generation;
    events.push_back("audio-start");
    audio_reply = std::move(start);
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
  void OnAudioStreamAccounting(uint64_t id,
                               CaptureEndReason reason,
                               MicrophoneIngressAccounting ingress,
                               MicrophonePacketGap app_pending) override {
    events.push_back("audio-accounting");
    accounted_ingress.push_back(ingress);
    accounted_pending.push_back(app_pending);
  }
  std::vector<MicrophoneIngressAccounting> accounted_ingress;
  std::vector<MicrophonePacketGap> accounted_pending;

  std::shared_ptr<DisplayConsent> consent;
  scoped_refptr<VideoStreamStart> reply;
  scoped_refptr<AudioStreamStart> audio_reply;
  uint64_t audio_id = 0;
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
  scoped_refptr<VideoStreamFront> MakeFront(
      Endpoint endpoint,
      const DisplayStreamInfo& info) override {
    fronts.push_back(base::MakeRefCounted<VideoStreamFront>(
        base::SequencedTaskRunner::GetCurrentDefault(), info.owner,
        std::nullopt,
        base::DoNothingAs<void(scoped_refptr<VideoStreamFront>,
                               SubmittedVideoFrame)>()));
    return fronts.back();
  }
  void Register(Endpoint endpoint,
                const DisplayStreamInfo& info,
                VideoStartSettings settings,
                scoped_refptr<VideoStreamFront> front,
                base::OnceCallback<void(bool)> ready) override {
    EXPECT_EQ(kScreen, info.source);
    EXPECT_EQ(kInitial, settings.actual_format);
    EXPECT_EQ(fronts.back(), front);
    registrations.push_back(endpoint);
    registered = std::move(ready);
  }
  std::vector<scoped_refptr<VideoStreamFront>> fronts;
  void Revoke(Endpoint endpoint) override { revocations.push_back(endpoint); }

  std::vector<Endpoint> registrations;
  std::vector<Endpoint> revocations;
  base::OnceCallback<void(bool)> registered;
};

class AudioTransport final : public MicrophoneTransport {
 public:
  void Register(base::UnguessableToken endpoint,
                int channels,
                size_t capacity,
                RecordingEvents recording,
                base::OnceCallback<void(bool)> reply) override {
    EXPECT_EQ(2, channels);
    registrations.push_back(endpoint);
    capacities.push_back(capacity);
    events = std::move(recording);
    registered = std::move(reply);
  }
  bool Push(base::UnguessableToken endpoint, MicrophonePacket packet) override {
    pushed.push_back(endpoint);
    packets.push_back(std::move(packet));
    return true;
  }
  size_t FreeSlots(base::UnguessableToken) const override { return free_slots; }
  void Revoke(base::UnguessableToken endpoint) override {
    revocations.push_back(endpoint);
  }
  void SetMuted(base::UnguessableToken endpoint, bool muted) override {
    mutes.push_back({endpoint, muted});
  }
  std::vector<std::pair<base::UnguessableToken, bool>> mutes;

  std::vector<base::UnguessableToken> registrations;
  std::vector<size_t> capacities;
  std::vector<base::UnguessableToken> pushed;
  std::vector<MicrophonePacket> packets;
  std::vector<base::UnguessableToken> revocations;
  size_t free_slots = 8;
  RecordingEvents events;
  base::OnceCallback<void(bool)> registered;
};

class DisplayBrokerTest : public testing::Test {
 protected:
  using ReadyResult =
      base::expected<DisplayBroker::Granted, CaptureStartFailure>;

  DisplayBrokerTest() : DisplayBrokerTest(/*with_audio=*/false) {}
  explicit DisplayBrokerTest(bool with_audio) {
    auto transport = std::make_unique<TestTransport>();
    transport_ = transport.get();
    std::unique_ptr<AudioTransport> audio;
    if (with_audio) {
      audio = std::make_unique<AudioTransport>();
      audio_ = audio.get();
    }
    broker_ = std::make_unique<DisplayBroker>(provider_, std::move(transport),
                                              owner_, std::move(audio));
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
    audio_ = nullptr;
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
  raw_ptr<AudioTransport> audio_;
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

// Gap 5: the video start carries the transport's front, whose pool Started
// creates at once (any display format); it ends with the stream.
TEST_F(DisplayBrokerTest, TheVideoStreamCarriesTheTransportsFront) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  ASSERT_EQ(1u, transport_->fronts.size());
  const auto front = transport_->fronts[0];
  EXPECT_EQ(front, provider_->reply->front());
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  EXPECT_TRUE(front->Acquire({64, 32, VideoPixelFormat::kNv12}));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_FALSE(front->ended());
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(front->ended());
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
  broker_->RevokeDocument(other, kAllCaptureKinds);
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->endings.empty());
  broker_->RevokeDocument(document_, kCaptureKindMicrophone | kCaptureKindCamera);
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->endings.empty());
  broker_->RevokeDocument(document_, kCaptureKindDisplayVideo);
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

class DisplayAudioBrokerTest : public DisplayBrokerTest {
 protected:
  DisplayAudioBrokerTest() : DisplayBrokerTest(/*with_audio=*/true) {}

  // Consent with audio, both starts answered, video registered.
  CaptureRelease StartPair() {
    auto release = Request(/*audio=*/true);
    EXPECT_TRUE(provider_->consent->Allow({kScreen, true}));
    task_environment_.RunUntilIdle();
    EXPECT_TRUE(provider_->reply->Started(kInitial, 3));
    EXPECT_TRUE(provider_->audio_reply->Started(2, 8));
    task_environment_.RunUntilIdle();
    std::move(transport_->registered).Run(true);
    return release;
  }

  // One interleaved write, its capture time following the previous write's.
  AudioWriteResult Write(uint64_t stream_id,
                         const std::vector<float>& pcm,
                         size_t frames) {
    write_time_ += base::Milliseconds(100);
    return broker_->WriteAudio(stream_id, pcm.data(), frames, write_time_, 0);
  }

  base::TimeTicks write_time_ = base::TimeTicks() + base::Seconds(1);
};

TEST_F(DisplayAudioBrokerTest, TheStartedCapacityReachesTheTransport) {
  auto release = Request(/*audio=*/true);
  ASSERT_TRUE(provider_->consent->Allow({kScreen, true}));
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->reply->Started(kInitial, 3));
  EXPECT_TRUE(provider_->audio_reply->Started(2, 40));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector<size_t>{40}, audio_->capacities);
}

TEST_F(DisplayAudioBrokerTest, AudioIsOfferedOnlyWhenRequested) {
  auto release = Request(/*audio=*/false);
  EXPECT_FALSE(provider_->consent->Allow({kScreen, true}));
  EXPECT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(provider_->audio_reply);
}

TEST_F(DisplayAudioBrokerTest, BothStreamsPublishTogetherOnOneSource) {
  auto release = StartPair();
  // Video is live, audio isn't registered yet: nothing is published.
  EXPECT_FALSE(ready_);
  ASSERT_EQ(1u, audio_->registrations.size());
  std::move(audio_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_EQ(audio_->registrations[0], ready_->value().audio);
  EXPECT_NE(ready_->value().video, ready_->value().audio);
  EXPECT_NE(provider_->stream_id, provider_->audio_id);
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start",
                                      "audio-start"}),
            provider_->events);
}

TEST_F(DisplayAudioBrokerTest, AStartFailureBeforePublicationEndsBoth) {
  auto release = Request(/*audio=*/true);
  ASSERT_TRUE(provider_->consent->Allow({kScreen, true}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  ASSERT_TRUE(provider_->audio_reply->Fail(CaptureStartFailure::kNotFound));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_EQ(CaptureStartFailure::kNotFound, ready_->error());
  EXPECT_EQ((std::vector{CaptureEndReason::kStartFailed,
                         CaptureEndReason::kStartFailed}),
            provider_->endings);
  EXPECT_EQ(1, ready_count_);
}

// Clarification 5: whichever start fails first, the page gets that start's
// error and each stream ends START_FAILED exactly once; never video-only.
TEST_F(DisplayAudioBrokerTest, EitherStartFailureFailsBothStreamsOnceEach) {
  for (const bool audio_fails : {true, false}) {
    provider_->consent.reset();
    ready_.reset();
    ready_count_ = 0;
    provider_->endings.clear();
    provider_->ended_ids.clear();
    auto release = Request(/*audio=*/true);
    ASSERT_TRUE(provider_->consent->Allow({kScreen, true}));
    task_environment_.RunUntilIdle();
    if (audio_fails) {
      // Video is live and registered; audio fails before publication.
      ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
      task_environment_.RunUntilIdle();
      std::move(transport_->registered).Run(true);
      ASSERT_TRUE(provider_->audio_reply->Fail(CaptureStartFailure::kNotFound));
    } else {
      // Audio is registered; video fails.
      ASSERT_TRUE(provider_->audio_reply->Started(2, 8));
      task_environment_.RunUntilIdle();
      std::move(audio_->registered).Run(true);
      ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
    }
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(ready_);
    EXPECT_EQ(audio_fails ? CaptureStartFailure::kNotFound
                          : CaptureStartFailure::kBusy,
              ready_->error());
    EXPECT_EQ(1, ready_count_);
    EXPECT_EQ((std::vector{CaptureEndReason::kStartFailed,
                           CaptureEndReason::kStartFailed}),
              provider_->endings);
    auto ids = provider_->ended_ids;
    std::sort(ids.begin(), ids.end());
    auto expected = std::vector{provider_->stream_id, provider_->audio_id};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(expected, ids);
    // A later page stop or document end changes nothing.
    release.RunAndReset(CaptureStopReason::kTrackStopped);
    task_environment_.RunUntilIdle();
    EXPECT_EQ(2u, provider_->endings.size());
  }
}

TEST_F(DisplayAudioBrokerTest, AProtocolFaultEndsOnlyThatStream) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  EXPECT_FALSE(broker_->ProtocolFault(provider_->audio_id + 100));
  EXPECT_TRUE(broker_->ProtocolFault(provider_->audio_id));
  EXPECT_FALSE(broker_->ProtocolFault(provider_->audio_id));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kProtocolFault}, provider_->endings);
  EXPECT_EQ(std::vector{provider_->audio_id}, provider_->ended_ids);
  EXPECT_EQ(std::vector{ready_->value().audio}, audio_->revocations);
}

// v3 section 2, row 5: revoking one display kind ends only that kind's
// stream; the other keeps running.
TEST_F(DisplayAudioBrokerTest, RevokingOneDisplayKindEndsOnlyItsStream) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  ASSERT_TRUE(ready_ && ready_->has_value());
  broker_->RevokeDocument(document_, kCaptureKindDisplayAudio);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, provider_->endings);
  EXPECT_EQ(std::vector{provider_->audio_id}, provider_->ended_ids);
  broker_->RevokeDocument(document_, kCaptureKindDisplayVideo);
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{provider_->audio_id, provider_->stream_id}),
            provider_->ended_ids);
}

TEST_F(DisplayAudioBrokerTest, AudioEndsIndependentlyWithThePagesReason) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  const auto audio = ready_->value().audio;
  auto audio_release = broker_->ReleaseFor(audio);
  EXPECT_FALSE(broker_->PushAudio(provider_->audio_id, {}));  // Not recording.
  std::move(audio_->events.started).Run();
  EXPECT_TRUE(broker_->PushAudio(provider_->audio_id, {}));
  EXPECT_FALSE(broker_->PushAudio(provider_->stream_id, {}));  // Video.
  const std::vector<float> pcm(2 * kAudioPacketFrames, 0.5f);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            Write(provider_->audio_id, pcm, kAudioPacketFrames));
  // A page stop is recorded; the input pipe's close then retires it.
  audio_release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(provider_->endings.empty());
  std::move(audio_->events.ended).Run(MicrophoneRecordingEnd::kStreamClosed);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kTrackStopped}, provider_->endings);
  EXPECT_EQ(std::vector{provider_->audio_id}, provider_->ended_ids);
  EXPECT_EQ(std::vector{audio}, audio_->revocations);
  EXPECT_FALSE(broker_->PushAudio(provider_->audio_id, {}));
  EXPECT_EQ(AudioWriteResult::kEnded,
            Write(provider_->audio_id, pcm, kAudioPacketFrames));
}

// Clarification 3 for display audio: the mute reaches the utility at once,
// muted writes are dropped, and video streams take no audio mute.
TEST_F(DisplayAudioBrokerTest, AudioMuteIsPushedAndMutedWritesAreDropped) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  const auto audio = ready_->value().audio;
  std::move(audio_->events.started).Run();
  EXPECT_FALSE(broker_->SetAudioMuted(provider_->stream_id, true));
  EXPECT_TRUE(broker_->SetAudioMuted(provider_->audio_id, true));
  EXPECT_EQ((std::vector{std::pair{audio, true}}), audio_->mutes);
  const std::vector<float> pcm(2 * kAudioPacketFrames, 0.5f);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            Write(provider_->audio_id, pcm, kAudioPacketFrames));
  EXPECT_TRUE(audio_->packets.empty());
  EXPECT_TRUE(broker_->SetAudioMuted(provider_->audio_id, false));
  EXPECT_EQ((std::vector{std::pair{audio, true}, std::pair{audio, false}}),
            audio_->mutes);
}

// v3 section 4, row 3: interleaved writes of up to 8192 frames become 10 ms
// planar packets, all or nothing against the stream's free slots.
TEST_F(DisplayAudioBrokerTest, InterleavedWritesArePacketizedAgainstFreeSlots) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  std::vector<float> pcm;
  for (size_t frame = 0; frame < 1000; ++frame) {
    pcm.push_back(frame);
    pcm.push_back(-static_cast<float>(frame));
  }
  // Until the page records, there are no free slots: a gap, not an end.
  EXPECT_EQ(AudioWriteResult::kFull, Write(provider_->audio_id, pcm, 1000));
  // The transport takes three packets when the page starts recording.
  audio_->free_slots = 3;
  std::move(audio_->events.started).Run();
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(provider_->audio_id, pcm, 1000));
  task_environment_.RunUntilIdle();  // The front delivers on the sequence.
  ASSERT_EQ(2u, audio_->packets.size());  // 40 frames wait.
  EXPECT_EQ(1u, audio_->packets[0].gap_count);  // The write before recording.
  EXPECT_EQ(480.0f, audio_->packets[1].planar_pcm[0]);
  EXPECT_EQ(-480.0f, audio_->packets[1].planar_pcm[kAudioPacketFrames]);
  // One slot is left; the next write's two packets don't fit.
  EXPECT_EQ(AudioWriteResult::kFull, Write(provider_->audio_id, pcm, 1000));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(2u, audio_->packets.size());
  EXPECT_EQ(AudioWriteResult::kInvalid, Write(provider_->audio_id, pcm, 0));
  EXPECT_EQ(AudioWriteResult::kInvalid, Write(provider_->stream_id, pcm, 1000));
  EXPECT_EQ(AudioWriteResult::kEnded,
            Write(provider_->audio_id + 100, pcm, 1000));
  EXPECT_TRUE(provider_->endings.empty());
}

// 2A (j): app loss that no packet carried reaches the end accounting, just
// before the stream's end.
TEST_F(DisplayAudioBrokerTest, AppLossWithoutAFollowingPacketIsAccountedAtTheEnd) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  audio_->free_slots = 0;
  std::move(audio_->events.started).Run();
  const std::vector<float> pcm(2 * 960, 0.5f);
  ASSERT_EQ(AudioWriteResult::kFull, Write(provider_->audio_id, pcm, 960));
  ASSERT_TRUE(broker_->EndStream(provider_->audio_id));
  // Note 3: taken as the stream retires, like the microphone's.
  ASSERT_FALSE(provider_->events.empty());
  EXPECT_EQ("audio-accounting", provider_->events.back());
  task_environment_.RunUntilIdle();
  EXPECT_EQ("end", provider_->events.back());
  ASSERT_EQ(1u, provider_->accounted_pending.size());
  EXPECT_EQ(1u, provider_->accounted_pending[0].count);
  EXPECT_EQ(base::Milliseconds(20), provider_->accounted_pending[0].duration);
}

TEST_F(DisplayAudioBrokerTest, PipeEndingsWithoutAPageReason) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  std::move(audio_->events.started).Run();
  // A lost AudioService is a device error; the video stream is unaffected.
  std::move(audio_->events.ended).Run(MicrophoneRecordingEnd::kServiceLost);
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
  // A release without a page reason ends at once as a document end.
  release.RunAndReset();
  task_environment_.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureEndReason::kDeviceError,
                         CaptureEndReason::kDocumentEnded}),
            provider_->endings);
}

// Decision 2026-12-13 (g): HasActiveVideoStream is true only while that exact
// document has a live display video stream.
TEST_F(DisplayBrokerTest, HasActiveVideoStreamReflectsLiveDocumentVideoOnly) {
  const auto other = owner_->OpenDocument();
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));
  EXPECT_FALSE(broker_->HasActiveVideoStream(other));

  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  // Pending start is not live yet.
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));
  std::move(transport_->registered).Run(true);
  EXPECT_TRUE(broker_->HasActiveVideoStream(document_));
  EXPECT_FALSE(broker_->HasActiveVideoStream(other));

  release.RunAndReset(CaptureStopReason::kTrackStopped);
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));

  // RevokeDocument and Unbind also clear it immediately.
  auto release2 = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_TRUE(broker_->HasActiveVideoStream(document_));
  broker_->RevokeDocument(document_, kCaptureKindDisplayVideo);
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));

  auto release3 = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  EXPECT_TRUE(broker_->HasActiveVideoStream(document_));
  owner_->RetireDocument(document_);
  EXPECT_FALSE(broker_->HasActiveVideoStream(document_));
}

TEST_F(DisplayAudioBrokerTest,
       FirstStartFailureWinsAcrossQueuedSiblingFailuresInBothOrders) {
  for (const bool audio_first : {true, false}) {
    provider_->consent.reset();
    ready_.reset();
    ready_count_ = 0;
    provider_->endings.clear();
    provider_->ended_ids.clear();
    auto release = Request(/*audio=*/true);
    ASSERT_TRUE(provider_->consent->Allow({kScreen, true}));
    task_environment_.RunUntilIdle();
    if (audio_first) {
      ASSERT_TRUE(provider_->audio_reply->Fail(CaptureStartFailure::kNotFound));
      ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
    } else {
      ASSERT_TRUE(provider_->reply->Fail(CaptureStartFailure::kBusy));
      ASSERT_TRUE(provider_->audio_reply->Fail(CaptureStartFailure::kNotFound));
    }
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(ready_);
    EXPECT_EQ(audio_first ? CaptureStartFailure::kNotFound
                          : CaptureStartFailure::kBusy,
              ready_->error());
    EXPECT_EQ(1, ready_count_);
    EXPECT_EQ((std::vector{CaptureEndReason::kStartFailed,
                           CaptureEndReason::kStartFailed}),
              provider_->endings);
  }
}

TEST_F(DisplayAudioBrokerTest,
       DeviceErrorDuringAudioRegistrationRetiresInsteadOfPublishing) {
  auto release = Request(/*audio=*/true);
  ASSERT_TRUE(provider_->consent->Allow({kScreen, true}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  ASSERT_TRUE(provider_->audio_reply->Started(2, 8));
  task_environment_.RunUntilIdle();
  std::move(transport_->registered).Run(true);
  ASSERT_TRUE(broker_->DeviceError(provider_->audio_id));
  EXPECT_FALSE(broker_->DeviceError(provider_->audio_id));
  std::move(audio_->registered).Run(true);
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
  EXPECT_EQ((std::vector{CaptureEndReason::kDeviceError,
                         CaptureEndReason::kDeviceError}),
            provider_->endings);
}

TEST_F(DisplayBrokerTest,
       DeviceErrorDuringVideoRegistrationRetiresInsteadOfPublishing) {
  auto release = Request();
  ASSERT_TRUE(provider_->consent->Allow({kScreen, false}));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(provider_->reply->Started(kInitial, 3));
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(broker_->DeviceError(provider_->stream_id));
  std::move(transport_->registered).Run(true);
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(ready_);
  EXPECT_FALSE(ready_->has_value());
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider_->endings);
}

TEST_F(DisplayAudioBrokerTest, PreRecordingPushAudioDropIsCountedAndCarriesGap) {
  auto release = StartPair();
  std::move(audio_->registered).Run(true);
  MicrophonePacket early{std::vector<float>(2 * 480, 0.25f),
                         base::TimeTicks() + base::Seconds(1), {}, 0};
  EXPECT_FALSE(broker_->PushAudio(provider_->audio_id, std::move(early)));
  std::move(audio_->events.started).Run();
  MicrophonePacket live{std::vector<float>(2 * 480, 0.5f),
                        base::TimeTicks() + base::Seconds(1) +
                            base::Milliseconds(10),
                        {},
                        0};
  EXPECT_TRUE(broker_->PushAudio(provider_->audio_id, std::move(live)));
  ASSERT_EQ(1u, audio_->packets.size());
  EXPECT_EQ(1u, audio_->packets[0].gap_count);
  EXPECT_EQ(base::Milliseconds(10), audio_->packets[0].gap_duration);
  ASSERT_TRUE(broker_->EndStream(provider_->audio_id));
  task_environment_.RunUntilIdle();
  ASSERT_EQ(1u, provider_->accounted_ingress.size());
  EXPECT_EQ(1u, provider_->accounted_ingress[0].dropped_packets);
}

}  // namespace
}  // namespace alloy::capture
