// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_host.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <atomic>
#include <new>

#include "base/functional/bind.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/device_requests.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Endpoint = MicrophoneBroker::Endpoint;
using Terminal = guest::ViewReferee::CaptureTerminal;

class Utility final : public MicrophoneTransport {
 public:
  void Register(Endpoint, int, size_t, RecordingEvents events,
                base::OnceCallback<void(bool)> reply) override {
    recording = std::move(events);
    std::move(reply).Run(true);
  }
  bool Push(Endpoint, MicrophonePacket packet) override {
    auto gap = delivery.Begin({packet.gap_duration, packet.gap_count});
    gaps.push_back(gap);
    return true;
  }
  size_t FreeSlots(Endpoint) const override { return kDefaultAudioCapacity; }
  void Revoke(Endpoint) override {
    ++revokes;
    delivery.End(MicrophoneRecordingEnd::kStreamClosed);
  }
  MicrophoneIngressAccounting Accounting(Endpoint) const override {
    return delivery.Accounting();
  }

  RecordingEvents recording;
  MicrophonePacketDelivery delivery{base::Milliseconds(10), {}};
  std::vector<MicrophonePacketGap> gaps;
  int revokes = 0;
};

class GuestMicrophoneHostTest : public testing::Test {
 protected:
  void SetUp() override {
    referee = std::make_shared<guest::ViewReferee>(
        1, false, nullptr, [this](const Terminal& record) {
          terminals.push_back(record);
          if (after_terminal) after_terminal(record);
        });
    auto transport = std::make_unique<Utility>();
    utility = transport.get();
    view_owner = std::make_shared<CaptureViewOwner>(1, referee);
    broker = base::MakeRefCounted<MicrophoneBroker>(view_owner,
                                                  std::move(transport));
    GuestMicrophoneHost::Sinks sinks;
    sinks.audio = [this](uint64_t id, MicrophonePacket packet) {
      return broker->PushAudio(id, std::move(packet));
    };
    sinks.mute = [this](uint64_t id, bool muted) {
      return broker->SetMuted(id, muted);
    };
    sinks.stop = [this](uint64_t id) { return broker->EndStream(id); };
    sinks.device_error = [this](uint64_t id) { return broker->DeviceError(id); };
    sinks.protocol_fault = [this](uint64_t id) {
      return broker->ProtocolFault(id);
    };
    sinks.terminal = [referee = referee](const Terminal& record) {
      referee->ReceiveCaptureTerminal(record);
    };
    const GuestMicrophoneHost::Event event = [this](std::string op,
                                                    std::string payload) {
          if (op == kDeviceRequest) {
            const auto info = UnpackDeviceRequest(payload);
            if (!info) return false;
            EXPECT_EQ(std::vector<std::string>{"mic"}, info->microphones);
            request = info->owner;
          } else if (op == kMicrophoneStart) {
            const auto info = UnpackMicrophoneStart(payload);
            if (!info) return false;
            EXPECT_EQ("mic", info->device);
            EXPECT_EQ(1, info->channels);
            owner = info->owner;
          } else if (op == kMicrophoneEnd || op == kDeviceRequestEnded) {
            ++attempted_ends;
            if (!control_connected) return false;
          }
          return true;
        };
    forwarder = std::make_shared<GuestDeviceRequests>(event);
    host = std::make_shared<GuestMicrophoneHost>(
        std::make_shared<guest::media::SessionClock>(
            base::TimeTicks() + base::Microseconds(2000)),
        event, std::move(sinks), forwarder);
    requests = std::make_unique<DeviceRequests>(view_owner);
    requests->SetMicrophone(broker->GetWeakPtr());
    binding = broker->Bind(host);
    document = view_owner->OpenDocument();
    std::string devices, catalog;
    ASSERT_TRUE(guest::PackFields({"mic", "Microphone", "1"}, &devices));
    ASSERT_TRUE(guest::PackFields({"1", devices}, &catalog));
    ASSERT_TRUE(host->SetCatalog(*broker, binding, catalog));
    catalog_id = broker->Catalog().front().id;
  }

  void TearDown() override {
    broker->Close();
    tasks.RunUntilIdle();
  }

  void Request() {
    DeviceRequestInfo info;
    info.origin = "https://example.test";
    release = std::move(
        requests
            ->Request(document, std::move(info), {{catalog_id}, {}},
                     base::BindLambdaForTesting(
                         [this](base::expected<DeviceRequests::Granted,
                                               CaptureStartFailure> result) {
                           EXPECT_FALSE(ready);
                           if (result.has_value()) {
                             ready = result->microphone;
                           } else {
                             ready = base::unexpected(result.error());
                           }
                         }))
            .microphone);
    tasks.RunUntilIdle();
  }

