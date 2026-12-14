// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/microphone_broker.h"

#include "brave/alloy/guest/capture/device_requests.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/test/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/test/task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Endpoint = MicrophoneBroker::Endpoint;
using Document = MicrophoneBroker::Document;
using ReadyResult = base::expected<Endpoint, CaptureStartFailure>;

class Provider final : public MicrophoneProvider {
 public:
  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> value) override {
    EXPECT_EQ(info.origin, "https://example.test");
    EXPECT_EQ(info.microphones, std::vector<std::string>{"mic"});
    EXPECT_TRUE(info.cameras.empty());
    events.push_back("request");
    requests.push_back(info.owner);
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t id,
                             CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    EXPECT_EQ(requests.back().request, id);
    events.push_back("request-ended");
    outcomes.push_back(outcome);
    if (outcome == CaptureRequestOutcome::kCancelled) {
      cancelled.push_back(reason);
    }
  }
  void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                          scoped_refptr<AudioStreamStart> start) override {
    EXPECT_EQ(info.device, "mic");
    events.push_back("start");
    started.push_back(info);
    reply = std::move(start);
  }
  void OnAudioStreamAccounting(uint64_t,
                               CaptureEndReason,
                               MicrophoneIngressAccounting ingress,
                               MicrophonePacketGap pending) override {
    events.push_back("accounting");
    accounted_ingress.push_back(ingress);
    accounted.push_back(pending);
  }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    events.push_back("end");
    ended.push_back(id);
    endings.push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::shared_ptr<DeviceConsent> consent;
  scoped_refptr<AudioStreamStart> reply;
  std::vector<guest::Owner> requests;
  std::vector<MicrophoneStreamInfo> started;
  std::vector<std::string> events;
  std::vector<CaptureRequestOutcome> outcomes;
  std::vector<CaptureEndReason> cancelled;
  std::vector<uint64_t> ended;
  std::vector<CaptureEndReason> endings;
  std::vector<MicrophoneIngressAccounting> accounted_ingress;
  std::vector<MicrophonePacketGap> accounted;
};

class Transport final : public MicrophoneTransport {
 public:
  void Register(Endpoint endpoint,
                int channels_value,
                size_t capacity,
                RecordingEvents events,
                base::OnceCallback<void(bool)> reply) override {
    registered.push_back(endpoint);
    channels.push_back(channels_value);
    capacities.push_back(capacity);
    recording.insert_or_assign(endpoint, std::move(events));
    if (delay_registration) {
      registered_callback = std::move(reply);
    } else {
      std::move(reply).Run(!fail_registration_inline);
    }
  }
  bool Push(Endpoint endpoint, MicrophonePacket packet) override {
    packets.push_back({endpoint, packet.first_sample});
    pushed.push_back(std::move(packet));
    return true;
  }
  size_t FreeSlots(Endpoint) const override { return free_slots; }
  void Revoke(Endpoint endpoint) override {
    recording.erase(endpoint);
    revoked.push_back(endpoint);
  }
  void SetMuted(Endpoint endpoint, bool muted) override {
    mutes.push_back({endpoint, muted});
  }
  void SetReference(Endpoint endpoint, base::UnguessableToken reference) override {
    references.push_back({endpoint, reference});
  }
  void StartRecording(Endpoint endpoint) {
    auto event = std::move(recording.at(endpoint).started);
    std::move(event).Run();
  }
  void EndRecording(Endpoint endpoint,
                    MicrophoneRecordingEnd end =
                        MicrophoneRecordingEnd::kServiceLost) {
    auto event = std::move(recording.at(endpoint).ended);
    std::move(event).Run(end);
  }

  bool delay_registration = false;
  size_t free_slots = kDefaultAudioCapacity;
  base::OnceCallback<void(bool)> registered_callback;
  std::vector<Endpoint> registered;
  std::vector<int> channels;
  std::vector<size_t> capacities;
  std::vector<Endpoint> revoked;
  std::map<Endpoint, RecordingEvents> recording;
  std::vector<std::pair<Endpoint, base::TimeTicks>> packets;
  std::vector<MicrophonePacket> pushed;
  std::vector<std::pair<Endpoint, bool>> mutes;
  std::vector<std::pair<Endpoint, base::UnguessableToken>> references;
  bool fail_registration_inline = false;
};

class NoReferenceTransport final : public PlayoutReferenceTransport {
 public:
  void Register(base::UnguessableToken, int) override {}
  void Push(base::UnguessableToken, MicrophonePacket) override {}
  void Mark(base::UnguessableToken, bool) override {}
  size_t FreeSlots(base::UnguessableToken) const override { return 8; }
  void Revoke(base::UnguessableToken) override {}
};

class MicrophoneBrokerTest : public testing::Test {
 protected:
  void SetUp() override {
    auto utility = std::make_unique<Transport>();
    transport = utility.get();
    broker = base::MakeRefCounted<MicrophoneBroker>(view_owner,
                                                    std::move(utility));
    requests.SetMicrophone(broker->GetWeakPtr());
    document = view_owner->OpenDocument();
  }

  void TearDown() override {
    broker->Close();
    tasks.RunUntilIdle();
    transport = nullptr;
  }

  void Bind(int channels = 1) {
    binding = broker->Bind(provider);
    ASSERT_TRUE(broker->SetCatalog(binding, {{"mic", "Microphone", channels}}));
    catalog_id = broker->Catalog().front().id;
    EXPECT_NE(catalog_id, "mic");
  }

