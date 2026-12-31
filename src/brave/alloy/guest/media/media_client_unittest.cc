// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/media_client.h"

#include <chrono>
#include <fcntl.h>
#include <future>
#include <optional>
#include <utility>

#include "brave/alloy/guest/media/pcm_ring.h"
#include "media/base/channel_layout.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::media {
namespace {
constexpr Owner kOwner{1, 2, 3, 4};
constexpr auto kLayout = ::media::CHANNEL_LAYOUT_MONO;

class PacketHandler final : public AlloyGuestMediaHandler {
 public:
  void OnAudioPacket(CefRefPtr<AlloyGuestAudioPacket> packet) override {
    retained.set_value(std::move(packet));
    if (finish_callback.valid()) finish_callback.wait();
  }
  void OnClockSample(int64_t, uint64_t, uint64_t) override {}
  void OnStreamState(const CefString&, uint64_t) override { state.set_value(); }
  void OnUnavailable() override { ++unavailable; }
  void OnClosed() override {}
  std::promise<CefRefPtr<AlloyGuestAudioPacket>> retained;
  std::shared_future<void> finish_callback;
  std::promise<void> state;
  int unavailable = 0;
 private:
  IMPLEMENT_REFCOUNTING(PacketHandler);
};

struct ClientFixture {
  ~ClientFixture() {
    ResumePacketCallback();
    if (sink) { sink->Retire(); sink->Wait(); }
  }

  void PausePacketCallback(PacketHandler& handler) {
    callback_gate.emplace();
    handler.finish_callback = callback_gate->get_future().share();
  }

  void ResumePacketCallback() {
    if (!callback_gate) return;
    callback_gate->set_value();
    callback_gate.reset();
  }

  bool WaitForCreditRelease() {
    ResumePacketCallback();
    return credit_released.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready;
  }

  bool Start(CefRefPtr<PacketHandler> handler) {
    ExtensionEndpoint endpoint;
    endpoint.attach = [this](Feature feature, std::shared_ptr<ExtensionSink> attached) {
      EXPECT_EQ(Feature::kMedia, feature);
      sink = std::move(attached);
      sink->OwnerChanged(kOwner);
      return true;
    };
    endpoint.call = [this](Feature, std::string operation, std::string, ExtensionCompletion completion) {
      EXPECT_EQ("start", operation);
      start_completion = std::move(completion);
      return true;
    };
    endpoint.release = [this](Feature feature, Owner owner, std::string token) {
      EXPECT_EQ(Feature::kMedia, feature);
      EXPECT_EQ(kOwner, owner);
      uint64_t id = 0;
      const bool released = ParseUnsigned(token, &id) && ring.Release(owner, id);
      if (released && id == awaited_credit) credit_released.set_value();
      return released;
    };
    client = MakeClient(std::move(endpoint));
    return client->Start(handler, 48000, kLayout, 2, 2, 16);
  }

  void Resource(const PcmInfo& info, const std::string& description) {
    std::string packet;
    ASSERT_TRUE(PackExtension({Feature::kMedia, info.token, "pcm", description}, &packet));
    stream::Resource resource;
    resource.envelope = {Message::kExtensionResource, {}, 0, kOwner, std::move(packet)};
    resource.handles.emplace_back(fcntl(ring.Handle(info.token), F_DUPFD_CLOEXEC, 0));
    ASSERT_TRUE(resource.handles.back().is_valid());
    sink->Resource(std::move(resource));
  }

  PcmRing ring;
  std::shared_ptr<ExtensionSink> sink;
  CefRefPtr<AlloyGuestMedia> client;
  ExtensionCompletion start_completion;
  std::optional<std::promise<void>> callback_gate;
  uint64_t awaited_credit = 0;
  std::promise<void> credit_released;
};

TEST(GuestPcmClient, CancelledStartNotifiesLiveClientButNotRetiredClient) {
  ClientFixture f;
  CefRefPtr<PacketHandler> handler = new PacketHandler;
  ASSERT_TRUE(f.Start(handler));
  auto state = handler->state.get_future();
  f.start_completion(ProviderResult::kCancelled, 0, {});
  std::string payload;
  ASSERT_TRUE(PackFields({"stopped", "0", "0"}, &payload));
  f.sink->Event(kOwner, "state", std::move(payload));
  ASSERT_EQ(std::future_status::ready, state.wait_for(std::chrono::seconds(3)));
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(1, handler->unavailable);

  ClientFixture retired;
  CefRefPtr<PacketHandler> retired_handler = new PacketHandler;
  ASSERT_TRUE(retired.Start(retired_handler));
  retired.sink->Retire();
  retired.start_completion(ProviderResult::kCancelled, 0, {});
  retired.sink->Wait();
  EXPECT_EQ(0, retired_handler->unavailable);
}

TEST(GuestPcmClient, ReturnsUntrackedLateCreditButNotDuplicateOfRetainedPacket) {
  ClientFixture f;
  ASSERT_TRUE(f.ring.Configure(2, 16, 48000, kLayout, 1, 2));
  float samples[] = {0.25f, 0.5f};
  const float* channels[] = {samples};
  ASSERT_TRUE(f.ring.Capture(kOwner, channels, 2, 1, 0, 0));
  ASSERT_TRUE(f.ring.Capture(kOwner, channels, 2, 2, 0, 0));
  auto late = f.ring.Take(), retained = f.ring.Take();
  ASSERT_TRUE(late && retained && late->token < retained->token);
  std::string late_description, retained_description;
  ASSERT_TRUE(PackPcm(*late, &late_description));
  ASSERT_TRUE(PackPcm(*retained, &retained_description));
  CefRefPtr<PacketHandler> handler = new PacketHandler;
  f.PausePacketCallback(*handler);
  f.awaited_credit = retained->token;
  auto result = handler->retained.get_future();
  ASSERT_TRUE(f.Start(handler));
  f.Resource(*retained, retained_description);
  f.sink->Event(kOwner, "pcm", retained_description);
  ASSERT_EQ(std::future_status::ready, result.wait_for(std::chrono::seconds(3)));
  auto packet = result.get();
  ASSERT_TRUE(packet);
  EXPECT_EQ(retained->sequence, packet->GetSequence());

  f.Resource(*retained, retained_description);
  f.sink->Event(kOwner, "pcm", retained_description);
  EXPECT_GE(f.ring.Handle(retained->token), 0) << "duplicate returned a live credit";
  f.Resource(*late, late_description);
  f.sink->Event(kOwner, "pcm", late_description);
  EXPECT_LT(f.ring.Handle(late->token), 0) << "late token stranded its producer slot";
  EXPECT_GE(f.ring.Handle(retained->token), 0);
  EXPECT_TRUE(f.ring.Capture(kOwner, channels, 2, 3, 0, 0));
  packet = nullptr;
  ASSERT_TRUE(f.WaitForCreditRelease());
  EXPECT_LT(f.ring.Handle(retained->token), 0);
  f.sink->Retire();
  f.sink->Wait();
  EXPECT_EQ(0, handler->unavailable);
}
}  // namespace
}  // namespace alloy::guest::media
