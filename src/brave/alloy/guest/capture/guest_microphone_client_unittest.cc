// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_microphone_client.h"

#include <utility>

#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/capture/native_audio_input.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {
using guest::Feature;
using guest::Owner;
using guest::ProviderResult;
constexpr Owner kOuter{1, 1, 0, 1};
constexpr Owner kOwner{2, 3, 4, 5};
constexpr Owner kWrong{2, 3, 4, 6};

class Provider final : public MicrophoneProvider {
 public:
  void RequestConsent(Owner owner, std::string origin, std::string device,
                      base::OnceCallback<void(bool)> reply) override {
    EXPECT_EQ(kOwner, owner);
    EXPECT_EQ("https://example.test", origin);
    EXPECT_EQ("tone", device);
    consent = std::move(reply);
  }
  void Start(Owner owner, std::string device, MicrophoneSamples send) override {
    EXPECT_EQ(kOwner, owner);
    EXPECT_EQ("tone", device);
    samples = std::move(send);
  }
  void Stop(Owner owner) override {
    EXPECT_EQ(kOwner, owner);
    ++stops;
  }
  base::OnceCallback<void(bool)> consent;
  MicrophoneSamples samples;
  int stops = 0;
};

class GuestMicrophoneClientTest : public testing::Test {
 protected:
  struct Call {
    Feature feature;
    std::string operation;
    std::string payload;
    guest::ExtensionCompletion completion;
  };

  guest::ExtensionEndpoint MakeEndpoint() {
    guest::ExtensionEndpoint endpoint{};
    endpoint.attach = [this](Feature feature, std::shared_ptr<guest::ExtensionSink> view) {
      EXPECT_EQ(Feature::kCapture, feature);
      sink = std::move(view);
      return true;
    };
    endpoint.call = [this](Feature feature, std::string operation, std::string payload,
                          guest::ExtensionCompletion completion) {
      calls.push_back({feature, std::move(operation), std::move(payload),
                       std::move(completion)});
      return true;
    };
    endpoint.microphone_ring = [this](std::string payload, base::ScopedFD fd,
                                      guest::ExtensionCompletion completion) {
      std::vector<std::string> fields;
      EXPECT_EQ(kOwner, UnpackMicrophoneControl(payload, 0, &fields));
      EXPECT_TRUE(reader.Map(fd));
      ++mapped;
      mapped_reply = std::move(completion);
      return true;
    };
    return endpoint;
  }

  void Bind() {
    ASSERT_TRUE(BindGuestMicrophone(MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
                                    provider, {{"tone", "Tone", 1}},
                                    [this](bool ok) { ready = ok; }));
    ASSERT_EQ(1u, calls.size());
    EXPECT_EQ(Feature::kMedia, calls.front().feature);
    EXPECT_EQ("clock", calls.front().operation);
    auto clock = std::move(calls.front().completion);
    clock(ProviderResult::kOk, 1000, "1000");
    tasks.RunUntilIdle();
    ASSERT_EQ(2u, calls.size());
    EXPECT_EQ(Feature::kCapture, calls.back().feature);
    EXPECT_EQ(kMicrophoneCatalog, calls.back().operation);
    EXPECT_FALSE(ready);
    calls.back().completion(ProviderResult::kOk, 0, {});
    tasks.RunUntilIdle();
    EXPECT_TRUE(ready);
  }

  void Event(const char* op, Owner owner, std::initializer_list<std::string> rest) {
    std::string payload;
    ASSERT_TRUE(PackMicrophoneControl(owner, rest, &payload));
    sink->Event(kOuter, op, std::move(payload));
    tasks.RunUntilIdle();
  }

  MicrophonePacket Packet(int sequence) {
    return {std::vector<float>(kMicrophonePacketFrames, sequence),
            base::TimeTicks::Now() + base::Milliseconds(sequence), {}, 0};
  }

  base::test::TaskEnvironment tasks;
  std::shared_ptr<Provider> provider = std::make_shared<Provider>();
  std::shared_ptr<guest::ExtensionSink> sink;
  std::vector<Call> calls;
  GuestMicrophoneReader reader{kOwner, 1};
  guest::ExtensionCompletion mapped_reply;
  int mapped = 0;
  bool ready = false;
};

TEST_F(GuestMicrophoneClientTest, ClockCatalogAndRingPrecedeSamples) {
  Bind();
  Event(kMicrophoneConsent, kOwner, {"https://example.test", "tone"});
  ASSERT_TRUE(provider->consent);
  std::move(provider->consent).Run(true);
  ASSERT_EQ(3u, calls.size());
  EXPECT_EQ(kMicrophoneConsent, calls.back().operation);
  std::vector<std::string> fields;
  EXPECT_EQ(kOwner, UnpackMicrophoneControl(calls.back().payload, 1, &fields));
  ASSERT_EQ(5u, fields.size());
  EXPECT_EQ("1", fields[4]);
  Event(kMicrophoneStart, kOwner, {"tone", "1"});
  ASSERT_EQ(1, mapped);
  EXPECT_FALSE(provider->samples);
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->samples);
  EXPECT_TRUE(provider->samples.Run(Packet(1)));
  EXPECT_EQ(1, mapped);
  EXPECT_EQ(kMicrophonePacket, calls.back().operation);
  const auto credit = UnpackGuestMicrophoneCredit(calls.back().payload);
  ASSERT_TRUE(credit);
  EXPECT_EQ(kOwner, credit->owner);
  EXPECT_EQ(1u, credit->index);
  Event(kMicrophoneStop, kWrong, {});
  EXPECT_EQ(0, provider->stops);
  Event(kMicrophoneStop, kOwner, {});
  EXPECT_EQ(1, provider->stops);
  EXPECT_FALSE(provider->samples.Run(Packet(2)));
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(1, provider->stops);
}

TEST_F(GuestMicrophoneClientTest, OnlyExactCreditAndOwnCompletionReopenRing) {
  Bind();
  Event(kMicrophoneStart, kOwner, {"tone", "1"});
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->samples);
  for (int i = 1; i <= 8; ++i) {
    ASSERT_TRUE(provider->samples.Run(Packet(i)));
  }
  EXPECT_FALSE(provider->samples.Run(Packet(9)));
  std::string wrong;
  ASSERT_TRUE(PackGuestMicrophoneCredit({kWrong, 1}, &wrong));
  calls[2].completion(ProviderResult::kOk, 0, wrong);
  calls[3].completion(ProviderResult::kOk, 0, calls[2].payload);
  tasks.RunUntilIdle();
  EXPECT_FALSE(provider->samples.Run(Packet(10)));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  ASSERT_TRUE(reader.Read({kOwner, 1}, guest::media::SessionClock(base::TimeTicks::Now()), *limit));
  calls[2].completion(ProviderResult::kOk, 0, calls[2].payload);
  tasks.RunUntilIdle();
  EXPECT_TRUE(provider->samples.Run(Packet(11)));
  EXPECT_EQ(1, mapped);
  sink->Retire();
  tasks.RunUntilIdle();
}
}  // namespace
}  // namespace alloy::capture