  CaptureRelease Request(Document doc, std::optional<ReadyResult>* ready) {
    DeviceRequestInfo info;
    info.origin = "https://example.test";
    auto release =
        std::move(requests
                      .Request(doc, std::move(info), {{catalog_id}, {}},
                               base::BindLambdaForTesting(
                                   [this, ready](base::expected<DeviceRequests::Granted,
                                                                CaptureStartFailure>
                                                     result) {
                                     EXPECT_FALSE(*ready);
                                     if (!result.has_value()) {
                                       ready->emplace(base::unexpected(result.error()));
                                       return;
                                     }
                                     EXPECT_EQ(catalog_id, result->microphone_id);
                                     EXPECT_TRUE(result->camera.is_empty());
                                     ready->emplace(result->microphone);
                                   }))
                      .microphone);
    tasks.RunUntilIdle();
    return release;
  }

  // Answers the pending request (if any), starts and registers the stream.
  Endpoint Live(CaptureRelease* release, size_t capacity = 8) {
    std::optional<ReadyResult> ready;
    *release = Request(document, &ready);
    if (provider->consent) {
      EXPECT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
      tasks.RunUntilIdle();
    }
    EXPECT_TRUE(provider->reply &&
                std::exchange(provider->reply, nullptr)->Started(1, capacity));
    tasks.RunUntilIdle();
    EXPECT_TRUE(ready && ready->has_value());
    return ready && ready->has_value() ? ready->value() : Endpoint();
  }

  uint64_t StreamId() const { return provider->started.back().owner.generation; }

  base::test::TaskEnvironment tasks;
  scoped_refptr<MicrophoneBroker> broker;
  const std::shared_ptr<guest::ViewReferee> referee =
      std::make_shared<guest::ViewReferee>(1);
  const std::shared_ptr<CaptureViewOwner> view_owner =
      std::make_shared<CaptureViewOwner>(1, referee);
  std::shared_ptr<Provider> provider = std::make_shared<Provider>();
  DeviceRequests requests{view_owner};
  raw_ptr<Transport> transport;
  Document document = 0;
  MicrophoneBroker::Binding binding;
  std::string catalog_id;
};

// Note 3: one accounting rule for every audio kind.
TEST(AudioStreamAccountingTest, TakesIngressAndTheFrontsPendingLoss) {
  base::test::TaskEnvironment tasks;
  class Accounted final : public MicrophoneTransport {
   public:
    void Register(base::UnguessableToken, int, size_t, RecordingEvents,
                  base::OnceCallback<void(bool)>) override {}
    bool Push(base::UnguessableToken, MicrophonePacket) override { return false; }
    size_t FreeSlots(base::UnguessableToken) const override { return 0; }
    MicrophoneIngressAccounting Accounting(base::UnguessableToken) const override {
      return {4, true};
    }
    void Revoke(base::UnguessableToken) override {}
  } transport;
  auto front = base::MakeRefCounted<AudioStreamFront>(
      tasks.GetMainThreadTaskRunner(), base::DoNothing(),
      /*publish_gaps=*/false);
  front->Start(1);
  const float pcm[960] = {};
  ASSERT_EQ(AudioWriteResult::kFull,
            front->Write(pcm, 960, base::TimeTicks::Now(), 0));
  const auto endpoint = base::UnguessableToken::Create();
  auto accounting = TakeAudioStreamAccounting(transport, endpoint, front.get());
  EXPECT_EQ(4u, accounting.ingress.dropped_packets);
  EXPECT_EQ(1u, accounting.app_pending.count);
  accounting = TakeAudioStreamAccounting(transport, endpoint, nullptr);
  EXPECT_EQ(0u, accounting.app_pending.count);
}

TEST(MicrophoneRecordingEndTest, OnlyALostServiceIsADeviceError) {
  EXPECT_EQ(CaptureStopReason::kDeviceError,
            MicrophoneRecordingEndReason(MicrophoneRecordingEnd::kServiceLost));
  EXPECT_EQ(CaptureStopReason::kDocumentEnded,
            MicrophoneRecordingEndReason(MicrophoneRecordingEnd::kStreamClosed));
  EXPECT_EQ(CaptureStopReason::kDocumentEnded,
            ResolvePageStopReason(CaptureStopReason::kUnspecified));
  for (auto reason : {CaptureStopReason::kTrackStopped,
                      CaptureStopReason::kDocumentEnded,
                      CaptureStopReason::kDeviceError,
                      CaptureStopReason::kViewClosed}) {
    EXPECT_EQ(reason, ResolvePageStopReason(reason));
  }
}

// Decision (d): a recorded page reason wins over the recording end's cause.
TEST(MicrophoneRecordingEndTest, RecordedPageReasonWins) {
  EXPECT_EQ(CaptureEndReason::kTrackStopped,
            AudioRecordingEndReason(CaptureStopReason::kTrackStopped,
                                    MicrophoneRecordingEnd::kServiceLost, true));
  EXPECT_EQ(CaptureEndReason::kDeviceError,
            AudioRecordingEndReason(CaptureStopReason::kUnspecified,
                                    MicrophoneRecordingEnd::kServiceLost, true));
  EXPECT_EQ(CaptureEndReason::kDocumentEnded,
            AudioRecordingEndReason(CaptureStopReason::kUnspecified,
                                    MicrophoneRecordingEnd::kStreamClosed, true));
}

