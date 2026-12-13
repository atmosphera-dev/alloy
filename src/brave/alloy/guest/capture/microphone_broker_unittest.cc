// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/microphone_broker.h"

#include <optional>
#include <utility>

#include "base/functional/bind.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Endpoint = MicrophoneBroker::Endpoint;
using Result = MicrophoneBroker::Result;
using Document = MicrophoneBroker::Document;

class Provider final : public MicrophoneProvider {
 public:
  void RequestConsent(guest::Owner owner,
                      std::string origin,
                      std::string device,
                      base::OnceCallback<void(bool)> reply) override {
    EXPECT_FALSE(consent);
    EXPECT_EQ(origin, "https://example.test");
    EXPECT_EQ(device, "mic");
    consent = std::move(reply);
    requests.push_back(owner);
  }

  void Start(guest::Owner owner,
             std::string device,
             MicrophoneSamples samples) override {
    EXPECT_EQ(device, "mic");
    started.push_back(owner);
    sink = std::move(samples);
  }

  void Stop(guest::Owner owner) override { stopped.push_back(owner); }

  void Retire(guest::Owner owner,
              bool was_started,
              bool,
              MicrophoneIngressAccounting,
              CaptureStopReason reason) override {
    if (was_started) {
      Stop(owner);
      end_reasons.push_back(reason);
    }
  }

  base::OnceCallback<void(bool)> consent;
  MicrophoneSamples sink;
  std::vector<guest::Owner> requests;
  std::vector<guest::Owner> started;
  std::vector<guest::Owner> stopped;
  std::vector<CaptureStopReason> end_reasons;
};

class Transport final : public MicrophoneTransport {
 public:
  void Register(Endpoint endpoint,
                int channels,
                size_t capacity,
                RecordingEvents events,
                base::OnceCallback<void(bool)> reply) override {
    EXPECT_EQ(channels, 1);
    EXPECT_EQ(capacity, kDefaultAudioCapacity);
    registered.push_back(endpoint);
    recording.insert_or_assign(endpoint, std::move(events));
    if (delay_registration) {
      registered_callback = std::move(reply);
    } else {
      std::move(reply).Run(true);
    }
  }

  // The broker owns authority, not audio formatting; the native adapter tests
  // cover actual packet shape and time validation.
  bool Push(Endpoint endpoint, MicrophonePacket packet) override {
    packets.push_back({endpoint, packet.first_sample});
    return true;
  }
  size_t FreeSlots(Endpoint) const override { return kDefaultAudioCapacity; }

  void Revoke(Endpoint endpoint) override {
    recording.erase(endpoint);
    revoked.push_back(endpoint);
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
  base::OnceCallback<void(bool)> registered_callback;
  std::vector<Endpoint> registered;
  std::vector<Endpoint> revoked;
  std::map<Endpoint, RecordingEvents> recording;
  std::vector<std::pair<Endpoint, base::TimeTicks>> packets;
};

class MicrophoneBrokerTest : public testing::Test {
 protected:
  using Receipt = std::optional<std::pair<Result, Endpoint>>;

  void SetUp() override {
    auto utility = std::make_unique<Transport>();
    transport = utility.get();
    broker = base::MakeRefCounted<MicrophoneBroker>(
        view_owner, std::move(utility));
    document = view_owner->OpenDocument();
  }

  void TearDown() override { broker->Close(); }

  void Bind() {
    binding = broker->Bind(provider);
    ASSERT_TRUE(broker->SetCatalog(binding, {{"mic", "Microphone", 1}}));
    catalog_id = broker->Catalog().front().id;
    EXPECT_NE(catalog_id, "mic");
  }

  void Request(Document doc, Receipt* receipt) {
    broker->Request(doc, "https://example.test", catalog_id,
                    base::BindOnce(
                        [](Receipt* receipt, Result result, Endpoint endpoint) {
                          EXPECT_FALSE(*receipt);
                          receipt->emplace(result, endpoint);
                        },
                        receipt));
  }