  bool Consent(guest::Owner answered, std::string device = "mic") {
    std::string consent;
    const bool ok = PackDeviceConsent(answered, {device, ""}, &consent) &&
                    forwarder->Consent(consent);
    tasks.RunUntilIdle();
    return ok;
  }

  // The app's Started answer, with its ring.
  bool Map(const base::ScopedFD& fd, size_t capacity = kDefaultAudioCapacity) {
    std::string payload;
    const bool ok = PackDisplayAudioRing(owner, {1, capacity}, &payload) &&
                    host->MapRing(payload, fd);
    tasks.RunUntilIdle();
    return ok;
  }

  void Start() {
    Request();
    ASSERT_TRUE(Consent(request));
    ring = std::make_unique<GuestMicrophoneRing>(
        owner, guest::media::ClockSample{-1000, 2, 1});
    ASSERT_TRUE(ring->Configure(1, kDefaultAudioCapacity));
    ASSERT_TRUE(Map(ring->DuplicateRing()));
    ASSERT_TRUE(ready && ready->has_value());
    ASSERT_TRUE(utility->recording.started);
    std::move(utility->recording.started).Run();
  }

  bool Notify(GuestMicrophoneCredit credit) {
    std::string payload, receipt;
    return PackGuestMicrophoneCredit(credit, &payload) &&
           host->Samples(payload, &receipt);
  }

  MicrophonePacket Packet(int index, bool valid = true) {
    return {std::vector<float>(valid ? kMicrophonePacketFrames : 0, 0.25),
            base::TimeTicks() + base::Microseconds(1100 + index), {}, 0};
  }

  base::test::TaskEnvironment tasks;
  std::shared_ptr<guest::ViewReferee> referee;
  std::shared_ptr<CaptureViewOwner> view_owner;
  raw_ptr<Utility> utility;
  std::shared_ptr<GuestMicrophoneHost> host;
  scoped_refptr<MicrophoneBroker> broker;
  std::shared_ptr<GuestDeviceRequests> forwarder;
  std::unique_ptr<DeviceRequests> requests;
  MicrophoneBroker::Binding binding;
  MicrophoneBroker::Document document;
  std::string catalog_id;
  guest::Owner request{};
  guest::Owner owner{};
  CaptureRelease release;
  std::optional<base::expected<Endpoint, CaptureStartFailure>> ready;
  std::unique_ptr<GuestMicrophoneRing> ring;
  std::vector<Terminal> terminals;
  guest::ViewReferee::CaptureTerminalSink after_terminal;
  int attempted_ends = 0;
  bool control_connected = true;
};

TEST_F(GuestMicrophoneHostTest, StopSnapshotsInsideReentrantRefereeDelivery) {
  ASSERT_NO_FATAL_FAILURE(Start());
  EXPECT_FALSE(ring->Write(Packet(1, false)));
  auto first = ring->Write(Packet(2));
  ASSERT_TRUE(first);
  EXPECT_TRUE(Notify(*first));
  utility->delivery.Finish(false);
  auto second = ring->Write(Packet(3));
  ASSERT_TRUE(second);
  EXPECT_TRUE(Notify(*second));
  ASSERT_EQ(2u, utility->gaps.size());
  EXPECT_EQ(1u, utility->gaps[0].count);
  EXPECT_EQ(2u, utility->gaps[1].count);
  EXPECT_EQ(base::Milliseconds(20), utility->gaps[1].duration);
  EXPECT_FALSE(ring->Write(Packet(4, false)));
  ASSERT_TRUE(ring->Write(Packet(5)));  // Committed without sending a notice.
  EXPECT_FALSE(ring->Write(Packet(6, false)));  // Committed trailing gap.

  const auto outer = referee->Admit(
      {owner, 0, guest::ViewReferee::Kind::kTiming, 1}, [&](auto) {
        release.RunAndReset();
        EXPECT_EQ(1u, terminals.size());
        EXPECT_FALSE(ring->Write(Packet(7, false)));  // Too late to count.
        utility->delivery.Finish(false);  // Late AudioService result.
      });
  ASSERT_NE(0u, outer);
  ASSERT_TRUE(referee->Resolve(outer, guest::ViewReferee::Outcome::kDelivered));
  release.RunAndReset();
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, terminals.size());
  const auto& record = terminals.front();
  EXPECT_EQ(owner, record.owner);
  EXPECT_EQ(3u, record.app_packets);
  EXPECT_EQ(3u, record.app_gaps);
  EXPECT_EQ(1u, record.ingress_dropped_packets);
  EXPECT_FALSE(record.downstream_results_final);
  EXPECT_FALSE(record.accounting_incomplete);
  EXPECT_FALSE(record.accounting_invalid);
  EXPECT_EQ(1u, utility->delivery.Accounting().dropped_packets);
  EXPECT_EQ(2u, utility->gaps.size());  // Cleanup never delivers PCM.
  EXPECT_EQ(1, utility->revokes);
  EXPECT_EQ(2, attempted_ends);  // The request's admission, then the stream.
}