TEST_F(MicrophoneBrokerTest, RecordingEndUsesFirstReasonOrDeviceError) {
  Bind();
  const std::vector reasons = {CaptureStopReason::kTrackStopped,
                               CaptureStopReason::kDocumentEnded,
                               CaptureStopReason::kDeviceError};
  for (auto reason : reasons) {
    CaptureRelease release;
    const auto endpoint = Live(&release);
    transport->StartRecording(endpoint);
    const auto previous_ends = provider->endings.size();
    if (reason != CaptureStopReason::kDeviceError) {
      release.RunAndReset(reason);
      tasks.RunUntilIdle();
      EXPECT_EQ(previous_ends, provider->endings.size());
    }
    transport->EndRecording(endpoint);
    tasks.RunUntilIdle();
    ASSERT_EQ(previous_ends + 1, provider->endings.size());
  }
  EXPECT_EQ((std::vector{CaptureEndReason::kTrackStopped,
                         CaptureEndReason::kDocumentEnded,
                         CaptureEndReason::kDeviceError}),
            provider->endings);
}

// Decision (e): the renderer's input stream closed without a page reason, so
// the renderer side went away. That is a document end, not a device error.
TEST_F(MicrophoneBrokerTest, StreamClosedWithoutPageReasonEndsDocument) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  transport->StartRecording(endpoint);
  transport->EndRecording(endpoint, MicrophoneRecordingEnd::kStreamClosed);
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider->endings);
}

// Decision (e): the UI request was torn down without a page reason (a killed
// renderer). The stream ends at once as a document end; a later stream or
// service end doesn't add a second ending.
TEST_F(MicrophoneBrokerTest, ReleaseWithoutPageReasonEndsDocumentAtOnce) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  transport->StartRecording(endpoint);
  auto ended = std::move(transport->recording.at(endpoint).ended);
  release.RunAndReset();
  EXPECT_EQ(std::vector{endpoint}, transport->revoked);
  std::move(ended).Run(MicrophoneRecordingEnd::kServiceLost);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider->endings);
}

// A page reason is recorded first; the stream ends when the recording ends.
TEST_F(MicrophoneBrokerTest, ReleaseWithPageReasonWaitsForStreamEnd) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  transport->StartRecording(endpoint);
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks.RunUntilIdle();
  EXPECT_TRUE(provider->endings.empty());
  EXPECT_TRUE(transport->revoked.empty());
  transport->EndRecording(endpoint, MicrophoneRecordingEnd::kServiceLost);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kTrackStopped}, provider->endings);
}

TEST_F(MicrophoneBrokerTest, ViewCloseEndsLiveSessionOnceWithViewClosed) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  transport->StartRecording(endpoint);

  view_owner->CloseView();
  view_owner->RetireDocument(document);
  release.RunAndReset(CaptureStopReason::kDocumentEnded);
  tasks.RunUntilIdle();

  EXPECT_EQ(std::vector{endpoint}, transport->revoked);
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, provider->endings);
  EXPECT_EQ("unbound", provider->events.back());
}

TEST_F(MicrophoneBrokerTest, CaptureKindsShareDocumentWithoutTicketCollision) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  transport->StartRecording(endpoint);

  const auto other = view_owner->OpenDocument();
  int unrelated_ends = 0;
  const auto unrelated =
      view_owner->Admit(other, [&](auto) { ++unrelated_ends; });
  ASSERT_TRUE(unrelated);

  int video_ends = 0;
  const auto video = view_owner->Admit(document, [&](auto) {
    EXPECT_FALSE(broker->HasConsent(document, catalog_id));
    ++video_ends;
  });
  ASSERT_TRUE(video);
  int display_ends = 0;
  const auto display_video =
      view_owner->Admit(document, [&](auto) { ++display_ends; });
  const auto display_audio =
      view_owner->Admit(document, [&](auto) { ++display_ends; });
  ASSERT_TRUE(display_video);
  ASSERT_TRUE(display_audio);
  const auto mic = provider->started.front().owner;
  const std::set<uint64_t> generations{mic.generation, video->owner.generation,
                                       display_video->owner.generation,
                                       display_audio->owner.generation};
  EXPECT_EQ(4u, generations.size());
  EXPECT_EQ(mic.document, video->owner.document);
  EXPECT_EQ(video->owner.document, display_video->owner.document);
  EXPECT_EQ(video->owner.document, display_audio->owner.document);

  view_owner->RetireDocument(document);
  view_owner->RetireDocument(document);
  tasks.RunUntilIdle();
  EXPECT_EQ(1, video_ends);
  EXPECT_EQ(2, display_ends);
  EXPECT_EQ(std::vector{mic.generation}, provider->ended);
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider->endings);
  EXPECT_FALSE(referee->Pending(video->ticket));
  EXPECT_FALSE(referee->Pending(display_video->ticket));
  EXPECT_FALSE(referee->Pending(display_audio->ticket));
  EXPECT_FALSE(view_owner->Admit(document, [](auto) {}));
  EXPECT_TRUE(referee->Pending(unrelated->ticket));
  EXPECT_EQ(0, unrelated_ends);
  view_owner->RetireDocument(other);
  EXPECT_EQ(1, unrelated_ends);
}

