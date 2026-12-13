// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_capture_client.h"

#include <utility>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_camera_host.h"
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
    endpoint.capture_resource = [this](std::string operation, std::string payload,
                                       base::ScopedFD fd,
                                       guest::ExtensionCompletion completion) {
      if (operation == guest::kCameraFrameOperation) {
        frames.push_back({std::move(payload), std::move(fd), std::move(completion)});
        return true;
      }
      EXPECT_EQ(guest::kMicrophoneRingOperation, operation);
      std::vector<std::string> fields;
      EXPECT_EQ(kOwner, UnpackCaptureControl(payload, 0, &fields));
      EXPECT_TRUE(reader.Map(fd));
      ++mapped;
      mapped_reply = std::move(completion);
      return true;
    };
    return endpoint;
  }

  void Bind() {
    ASSERT_TRUE(BindGuestCapture(MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
                                 {provider, {{"tone", "Tone", 1}}, nullptr, {}},
                                 [this](bool ok, std::shared_ptr<GuestCameraFeed> f) {
                                   ready = ok;
                                   EXPECT_FALSE(f);
                                 }));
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
    ASSERT_TRUE(PackCaptureControl(owner, rest, &payload));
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
  struct FrameCall {
    std::string payload;
    base::ScopedFD fd;
    guest::ExtensionCompletion completion;
  };
  std::vector<FrameCall> frames;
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
  EXPECT_EQ(kOwner, UnpackCaptureControl(calls.back().payload, 1, &fields));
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

class CameraProviderFake final : public CameraProvider {
 public:
  void OnCaptureRequest(const CameraRequestInfo& info,
                        std::shared_ptr<CameraConsent> value) override {
    events.push_back("request");
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t id, CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    events.push_back("request-ended");
    request_ends.push_back(reason);
  }
  void OnStreamStart(const CameraStreamInfo& info,
                     scoped_refptr<VideoStreamStart> reply) override {
    events.push_back("start");
    start = std::move(reply);
  }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    events.push_back("end");
    endings.push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::shared_ptr<CameraConsent> consent;
  scoped_refptr<VideoStreamStart> start;
  std::vector<std::string> events;
  std::vector<CaptureEndReason> request_ends;
  std::vector<CaptureEndReason> endings;
};

const VideoStreamFormat kCameraFormat{{16, 8, VideoPixelFormat::kNv12}, 10.0f};

class GuestCameraClientTest : public GuestMicrophoneClientTest {
 protected:
  void BindCamera() {
    ASSERT_TRUE(BindGuestCapture(
        MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
        {nullptr, {}, camera, {{"cam", "Camera", "", {kCameraFormat}}}},
        [this](bool ok, std::shared_ptr<GuestCameraFeed> f) {
          ready = ok;
          feed = std::move(f);
        }));
    calls.front().completion(ProviderResult::kOk, 1000, "1000");
    tasks.RunUntilIdle();
    ASSERT_EQ(2u, calls.size());
    EXPECT_EQ(kCameraCatalog, calls.back().operation);
    const auto catalog = UnpackCameraCatalog(calls.back().payload);
    ASSERT_TRUE(catalog && catalog->size() == 1u);
    calls.back().completion(ProviderResult::kOk, 0, {});
    tasks.RunUntilIdle();
    ASSERT_TRUE(ready && feed);
  }

  void CameraEvent(const char* op, std::string payload) {
    sink->Event(kOuter, op, std::move(payload));
    tasks.RunUntilIdle();
  }

  void StartCamera() {
    std::string payload;
    ASSERT_TRUE(PackCameraStart({kOwner, "cam", kCameraFormat, {kCameraFormat}, 4},
                                &payload));
    CameraEvent(kCameraStart, payload);
    ASSERT_TRUE(camera->start);
    EXPECT_FALSE(camera->start->Started(kCameraFormat, 9));
    ASSERT_TRUE(camera->start->Started(kCameraFormat, 2));
    tasks.RunUntilIdle();
    EXPECT_EQ(kCameraStarted, calls.back().operation);
    const auto started = UnpackCameraStarted(calls.back().payload);
    ASSERT_TRUE(started);
    EXPECT_EQ((VideoStartSettings{kCameraFormat, 2}), started->second);
  }

  bool Write(uint8_t value) {
    const auto layout = VideoFrameLayout::ForFormat(kCameraFormat.frame);
    std::vector<std::vector<uint8_t>> data;
    std::vector<GuestCameraPlane> planes;
    for (size_t i = 0; i < layout->plane_count; ++i) {
      data.emplace_back(layout->planes[i].stride * layout->planes[i].rows, value);
    }
    for (size_t i = 0; i < layout->plane_count; ++i) {
      planes.push_back({data[i], layout->planes[i].stride});
    }
    return feed->WriteFrame(kOwner.generation, kCameraFormat.frame, planes,
                            base::TimeTicks::Now());
  }

  std::shared_ptr<CameraProviderFake> camera =
      std::make_shared<CameraProviderFake>();
  std::shared_ptr<GuestCameraFeed> feed;
};

TEST_F(GuestCameraClientTest, ConsentAnswerNamesTheExactRequest) {
  BindCamera();
  std::string payload;
  ASSERT_TRUE(PackCameraRequest({kOwner, "o", "e", true, true, {"cam"}}, &payload));
  CameraEvent(kCameraRequest, payload);
  ASSERT_TRUE(camera->consent);
  EXPECT_FALSE(camera->consent->Allow("other"));
  ASSERT_TRUE(camera->consent->Allow("cam"));
  tasks.RunUntilIdle();
  EXPECT_EQ(kCameraConsent, calls.back().operation);
  const auto answer = UnpackCameraConsent(calls.back().payload);
  ASSERT_TRUE(answer);
  EXPECT_EQ(kOwner, answer->first);
  EXPECT_EQ("cam", answer->second);
}

TEST_F(GuestCameraClientTest, FramesCarrySealedSlotsAndExactCreditsReturn) {
  BindCamera();
  StartCamera();
  ASSERT_TRUE(Write(1));
  ASSERT_TRUE(Write(2));
  EXPECT_FALSE(Write(3));  // Both slots are held by the guest.
  ASSERT_EQ(2u, frames.size());
  const auto notice = UnpackCameraFrame(frames[0].payload);
  ASSERT_TRUE(notice);
  EXPECT_EQ(kOwner, notice->credit.owner);
  EXPECT_EQ(kCameraFormat.frame, notice->format);
  const auto layout = VideoFrameLayout::ForFormat(kCameraFormat.frame);
  const auto mapping = SealedFrameMapping::Map(frames[0].fd, layout->bytes);
  ASSERT_TRUE(mapping);
  EXPECT_EQ(1, mapping->bytes()[0]);
  std::string wrong;
  ASSERT_TRUE(PackCameraCredit(UnpackCameraFrame(frames[1].payload)->credit, &wrong));
  frames[0].completion(ProviderResult::kOk, 0, wrong);
  tasks.RunUntilIdle();
  EXPECT_FALSE(Write(4));  // A mismatched receipt returns nothing.
  std::string right;
  ASSERT_TRUE(PackCameraCredit(notice->credit, &right));
  frames[0].completion(ProviderResult::kOk, 0, right);
  tasks.RunUntilIdle();
  EXPECT_TRUE(Write(5));
}

TEST_F(GuestCameraClientTest, MuteIsOrderedAndMutedFramesAreNotSent) {
  BindCamera();
  StartCamera();
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, true));
  EXPECT_EQ(kCameraMute, calls.back().operation);
  EXPECT_TRUE(UnpackCameraMute(calls.back().payload)->second);
  EXPECT_FALSE(feed->SetMuted(kOwner.generation, true));
  EXPECT_TRUE(Write(1));
  EXPECT_TRUE(frames.empty());
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, false));
  EXPECT_TRUE(Write(2));
  EXPECT_EQ(1u, frames.size());
}

