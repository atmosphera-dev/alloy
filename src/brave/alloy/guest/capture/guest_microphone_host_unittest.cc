// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_host.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <atomic>
#include <new>

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

using Endpoint = MicrophoneBroker::Endpoint;
using Result = MicrophoneBroker::Result;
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
    host = std::make_shared<GuestMicrophoneHost>(
        std::make_shared<guest::media::SessionClock>(
            base::TimeTicks() + base::Microseconds(2000)),
        [this](std::string op, std::string payload) {
          if (op == kMicrophoneConsent) {
            std::vector<std::string> fields;
            const auto request = UnpackCaptureControl(payload, 2, &fields);
            if (!request) return false;
            owner = *request;
          } else if (op == kMicrophoneStop) {
            ++attempted_stops;
            if (!control_connected) return false;
          }
          return true;
        },
        [referee = referee](const Terminal& record) {
          referee->ReceiveCaptureTerminal(record);
        });
    binding = broker->Bind(host);
    document = view_owner->OpenDocument();
    std::string devices, catalog;
    ASSERT_TRUE(guest::PackFields({"mic", "Microphone", "1"}, &devices));
    ASSERT_TRUE(guest::PackFields({"1", devices}, &catalog));
    ASSERT_TRUE(host->SetCatalog(*broker, binding, catalog));
    catalog_id = broker->Catalog().front().id;
  }

  void TearDown() override { broker->Close(); }

  void Request() {
    broker->Request(document, "https://example.test", catalog_id,
                    base::BindOnce(&GuestMicrophoneHostTest::OnReady,
                                   base::Unretained(this)));
  }

  void OnReady(Result result, Endpoint ep) {
    EXPECT_FALSE(ready);
    ready = result;
    endpoint = ep;
  }

  bool Consent() {
    std::string consent;
    return PackCaptureControl(owner, {"1"}, &consent) &&
           host->Consent(consent);
  }

  void Start() {
    Request();
    ASSERT_TRUE(Consent());
    ASSERT_EQ(Result::kAllowed, ready);
    ASSERT_TRUE(utility->recording.started);
    std::move(utility->recording.started).Run();
    ring = std::make_unique<GuestMicrophoneRing>(
        owner, guest::media::ClockSample{-1000, 2, 1});
    ASSERT_TRUE(ring->Configure(1, kDefaultAudioCapacity));
  }

  bool Map(const base::ScopedFD& fd) {
    std::string payload;
    return PackCaptureControl(owner, {}, &payload) &&
           host->MapRing(payload, fd);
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

  std::shared_ptr<guest::ViewReferee> referee;
  std::shared_ptr<CaptureViewOwner> view_owner;
  raw_ptr<Utility> utility;
  std::shared_ptr<GuestMicrophoneHost> host;
  scoped_refptr<MicrophoneBroker> broker;
  MicrophoneBroker::Binding binding;
  MicrophoneBroker::Document document;
  std::string catalog_id;
  guest::Owner owner{};
  std::optional<Result> ready;
  Endpoint endpoint;
  std::unique_ptr<GuestMicrophoneRing> ring;
  std::vector<Terminal> terminals;
  guest::ViewReferee::CaptureTerminalSink after_terminal;
  int attempted_stops = 0;
  bool control_connected = true;
};

TEST_F(GuestMicrophoneHostTest, StopSnapshotsInsideReentrantRefereeDelivery) {
  ASSERT_NO_FATAL_FAILURE(Start());
  ASSERT_TRUE(Map(ring->DuplicateRing()));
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
        broker->Stop(endpoint);
        EXPECT_EQ(1u, terminals.size());
        EXPECT_FALSE(ring->Write(Packet(7, false)));  // Too late to count.
        utility->delivery.Finish(false);  // Late AudioService result.
      });
  ASSERT_NE(0u, outer);
  ASSERT_TRUE(referee->Resolve(outer, guest::ViewReferee::Outcome::kDelivered));
  broker->Stop(endpoint);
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
  EXPECT_EQ(1, attempted_stops);
}

TEST_F(GuestMicrophoneHostTest, PendingConsentRetiresExactRequest) {
  Request();
  const auto stale = owner;
  view_owner->RetireDocument(document);
  EXPECT_EQ(Result::kRetired, ready);
  EXPECT_EQ(1, attempted_stops);
  EXPECT_FALSE(Consent());
  EXPECT_TRUE(terminals.empty());  // No stream was started.
  document = view_owner->OpenDocument();
  ready.reset();
  Request();
  ASSERT_NE(stale, owner);
  std::string old_consent;
  ASSERT_TRUE(PackCaptureControl(stale, {"1"}, &old_consent));
  EXPECT_FALSE(host->Consent(old_consent));
  EXPECT_FALSE(ready);
  EXPECT_TRUE(Consent());
  EXPECT_EQ(Result::kAllowed, ready);
}

enum class Ending { kNavigate, kRevoke, kUnbind, kClose, kDisconnect };
class GuestMicrophoneEndingTest : public GuestMicrophoneHostTest,
                                  public testing::WithParamInterface<Ending> {};

TEST_P(GuestMicrophoneEndingTest, DeliversBeforeAdapterIsDroppedEvenWithoutIpc) {
  ASSERT_NO_FATAL_FAILURE(Start());
  ASSERT_TRUE(Map(ring->DuplicateRing()));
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
    case Ending::kRevoke: broker->Revoke(binding, document, "mic"); break;
    case Ending::kUnbind: broker->Unbind(binding); break;
    case Ending::kDisconnect: control_connected = false; [[fallthrough]];
    case Ending::kClose: broker->Close(); break;
  }
  const bool incomplete = GetParam() == Ending::kClose ||
                          GetParam() == Ending::kDisconnect;
  host.reset();
  broker->Stop(endpoint);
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
  EXPECT_EQ(1, attempted_stops);
}

INSTANTIATE_TEST_SUITE_P(EveryEnding, GuestMicrophoneEndingTest,
    testing::Values(Ending::kNavigate, Ending::kRevoke, Ending::kUnbind,
                    Ending::kClose, Ending::kDisconnect));

TEST_F(GuestMicrophoneHostTest, NonMonotonicWatermarkRetiresAndMarksInvalid) {
  ASSERT_NO_FATAL_FAILURE(Start());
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
  header->store(2, std::memory_order_release);
  EXPECT_FALSE(Notify({owner, 1}));  // No packet, but observes the watermark.
  header->store(1, std::memory_order_release);
  EXPECT_FALSE(Notify({owner, 1}));
  EXPECT_EQ(0, munmap(map, stat.st_size));
  ASSERT_EQ(1u, terminals.size());
  EXPECT_TRUE(terminals.front().accounting_invalid);
  EXPECT_FALSE(terminals.front().accounting_incomplete);
  EXPECT_EQ(0u, terminals.front().app_gaps);
  EXPECT_EQ(1, utility->revokes);
  EXPECT_EQ(1, attempted_stops);
}

}  // namespace
}  // namespace alloy::capture