TEST_F(MicrophoneBrokerTest, NoProviderAndExplicitDenialNeverRegister) {
  std::optional<ReadyResult> no_provider;
  Request(document, &no_provider);
  ASSERT_TRUE(no_provider);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, no_provider->error());
  EXPECT_TRUE(broker->Catalog().empty());

  Bind();
  std::optional<ReadyResult> denied;
  auto release = Request(document, &denied);
  EXPECT_FALSE(denied);
  std::move(provider->consent)->Deny();
  tasks.RunUntilIdle();
  ASSERT_TRUE(denied);
  EXPECT_EQ(CaptureStartFailure::kNotAllowed, denied->error());
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kDenied}, provider->outcomes);
  EXPECT_TRUE(transport->registered.empty());
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
}

// Decision 21: the grant outlives the stream. A later request from the same
// document skips the provider's request and gets a fresh stream ID; the old
// stream's ID no longer addresses anything.
TEST_F(MicrophoneBrokerTest, GrantOutlivesStreamAndSkipsTheRequest) {
  Bind();
  CaptureRelease first_release;
  const auto first = Live(&first_release);
  const auto first_id = StreamId();
  transport->StartRecording(first);
  const float pcm[kAudioPacketFrames] = {};
  const auto time = base::TimeTicks::Now();
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(first_id, pcm, kAudioPacketFrames, time, 0));
  tasks.RunUntilIdle();  // The front delivers on the broker sequence.
  transport->EndRecording(first);
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kEnded,
            broker->WriteAudio(first_id, pcm, kAudioPacketFrames,
                               time + base::Milliseconds(10), 0));

  CaptureRelease second_release;
  const auto second = Live(&second_release);
  EXPECT_EQ(1u, provider->requests.size());
  EXPECT_NE(first, second);
  ASSERT_EQ(2u, provider->started.size());
  EXPECT_NE(first_id, StreamId());
  EXPECT_EQ(0u, provider->started.back().request_id);
  transport->StartRecording(second);
  const auto next = time + base::Milliseconds(20);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(StreamId(), pcm, kAudioPacketFrames, next, 0));
  tasks.RunUntilIdle();
  EXPECT_EQ(transport->packets,
            (std::vector{std::pair{first, time}, std::pair{second, next}}));
  broker->Close();
  tasks.RunUntilIdle();
  EXPECT_EQ(transport->revoked, transport->registered);
}

TEST_F(MicrophoneBrokerTest, StaleDocumentConsentCannotCrossNavigation) {
  Bind();
  std::optional<ReadyResult> stale;
  auto stale_release = Request(document, &stale);
  view_owner->RetireDocument(document);
  tasks.RunUntilIdle();
  ASSERT_TRUE(stale);
  EXPECT_FALSE(stale->has_value());
  EXPECT_EQ(std::vector{CaptureEndReason::kDocumentEnded}, provider->cancelled);
  EXPECT_FALSE(std::move(provider->consent)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  EXPECT_TRUE(transport->registered.empty());

  document = view_owner->OpenDocument();
  CaptureRelease release;
  const auto live = Live(&release);
  view_owner->RetireDocument(document);
  tasks.RunUntilIdle();
  EXPECT_EQ(transport->revoked, std::vector{live});
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
}

// v3 section 2, rows 3-4: unique, non-empty IDs with 1 or 2 channels.
TEST(MicrophoneCatalogTest, ValidOnlyWithUniqueIdsAndOneOrTwoChannels) {
  EXPECT_TRUE(IsValidMicrophoneCatalog({}));
  EXPECT_TRUE(IsValidMicrophoneCatalog(
      std::vector<MicrophoneDevice>{{"a", "A", 1}, {"b", "", 2}}));
  EXPECT_FALSE(IsValidMicrophoneCatalog(
      std::vector<MicrophoneDevice>{{"a", "A", 1}, {"a", "B", 1}}));
  EXPECT_FALSE(IsValidMicrophoneCatalog(std::vector<MicrophoneDevice>{{"", "A", 1}}));
  EXPECT_FALSE(IsValidMicrophoneCatalog(std::vector<MicrophoneDevice>{{"a", "A", 0}}));
  EXPECT_FALSE(IsValidMicrophoneCatalog(std::vector<MicrophoneDevice>{{"a", "A", 3}}));
}

// Decision (f): every accepted catalog advances the view's generation; a
// rejected one doesn't.
TEST_F(MicrophoneBrokerTest, AcceptedCatalogsAdvanceTheGeneration) {
  Bind();
  const auto first = view_owner->catalog_generation();
  EXPECT_EQ(1u, first);
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "Microphone", 1}}));
  EXPECT_EQ(first + 1, view_owner->catalog_generation());
  EXPECT_FALSE(broker->SetCatalog(binding, {{"mic", "A", 1}, {"mic", "B", 1}}));
  EXPECT_FALSE(broker->SetCatalog(binding, {{"mic", "A", 3}}));
  EXPECT_EQ(first + 1, view_owner->catalog_generation());
}