  scoped_refptr<MicrophoneBroker> broker;
  const std::shared_ptr<guest::ViewReferee> referee =
      std::make_shared<guest::ViewReferee>(1);
  const std::shared_ptr<CaptureViewOwner> view_owner =
      std::make_shared<CaptureViewOwner>(1, referee);
  std::shared_ptr<Provider> provider = std::make_shared<Provider>();
  raw_ptr<Transport> transport;
  Document document = 0;
  MicrophoneBroker::Binding binding;
  std::string catalog_id;
};

TEST_F(MicrophoneBrokerTest, RecordingEndUsesFirstReasonOrDeviceError) {
  Bind();
  const std::vector reasons = {CaptureStopReason::kTrackStopped,
                               CaptureStopReason::kDocumentEnded,
                               CaptureStopReason::kDeviceError};
  for (auto reason : reasons) {
    Receipt receipt;
    Request(document, &receipt);
    if (provider->consent) {
      std::move(provider->consent).Run(true);
    }
    ASSERT_TRUE(receipt);
    ASSERT_EQ(Result::kAllowed, receipt->first);
    const auto endpoint = receipt->second;
    transport->StartRecording(endpoint);
    const auto previous_ends = provider->end_reasons.size();
    if (reason != CaptureStopReason::kDeviceError) {
      broker->RecordStop(endpoint, reason);
      broker->RecordStop(endpoint, CaptureStopReason::kDeviceError);
      EXPECT_EQ(previous_ends, provider->end_reasons.size());
    }
    transport->EndRecording(endpoint);
    broker->Stop(endpoint);
    ASSERT_EQ(previous_ends + 1, provider->end_reasons.size());
    EXPECT_EQ(reason, provider->end_reasons.back());
  }
  EXPECT_EQ(reasons, provider->end_reasons);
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

// Decision (e): the renderer's input stream closed without a page reason, so
// the renderer side went away. That is a document end, not a device error.
TEST_F(MicrophoneBrokerTest, StreamClosedWithoutPageReasonEndsDocument) {
  Bind();
  Receipt receipt;
  Request(document, &receipt);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(receipt && receipt->first == Result::kAllowed);
  transport->StartRecording(receipt->second);
  transport->EndRecording(receipt->second, MicrophoneRecordingEnd::kStreamClosed);
  broker->ReleaseEndpoint(receipt->second, CaptureStopReason::kTrackStopped);
  EXPECT_EQ(std::vector{CaptureStopReason::kDocumentEnded},
            provider->end_reasons);
}

// Decision (e): the UI request was torn down without a page reason (a killed
// renderer). The session ends at once as a document end; a later stream or
// service end doesn't add a second ending.
TEST_F(MicrophoneBrokerTest, ReleaseWithoutPageReasonEndsDocumentAtOnce) {
  Bind();
  Receipt receipt;
  Request(document, &receipt);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(receipt && receipt->first == Result::kAllowed);
  transport->StartRecording(receipt->second);
  auto ended = std::move(transport->recording.at(receipt->second).ended);
  broker->ReleaseEndpoint(receipt->second, CaptureStopReason::kUnspecified);
  EXPECT_EQ(std::vector{receipt->second}, transport->revoked);
  std::move(ended).Run(MicrophoneRecordingEnd::kServiceLost);
  EXPECT_EQ(std::vector{CaptureStopReason::kDocumentEnded},
            provider->end_reasons);
}

// A page reason is recorded first; the ticket retires when the stream ends.
TEST_F(MicrophoneBrokerTest, ReleaseWithPageReasonWaitsForStreamEnd) {
  Bind();
  Receipt receipt;
  Request(document, &receipt);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(receipt && receipt->first == Result::kAllowed);
  transport->StartRecording(receipt->second);
  broker->ReleaseEndpoint(receipt->second, CaptureStopReason::kTrackStopped);
  EXPECT_TRUE(provider->end_reasons.empty());
  EXPECT_TRUE(transport->revoked.empty());
  transport->EndRecording(receipt->second, MicrophoneRecordingEnd::kServiceLost);
  EXPECT_EQ(std::vector{CaptureStopReason::kTrackStopped},
            provider->end_reasons);
}

TEST_F(MicrophoneBrokerTest, ViewCloseEndsLiveSessionOnceWithViewClosed) {
  Bind();
  Receipt receipt;
  Request(document, &receipt);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(receipt);
  ASSERT_EQ(Result::kAllowed, receipt->first);
  transport->StartRecording(receipt->second);

  view_owner->CloseView();
  view_owner->RetireDocument(document);
  broker->RecordStop(receipt->second, CaptureStopReason::kDocumentEnded);
  broker->Stop(receipt->second);

  EXPECT_EQ(std::vector{receipt->second}, transport->revoked);
  EXPECT_EQ(std::vector{CaptureStopReason::kViewClosed}, provider->end_reasons);
}

TEST_F(MicrophoneBrokerTest, CaptureKindsShareDocumentWithoutTicketCollision) {
  Bind();
  Receipt mic;
  Request(document, &mic);
  ASSERT_TRUE(provider->consent);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(mic);
  ASSERT_EQ(Result::kAllowed, mic->first);
  transport->StartRecording(mic->second);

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
  const std::set<uint64_t> generations{provider->started.front().generation,
                                       video->owner.generation,
                                       display_video->owner.generation,
                                       display_audio->owner.generation};
  EXPECT_EQ(4u, generations.size());
  EXPECT_EQ(provider->started.front().document, video->owner.document);
  EXPECT_EQ(video->owner.document, display_video->owner.document);
  EXPECT_EQ(video->owner.document, display_audio->owner.document);

  view_owner->RetireDocument(document);
  view_owner->RetireDocument(document);
  EXPECT_EQ(1, video_ends);
  EXPECT_EQ(2, display_ends);
  EXPECT_EQ(provider->started, provider->stopped);
  EXPECT_EQ(1u, provider->stopped.size());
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
  Receipt no_provider;
  Request(document, &no_provider);
  ASSERT_TRUE(no_provider);
  EXPECT_EQ(no_provider->first, Result::kUnavailable);
  EXPECT_TRUE(broker->Catalog().empty());

  Bind();
  Receipt denied;
  Request(document, &denied);
  EXPECT_FALSE(denied);
  std::move(provider->consent).Run(false);
  ASSERT_TRUE(denied);
  EXPECT_EQ(denied->first, Result::kDenied);
  EXPECT_TRUE(transport->registered.empty());
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
}

TEST_F(MicrophoneBrokerTest, StopRetainsConsentButNotTicketOrSampleAuthority) {
  Bind();
  Receipt first;
  Request(document, &first);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(first);
  ASSERT_EQ(first->first, Result::kAllowed);
  EXPECT_TRUE(provider->started.empty());
  transport->StartRecording(first->second);
  auto first_sink = provider->sink;
  const auto time = base::TimeTicks::Now();
  EXPECT_TRUE(first_sink.Run({{}, time, {}, 0}));
  transport->EndRecording(first->second);
  broker->Stop(first->second);
  EXPECT_FALSE(first_sink.Run({{}, time, {}, 0}));

  Receipt second;
  Request(document, &second);
  ASSERT_TRUE(second);
  EXPECT_EQ(second->first, Result::kAllowed);
  EXPECT_EQ(provider->requests.size(), 1u);
  EXPECT_NE(first->second, second->second);
  transport->StartRecording(second->second);
  ASSERT_EQ(provider->started.size(), 2u);
  EXPECT_NE(provider->started[0].request, provider->started[1].request);
  EXPECT_NE(provider->started[0].generation, provider->started[1].generation);
  EXPECT_EQ(provider->stopped, std::vector{provider->started[0]});
  const auto next = time + base::Milliseconds(10);
  EXPECT_TRUE(provider->sink.Run({{}, next, {}, 0}));
  EXPECT_EQ(transport->packets,
            (std::vector{std::pair{first->second, time},
                         std::pair{second->second, next}}));
  broker->Close();
  EXPECT_EQ(provider->stopped, provider->started);
  EXPECT_EQ(transport->revoked, transport->registered);
}

TEST_F(MicrophoneBrokerTest, StaleDocumentConsentCannotCrossNavigation) {
  Bind();
  Receipt stale;
  Request(document, &stale);
  view_owner->RetireDocument(document);
  ASSERT_TRUE(stale);
  EXPECT_EQ(stale->first, Result::kRetired);
  std::move(provider->consent).Run(true);
  EXPECT_TRUE(transport->registered.empty());

  const auto replacement = view_owner->OpenDocument();
  Receipt live;
  Request(replacement, &live);
  ASSERT_TRUE(provider->consent);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(live);
  EXPECT_EQ(live->first, Result::kAllowed);
  view_owner->RetireDocument(replacement);
  EXPECT_EQ(transport->revoked, std::vector{live->second});
  EXPECT_FALSE(broker->HasConsent(replacement, catalog_id));
}

TEST_F(MicrophoneBrokerTest, CatalogRemovalAndBindingReplacementRetireGrants) {
  Bind();
  const auto initial_id = catalog_id;
  Receipt first;
  Request(document, &first);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(first);
  EXPECT_TRUE(broker->HasConsent(document, initial_id));
  broker->Start(first->second);
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "New label", 1}}));
  EXPECT_EQ(broker->Catalog().front().id, initial_id);
  EXPECT_TRUE(broker->SetCatalog(binding, {}));
  EXPECT_FALSE(broker->HasConsent(document, initial_id));
  EXPECT_EQ(provider->stopped.size(), 1u);
  EXPECT_TRUE(broker->SetCatalog(binding, {{"mic", "New label", 1}}));
  catalog_id = broker->Catalog().front().id;
  EXPECT_NE(catalog_id, initial_id);

  Receipt second;
  Request(document, &second);
  ASSERT_TRUE(provider->consent);
  std::move(provider->consent).Run(true);
  ASSERT_TRUE(second);
  EXPECT_TRUE(broker->HasConsent(document, catalog_id));
  const auto retired_binding = binding;
  const auto retired_id = catalog_id;
  Bind();
  EXPECT_NE(catalog_id, retired_id);
  EXPECT_FALSE(broker->HasConsent(document, retired_id));
  EXPECT_FALSE(broker->SetCatalog(retired_binding, {}));
  broker->Unbind(binding);
  EXPECT_TRUE(broker->Catalog().empty());
  EXPECT_EQ(transport->revoked, (std::vector{first->second, second->second}));
}

TEST_F(MicrophoneBrokerTest, RevokeWhileRegisteringDoesNotResurrectEndpoint) {
  Bind();
  transport->delay_registration = true;
  Receipt revoked;
  Request(document, &revoked);
  std::move(provider->consent).Run(true);
  EXPECT_FALSE(revoked);
  broker->Revoke(binding, document, "mic");
  ASSERT_TRUE(revoked);
  EXPECT_EQ(revoked->first, Result::kRetired);
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
  EXPECT_EQ(transport->revoked, transport->registered);
  std::move(transport->registered_callback).Run(true);
  broker->Start(transport->registered.front());
  EXPECT_TRUE(provider->started.empty());
}

}  // namespace
}  // namespace alloy::capture