TEST_F(GuestCameraClientTest, GuestEndingIsDeliveredOnceAndStopsFeed) {
  BindCamera();
  StartCamera();
  std::string payload;
  ASSERT_TRUE(PackCameraEnd({kWrong, CaptureEndReason::kTrackStopped}, &payload));
  CameraEvent(kCameraEnd, payload);
  EXPECT_TRUE(camera->endings.empty());
  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kTrackStopped}, &payload));
  CameraEvent(kCameraEnd, payload);
  CameraEvent(kCameraEnd, payload);
  EXPECT_EQ(std::vector{CaptureEndReason::kTrackStopped}, camera->endings);
  EXPECT_FALSE(Write(1));
  CameraEvent(kCameraUnbound, {});
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"start", "end", "unbound"}), camera->events);
}

TEST_F(GuestCameraClientTest, DisconnectEndsRequestsAndStreamsThenUnbinds) {
  BindCamera();
  StartCamera();
  std::string payload;
  ASSERT_TRUE(PackCameraRequest({{2, 3, 9, 9}, "o", "e", true, true, {"cam"}},
                                &payload));
  CameraEvent(kCameraRequest, payload);
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, camera->request_ends);
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, camera->endings);
  EXPECT_EQ((std::vector<std::string>{"start", "request", "request-ended", "end",
                                      "unbound"}),
            camera->events);
  EXPECT_FALSE(camera->consent->Allow("cam"));  // Cancelled, never answered.
}

}  // namespace
}  // namespace alloy::capture