TEST_F(MicrophoneBrokerTest, CatalogRemovalAndBindingReplacementRetireGrants) {
  Bind();
  const auto initial_id = catalog_id;
  CaptureRelease first_release;
  const auto first = Live(&first_release);
  EXPECT_TRUE(broker->HasConsent(document, initial_id));
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "New label", 1}}));
  EXPECT_EQ(broker->Catalog().front().id, initial_id);
  EXPECT_TRUE(broker->SetCatalog(binding, {}));
  tasks.RunUntilIdle();
  EXPECT_FALSE(broker->HasConsent(document, initial_id));
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceRemoved}, provider->endings);
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "New label", 1}}));
  catalog_id = broker->Catalog().front().id;
  EXPECT_NE(catalog_id, initial_id);

  CaptureRelease second_release;
  const auto second = Live(&second_release);
  EXPECT_EQ(2u, provider->requests.size());
  EXPECT_TRUE(broker->HasConsent(document, catalog_id));
  const auto retired_binding = binding;
  const auto retired_id = catalog_id;
  const auto previous = provider;
  provider = std::make_shared<Provider>();
  Bind();
  tasks.RunUntilIdle();
  EXPECT_NE(catalog_id, retired_id);
  EXPECT_FALSE(broker->HasConsent(document, retired_id));
  EXPECT_FALSE(broker->SetCatalog(retired_binding, {}));
  EXPECT_EQ((std::vector{CaptureEndReason::kDeviceRemoved,
                         CaptureEndReason::kUnbound}),
            previous->endings);
  EXPECT_EQ("unbound", previous->events.back());
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  EXPECT_TRUE(broker->Catalog().empty());
  EXPECT_EQ(transport->revoked, (std::vector{first, second}));
}

TEST_F(MicrophoneBrokerTest, RevokeWhileRegisteringDoesNotResurrectEndpoint) {
  Bind();
  transport->delay_registration = true;
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  EXPECT_TRUE(std::move(provider->consent)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  EXPECT_TRUE(provider->reply->Started(1, 8));
  tasks.RunUntilIdle();
  EXPECT_FALSE(ready);
  broker->RevokeGrants(binding, document);
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready);
  EXPECT_FALSE(ready->has_value());
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, provider->endings);
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
  EXPECT_EQ(transport->revoked, transport->registered);
  std::move(transport->registered_callback).Run(true);
  tasks.RunUntilIdle();
  EXPECT_EQ(1u, provider->endings.size());
}

// v3 sections 3-4: the request ends ADMITTED before its stream starts, and
// an unbind ends the stream before OnUnbound.
TEST_F(MicrophoneBrokerTest, RequestStreamAndUnbindOutcomesInOrder) {
  Bind();
  CaptureRelease release;
  Live(&release);
  ASSERT_EQ(1u, provider->started.size());
  EXPECT_EQ(provider->requests.front().request,
            provider->started.front().request_id);
  EXPECT_NE(provider->started.front().request_id, StreamId());
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start",
                                      "accounting", "end", "unbound"}),
            provider->events);
  EXPECT_EQ(std::vector{CaptureRequestOutcome::kAdmitted}, provider->outcomes);
  EXPECT_EQ(std::vector{CaptureEndReason::kUnbound}, provider->endings);
}

TEST_F(MicrophoneBrokerTest, UnbindCancelsPendingRequestBeforeUnbound) {
  Bind();
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "unbound"}),
            provider->events);
  EXPECT_EQ(std::vector{CaptureEndReason::kUnbound}, provider->cancelled);
  ASSERT_TRUE(ready);
  EXPECT_FALSE(ready->has_value());
  EXPECT_FALSE(std::move(provider->consent)->Allow({"mic", ""}));
}

// Clarification 2: a page abort during a pending request or start.
TEST_F(MicrophoneBrokerTest, PageAbortEndsRequestOrPendingStart) {
  Bind();
  std::optional<ReadyResult> request;
  auto release = Request(document, &request);
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted}, provider->cancelled);

  std::optional<ReadyResult> start;
  release = Request(document, &start);
  EXPECT_TRUE(std::move(provider->consent)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->reply);
  release.RunAndReset(CaptureStopReason::kTrackStopped);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kPageAborted}, provider->endings);
  EXPECT_FALSE(provider->reply->Started(1, 8));
  EXPECT_TRUE(transport->registered.empty());
}

// v3 section 4, row 2 and clarifications 1 and 4.
TEST_F(MicrophoneBrokerTest, StartedKeepsChannelsAndAppliesCapacity) {
  Bind(2);
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  EXPECT_TRUE(std::move(provider->consent)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  EXPECT_EQ(2, provider->started.front().channels);
  EXPECT_FALSE(provider->reply->Started(1, 16));
  EXPECT_FALSE(provider->reply->Started(2, 65));
  tasks.RunUntilIdle();
  EXPECT_FALSE(ready);
  EXPECT_TRUE(provider->reply->Started(2, 16));
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready && ready->has_value());
  EXPECT_EQ(std::vector{2}, transport->channels);
  EXPECT_EQ(std::vector<size_t>{16}, transport->capacities);
}