TEST_F(GuestMicrophoneHostTest, PendingConsentRetiresExactRequest) {
  Request();
  const auto stale = request;
  view_owner->RetireDocument(document);
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready);
  EXPECT_FALSE(ready->has_value());
  EXPECT_EQ(1, attempted_ends);
  EXPECT_FALSE(Consent(stale));
  EXPECT_TRUE(terminals.empty());  // No stream was started.
  document = view_owner->OpenDocument();
  ready.reset();
  Request();
  ASSERT_NE(stale, request);
  EXPECT_FALSE(Consent(stale));
  EXPECT_FALSE(ready);
  EXPECT_FALSE(Consent(request, "other"));  // Not a candidate: still pending.
  EXPECT_TRUE(Consent(request));
  ring = std::make_unique<GuestMicrophoneRing>(
      owner, guest::media::ClockSample{-1000, 2, 1});
  ASSERT_TRUE(ring->Configure(1, kDefaultAudioCapacity));
  EXPECT_TRUE(Map(ring->DuplicateRing()));
  ASSERT_TRUE(ready);
  EXPECT_TRUE(ready->has_value());
}

// The app's Started answer arrives with its ring; a Fail answers the start
// instead, and either one consumes it.
TEST_F(GuestMicrophoneHostTest, RingCarriesStartedAndFailAnswersOnce) {
  Request();
  ASSERT_TRUE(Consent(request));
  std::string fail;
  ASSERT_TRUE(PackCameraFail(owner, CaptureStartFailure::kBusy, &fail));
  EXPECT_TRUE(host->Fail(fail));
  EXPECT_FALSE(host->Fail(fail));
  tasks.RunUntilIdle();
  ASSERT_TRUE(ready);
  EXPECT_EQ(CaptureStartFailure::kBusy, ready->error());
  auto unused = std::make_unique<GuestMicrophoneRing>(
      owner, guest::media::ClockSample{-1000, 2, 1});
  ASSERT_TRUE(unused->Configure(1, kDefaultAudioCapacity));
  EXPECT_FALSE(Map(unused->DuplicateRing()));
  EXPECT_TRUE(terminals.empty());  // A failed start has no ring to account.
}

enum class Ending { kNavigate, kRevoke, kUnbind, kClose, kDisconnect };
class GuestMicrophoneEndingTest : public GuestMicrophoneHostTest,
                                  public testing::WithParamInterface<Ending> {};

TEST_P(GuestMicrophoneEndingTest, DeliversBeforeAdapterIsDroppedEvenWithoutIpc) {
  ASSERT_NO_FATAL_FAILURE(Start());
  EXPECT_FALSE(ring->Write(Packet(1, false)));
  auto received = ring->Write(Packet(2));
  ASSERT_TRUE(received);
  EXPECT_TRUE(Notify(*received));
  utility->delivery.Finish(true);
  EXPECT_FALSE(ring->Write(Packet(3, false)));
  const auto committed = ring->Write(Packet(4));
  ASSERT_TRUE(committed);
  after_terminal = [&](const Terminal&) { EXPECT_FALSE(Notify(*committed)); };

  switch (GetParam()) {
    case Ending::kNavigate: view_owner->RetireDocument(document); break;
    case Ending::kRevoke: broker->RevokeGrants(binding, document); break;
    case Ending::kUnbind: broker->Unbind(binding); break;
    case Ending::kDisconnect: control_connected = false; [[fallthrough]];
    case Ending::kClose: broker->Close(); break;
  }
  const bool incomplete = GetParam() == Ending::kClose ||
                          GetParam() == Ending::kDisconnect;
  // The terminal record was handed over synchronously, during teardown.
  ASSERT_EQ(1u, terminals.size());
  host.reset();
  release.RunAndReset();
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, terminals.size());
  EXPECT_EQ(owner, terminals.front().owner);
  EXPECT_EQ(incomplete ? 1u : 2u, terminals.front().app_packets);
  EXPECT_EQ(incomplete ? 1u : 2u, terminals.front().app_gaps);
  EXPECT_EQ(incomplete, terminals.front().accounting_incomplete);
  EXPECT_FALSE(terminals.front().accounting_invalid);
  EXPECT_TRUE(terminals.front().downstream_results_final);
  EXPECT_EQ(0u, terminals.front().ingress_dropped_packets);
  EXPECT_EQ(1u, utility->gaps.size());
  EXPECT_EQ(1, utility->revokes);
  EXPECT_EQ(2, attempted_ends);
}