TEST_F(MicrophoneBrokerTest, StartFailureReachesThePageAndEndsStartFailed) {
  Bind();
  for (auto failure : {CaptureStartFailure::kBusy,
                       CaptureStartFailure::kNotFound,
                       CaptureStartFailure::kNotAllowed,
                       CaptureStartFailure::kError}) {
    std::optional<ReadyResult> ready;
    auto release = Request(document, &ready);
    if (provider->consent) {
      EXPECT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
      tasks.RunUntilIdle();
    }
    EXPECT_TRUE(std::exchange(provider->reply, nullptr)->Fail(failure));
    tasks.RunUntilIdle();
    ASSERT_TRUE(ready);
    EXPECT_EQ(failure, ready->error());
    EXPECT_EQ(CaptureEndReason::kStartFailed, provider->endings.back());
  }
  EXPECT_EQ(4u, provider->endings.size());
  EXPECT_TRUE(transport->registered.empty());
  // A start failure doesn't revoke the grant.
  EXPECT_TRUE(broker->HasConsent(document, catalog_id));
}

// Note 2 of 2026-12-12: audio written before the page records is FULL, and
// the frames count as a gap on the next packet.
TEST_F(MicrophoneBrokerTest, WritesBeforeRecordingAreFullAndCountAsAGap) {
  Bind();
  CaptureRelease release;
  const auto endpoint = Live(&release);
  const float pcm[kAudioPacketFrames] = {};
  const auto time = base::TimeTicks::Now();
  EXPECT_EQ(AudioWriteResult::kFull,
            broker->WriteAudio(StreamId(), pcm, kAudioPacketFrames, time, 0));
  EXPECT_EQ(AudioWriteResult::kInvalid,
            broker->WriteAudio(StreamId(), nullptr, kAudioPacketFrames, time, 0));
  transport->StartRecording(endpoint);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(StreamId(), pcm, kAudioPacketFrames,
                               time + base::Milliseconds(10), 0));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, transport->packets.size());
  release.RunAndReset();
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kEnded,
            broker->WriteAudio(StreamId(), pcm, kAudioPacketFrames,
                               time + base::Milliseconds(20), 0));
}

// v3 section 4, row 6: End() revokes the document's grant for the device;
// a device error keeps it.
TEST_F(MicrophoneBrokerTest, EndRevokesTheGrantButDeviceErrorKeepsIt) {
  Bind();
  CaptureRelease release;
  Live(&release);
  EXPECT_TRUE(broker->DeviceError(StreamId()));
  tasks.RunUntilIdle();
  EXPECT_TRUE(broker->HasConsent(document, catalog_id));
  Live(&release);
  EXPECT_EQ(1u, provider->requests.size());
  EXPECT_TRUE(broker->EndStream(StreamId()));
  EXPECT_FALSE(broker->EndStream(StreamId()));
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector{CaptureEndReason::kDeviceError,
                         CaptureEndReason::kRevoked}),
            provider->endings);
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
  Live(&release);
  EXPECT_EQ(2u, provider->requests.size());
}

// Clarification 3: SetMuted reaches the utility at once (after Register,
// for a mute set before it), and writes while muted are dropped, not sent.
TEST_F(MicrophoneBrokerTest, SetMutedIsPushedAndMutedWritesAreDropped) {
  Bind();
  transport->delay_registration = true;
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  EXPECT_TRUE(std::move(provider->consent)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  const auto id = StreamId();
  EXPECT_TRUE(broker->SetMuted(id, true));
  EXPECT_TRUE(transport->mutes.empty());  // Not registered yet.
  EXPECT_TRUE(provider->reply->Started(1, 8));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, transport->registered.size());
  const auto endpoint = transport->registered.front();
  EXPECT_EQ((std::vector{std::pair{endpoint, true}}), transport->mutes);
  std::move(transport->registered_callback).Run(true);
  tasks.RunUntilIdle();
  transport->StartRecording(endpoint);
  const float pcm[kAudioPacketFrames] = {};
  const auto time = base::TimeTicks::Now();
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(id, pcm, kAudioPacketFrames, time, 0));
  tasks.RunUntilIdle();
  EXPECT_TRUE(transport->packets.empty());
  EXPECT_TRUE(broker->SetMuted(id, false));
  EXPECT_EQ((std::vector{std::pair{endpoint, true}, std::pair{endpoint, false}}),
            transport->mutes);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(id, pcm, kAudioPacketFrames,
                               time + base::Milliseconds(10), 0));
  tasks.RunUntilIdle();
  EXPECT_EQ(1u, transport->packets.size());
  release.RunAndReset();
  tasks.RunUntilIdle();
  EXPECT_FALSE(broker->SetMuted(id, true));
}

// v3 section 5: the binding's playout reference becomes the echo reference
// of its microphone streams, set before or during capture; null returns
// them to the native reference.
TEST_F(MicrophoneBrokerTest, PlayoutReferenceReachesTheBindingsStreams) {
  Bind();
  auto reference =
      PlayoutReference::Create(2, std::make_unique<NoReferenceTransport>());
  ASSERT_TRUE(reference);
  EXPECT_FALSE(broker->SetPlayoutReference(MicrophoneBroker::Binding::Create(),
                                           reference));
  ASSERT_TRUE(broker->SetPlayoutReference(binding, reference));
  CaptureRelease release;
  const auto endpoint = Live(&release);
  ASSERT_EQ(1u, transport->references.size());
  EXPECT_EQ(std::pair(endpoint, reference->id()), transport->references[0]);
  ASSERT_TRUE(broker->SetPlayoutReference(binding, nullptr));
  ASSERT_EQ(2u, transport->references.size());
  EXPECT_EQ(std::pair(endpoint, base::UnguessableToken()),
            transport->references[1]);
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  EXPECT_FALSE(broker->SetPlayoutReference(binding, reference));
  EXPECT_EQ(2u, transport->references.size());
}

// Decision 2026-12-13 (g): HasAnyGrant reflects only active grants for that
// exact document, returning false after revoke, stream End(), Unbind or
// document retirement.
TEST_F(MicrophoneBrokerTest, HasAnyGrantReflectsActiveDocumentGrantsOnly) {
  Bind();
  const auto other = view_owner->OpenDocument();
  EXPECT_FALSE(broker->HasAnyGrant(document));
  EXPECT_FALSE(broker->HasAnyGrant(other));
  ASSERT_TRUE(broker->Grant(document, catalog_id));
  EXPECT_TRUE(broker->HasAnyGrant(document));
  EXPECT_FALSE(broker->HasAnyGrant(other));

  broker->RevokeGrants(binding, document);
  EXPECT_FALSE(broker->HasAnyGrant(document));

  CaptureRelease release;
  Live(&release);
  ASSERT_TRUE(broker->HasAnyGrant(document));
  ASSERT_TRUE(broker->EndStream(StreamId()));
  tasks.RunUntilIdle();
  EXPECT_FALSE(broker->HasAnyGrant(document));

  ASSERT_TRUE(broker->Grant(document, catalog_id));
  EXPECT_TRUE(broker->HasAnyGrant(document));
  view_owner->RetireDocument(document);
  EXPECT_FALSE(broker->HasAnyGrant(document));

  ASSERT_TRUE(broker->Grant(other, catalog_id));
  EXPECT_TRUE(broker->HasAnyGrant(other));
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  EXPECT_FALSE(broker->HasAnyGrant(other));
}

TEST(MicrophoneCatalogVisibility, DetectsAddRemoveRenameAndReorder) {
  const MicrophoneBroker::Entry base[] = {
      {"cat-1", "USB Mic", 1},
      {"cat-2", "Desk Mic", 2},
  };
  const MicrophoneBroker::Entry renamed[] = {
      {"cat-1", "USB Mic Pro", 1},
      {"cat-2", "Desk Mic", 2},
  };
  const MicrophoneBroker::Entry reordered[] = {
      {"cat-2", "Desk Mic", 2},
      {"cat-1", "USB Mic", 1},
  };
  const MicrophoneBroker::Entry added[] = {
      {"cat-1", "USB Mic", 1},
      {"cat-2", "Desk Mic", 2},
      {"cat-3", "Boom Mic", 1},
  };
  EXPECT_FALSE(HasVisibleMicrophoneCatalogChanged({}, {}));
  EXPECT_FALSE(HasVisibleMicrophoneCatalogChanged(base, base));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged({}, base));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged(base, {}));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged(base, renamed));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged(base, reordered));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged(base, added));
  EXPECT_TRUE(HasVisibleMicrophoneCatalogChanged(added, base));
}

// Clarification 9: catalog observers fire on visible changes (add, remove,
// rename, reorder) and Unbind, after grants are updated, never on identical
// or rejected catalogs.
TEST_F(MicrophoneBrokerTest, ObserveCatalogChangedFiresOnlyOnVisibleChanges) {
  std::vector<std::vector<std::string>> observed_labels;
  std::vector<bool> observed_grant_state;
  auto sub = broker->ObserveCatalogChanged(base::BindRepeating(
      [](std::vector<std::vector<std::string>>* observed_labels,
         std::vector<bool>* observed_grant_state,
         MicrophoneBroker* broker_ptr,
         CaptureViewOwner::Document doc,
         const std::vector<MicrophoneBroker::Entry>& entries) {
        std::vector<std::string> labels;
        for (const auto& e : entries) {
          labels.push_back(e.label);
        }
        observed_labels->push_back(std::move(labels));
        observed_grant_state->push_back(broker_ptr->HasAnyGrant(doc));
      },
      base::Unretained(&observed_labels),
      base::Unretained(&observed_grant_state),
      base::Unretained(broker.get()), document));

  Bind();
  ASSERT_EQ(1u, observed_labels.size());
  EXPECT_EQ((std::vector<std::string>{"Microphone"}), observed_labels.back());

  // Identical list: no notification.
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "Microphone", 1}}));
  EXPECT_EQ(1u, observed_labels.size());

  // Rejected catalog: no notification.
  EXPECT_FALSE(
      broker->SetCatalog(binding, {{"mic", "A", 1}, {"mic", "B", 1}}));
  EXPECT_EQ(1u, observed_labels.size());

  // Grant "mic", then add "mic2" -> fires while grant remains live.
  ASSERT_TRUE(broker->Grant(document, catalog_id));
  EXPECT_TRUE(
      broker->SetCatalog(binding, {{"mic", "Microphone", 1}, {"mic2", "Second", 2}}));
  ASSERT_EQ(2u, observed_labels.size());
  EXPECT_EQ((std::vector<std::string>{"Microphone", "Second"}),
            observed_labels.back());
  EXPECT_TRUE(observed_grant_state.back());

  // Rename "mic2" label -> fires, keeping its catalog ID.
  const std::string mic2_id = broker->CatalogId("mic2");
  EXPECT_TRUE(broker->SetCatalog(
      binding, {{"mic", "Microphone", 1}, {"mic2", "Second Renamed", 2}}));
  ASSERT_EQ(3u, observed_labels.size());
  EXPECT_EQ((std::vector<std::string>{"Microphone", "Second Renamed"}),
            observed_labels.back());
  EXPECT_EQ(mic2_id, broker->CatalogId("mic2"));

  // Reorder -> fires.
  EXPECT_TRUE(broker->SetCatalog(
      binding, {{"mic2", "Second Renamed", 2}, {"mic", "Microphone", 1}}));
  ASSERT_EQ(4u, observed_labels.size());
  EXPECT_EQ((std::vector<std::string>{"Second Renamed", "Microphone"}),
            observed_labels.back());

  // Removing granted "mic" drops its grant BEFORE notifying.
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic2", "Second Renamed", 2}}));
  ASSERT_EQ(5u, observed_labels.size());
  EXPECT_EQ((std::vector<std::string>{"Second Renamed"}),
            observed_labels.back());
  EXPECT_FALSE(observed_grant_state.back());

  // Grant "mic2", then Unbind -> fires empty list after grants are cleared.
  ASSERT_TRUE(broker->Grant(document, broker->CatalogId("mic2")));
  broker->Unbind(binding);
  tasks.RunUntilIdle();
  ASSERT_EQ(6u, observed_labels.size());
  EXPECT_TRUE(observed_labels.back().empty());
  EXPECT_FALSE(observed_grant_state.back());
}