INSTANTIATE_TEST_SUITE_P(EveryEnding, GuestMicrophoneEndingTest,
    testing::Values(Ending::kNavigate, Ending::kRevoke, Ending::kUnbind,
                    Ending::kClose, Ending::kDisconnect));

// The app's End() and a late device failure reach the broker by stream.
// The app's mute of a started stream reaches the broker; unknown or
// unstarted streams are refused.
TEST_F(GuestMicrophoneHostTest, MuteOfAStartedStreamReachesTheBroker) {
  Request();
  ASSERT_TRUE(Consent(request));
  std::string payload;
  ASSERT_TRUE(PackCameraMute(owner, true, &payload));
  EXPECT_FALSE(host->Mute(payload));  // No ring yet.
  ring = std::make_unique<GuestMicrophoneRing>(
      owner, guest::media::ClockSample{-1000, 2, 1});
  ASSERT_TRUE(ring->Configure(1, kDefaultAudioCapacity));
  ASSERT_TRUE(Map(ring->DuplicateRing()));
  EXPECT_TRUE(host->Mute(payload));
  ASSERT_TRUE(PackCameraMute(request, true, &payload));
  EXPECT_FALSE(host->Mute(payload));
}

TEST_F(GuestMicrophoneHostTest, AppStopAndDeviceErrorEndTheStream) {
  ASSERT_NO_FATAL_FAILURE(Start());
  std::string payload;
  ASSERT_TRUE(PackDisplayOwner(owner, &payload));
  EXPECT_TRUE(host->Stop(payload));
  EXPECT_FALSE(host->Stop(payload));
  EXPECT_FALSE(host->DeviceError(payload));
  tasks.RunUntilIdle();
  EXPECT_EQ(1u, terminals.size());
  EXPECT_FALSE(broker->HasConsent(document, catalog_id));
}

TEST_F(GuestMicrophoneHostTest, NonMonotonicWatermarkRetiresAndMarksInvalid) {
  Request();
  ASSERT_TRUE(Consent(request));
  ring = std::make_unique<GuestMicrophoneRing>(
      owner, guest::media::ClockSample{-1000, 2, 1});
  ASSERT_TRUE(ring->Configure(1, kDefaultAudioCapacity));
  struct stat stat;
  ASSERT_EQ(0, fstat(ring->DuplicateRing().get(), &stat));
  const base::ScopedFD fd(memfd_create("test-header", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(fd.is_valid());
  ASSERT_EQ(0, ftruncate(fd.get(), stat.st_size));
  void* map = mmap(nullptr, stat.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
  ASSERT_NE(MAP_FAILED, map);
  auto* header = new (map) std::atomic<uint64_t>{0};
  EXPECT_EQ(0, fcntl(fd.get(), F_ADD_SEALS,
                    F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE | F_SEAL_SEAL));
  EXPECT_TRUE(Map(fd));
  std::move(utility->recording.started).Run();
  header->store(2, std::memory_order_release);
  EXPECT_FALSE(Notify({owner, 1}));  // No packet, but observes the watermark.
  header->store(1, std::memory_order_release);
  EXPECT_FALSE(Notify({owner, 1}));
  EXPECT_EQ(0, munmap(map, stat.st_size));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, terminals.size());
  EXPECT_TRUE(terminals.front().accounting_invalid);
  EXPECT_FALSE(terminals.front().accounting_incomplete);
  EXPECT_EQ(0u, terminals.front().app_gaps);
  EXPECT_EQ(1, utility->revokes);
  EXPECT_EQ(2, attempted_ends);
}

}  // namespace
}  // namespace alloy::capture