TEST_F(MicrophoneBrokerTest,
       DeviceErrorDuringRegistrationRetiresInsteadOfPublishing) {
  Bind();
  transport->delay_registration = true;
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  ASSERT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->reply->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(broker->DeviceError(StreamId()));
  EXPECT_FALSE(broker->DeviceError(StreamId()));
  std::move(transport->registered_callback).Run(true);
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready);
  EXPECT_FALSE(ready->has_value());
  EXPECT_EQ(std::vector{CaptureEndReason::kDeviceError}, provider->endings);
  EXPECT_EQ(transport->registered, transport->revoked);
}

TEST_F(MicrophoneBrokerTest,
       BindRechecksClosedAfterUnbindObserverClosesBroker) {
  Bind();
  auto sub = broker->ObserveUnbind(base::BindLambdaForTesting(
      [this](CaptureEndReason) { broker->Close(); }));
  auto replacement = std::make_shared<Provider>();
  EXPECT_TRUE(broker->Bind(replacement).is_empty());
  tasks.RunUntilIdle();
  EXPECT_EQ(1, std::ranges::count(provider->events, "unbound"));
  EXPECT_TRUE(replacement->events.empty());
}

TEST_F(MicrophoneBrokerTest, PartialPcmWriteBeforeRecordingIsFullAndCountsGap) {
  Bind();
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  ASSERT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->reply->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready && ready->has_value());
  const std::vector<float> half(240, 0.25f);
  const auto t0 = base::TimeTicks() + base::Seconds(2);
  EXPECT_EQ(AudioWriteResult::kFull,
            broker->WriteAudio(StreamId(), half.data(), half.size(), t0, 0));
  transport->StartRecording(**ready);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(StreamId(), half.data(), half.size(),
                               t0 + base::Milliseconds(5), 0));
  EXPECT_EQ(AudioWriteResult::kAccepted,
            broker->WriteAudio(StreamId(), half.data(), half.size(),
                               t0 + base::Milliseconds(10), 0));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, transport->pushed.size());
  EXPECT_EQ(t0 + base::Milliseconds(5), transport->pushed[0].first_sample);
  EXPECT_EQ(1u, transport->pushed[0].gap_count);
  EXPECT_EQ(base::Milliseconds(5), transport->pushed[0].gap_duration);
}

TEST_F(MicrophoneBrokerTest, PreRecordingPushAudioDropIsCountedAndCarriesGap) {
  Bind();
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  ASSERT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->reply->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready && ready->has_value());
  const auto t0 = base::TimeTicks() + base::Seconds(2);
  EXPECT_FALSE(broker->PushAudio(StreamId(),
                                 {std::vector<float>(480, 0.25f), t0, {}, 0}));
  transport->StartRecording(**ready);
  EXPECT_TRUE(broker->PushAudio(
      StreamId(),
      {std::vector<float>(480, 0.5f), t0 + base::Milliseconds(10), {}, 0}));
  ASSERT_EQ(1u, transport->pushed.size());
  EXPECT_EQ(1u, transport->pushed[0].gap_count);
  EXPECT_EQ(base::Milliseconds(10), transport->pushed[0].gap_duration);
  ASSERT_TRUE(broker->EndStream(StreamId()));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, provider->accounted_ingress.size());
  EXPECT_EQ(1u, provider->accounted_ingress[0].dropped_packets);
}

TEST_F(MicrophoneBrokerTest, InlineRegisterFailureSkipsMutedUpdateOnRetiredStream) {
  Bind();
  transport->fail_registration_inline = true;
  std::optional<ReadyResult> ready;
  auto release = Request(document, &ready);
  ASSERT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"mic", ""}));
  tasks.RunUntilIdle();
  ASSERT_TRUE(broker->SetMuted(StreamId(), true));
  ASSERT_TRUE(provider->reply->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  EXPECT_TRUE(transport->mutes.empty());
  EXPECT_EQ(std::vector{CaptureEndReason::kStartFailed}, provider->endings);
}

}  // namespace
}  // namespace alloy::capture
