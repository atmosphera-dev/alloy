// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_capture_client.h"

#include <algorithm>
#include <functional>
#include <utility>

#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "brave/alloy/guest/capture/guest_camera_control.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_camera_host.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/capture/guest_microphone_ring.h"
#include "brave/alloy/guest/capture/guest_playout_reference.h"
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
  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> value) override {
    EXPECT_EQ(kOwner, info.owner);
    EXPECT_EQ("https://example.test", info.origin);
    EXPECT_EQ(std::vector<std::string>{"tone"}, info.microphones);
    events.push_back("request");
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t, CaptureRequestOutcome outcome,
                             CaptureEndReason) override {
    events.push_back("request-ended");
  }
  void OnAudioStreamStart(const MicrophoneStreamInfo& info,
                          scoped_refptr<AudioStreamStart> reply) override {
    EXPECT_EQ(kOwner, info.owner);
    EXPECT_EQ("tone", info.device);
    events.push_back("start");
    start = std::move(reply);
  }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    EXPECT_EQ(kOwner.generation, id);
    events.push_back("end");
    endings.push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::shared_ptr<DeviceConsent> consent;
  scoped_refptr<AudioStreamStart> start;
  std::vector<std::string> events;
  std::vector<CaptureEndReason> endings;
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
      if (session_closing) {
        return false;
      }
      calls.push_back({feature, std::move(operation), std::move(payload),
                       std::move(completion)});
      return true;
    };
    endpoint.capture_resource = [this](std::string operation, std::string payload,
                                       base::ScopedFD fd,
                                       guest::ExtensionCompletion completion) {
      if (operation == guest::kDisplayAudioRingOperation) {
        audio_rings.push_back({std::move(payload), std::move(fd),
                               std::move(completion)});
        return true;
      }
      if (operation == guest::kPlayoutReferenceRingOperation) {
        reference_rings.push_back({std::move(payload), std::move(fd),
                                   std::move(completion)});
        return true;
      }
      if (operation == guest::kCameraFrameOperation ||
          operation == guest::kDisplayFrameOperation) {
        frame_operations.push_back(operation);
        frames.push_back({std::move(payload), std::move(fd), std::move(completion)});
        return true;
      }
      EXPECT_EQ(guest::kMicrophoneRingOperation, operation);
      const auto ring = UnpackDisplayAudioRing(payload);
      EXPECT_TRUE(ring && ring->first == kOwner &&
                  ring->second == (AudioStartSettings{1, kDefaultAudioCapacity}));
      if (defer_map) {
        deferred_ring = std::move(fd);  // The guest maps it later.
      } else {
        EXPECT_TRUE(reader.Map(fd));
      }
      ++mapped;
      mapped_reply = std::move(completion);
      return true;
    };
    endpoint.detach = [this](Feature feature, const guest::ExtensionSink* view) {
      EXPECT_EQ(Feature::kCapture, feature);
      EXPECT_EQ(sink.get(), view);
      ++detached;
      on_detach();
    };
    return endpoint;
  }

  void Bind() {
    ASSERT_TRUE(BindGuestCapture(MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
                                 {provider, {{"tone", "Tone", 1}}, nullptr, {}},
                                 [this](bool ok, std::shared_ptr<GuestCaptureFeed> f) {
                                   ready = ok;
                                   feed = std::move(f);
                                 }));
    ASSERT_EQ(1u, calls.size());
    // The bind's clock is a binding call on the capture route (Note (6)).
    EXPECT_EQ(Feature::kCapture, calls.front().feature);
    EXPECT_EQ(guest::kCaptureClockOperation, calls.front().operation);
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
    EXPECT_TRUE(feed);
  }

  // The guest starts a microphone stream for kOwner; the app answers.
  void StartMicrophone() {
    std::string payload;
    ASSERT_TRUE(PackMicrophoneStart({kOwner, "tone", 1, kOwner.request}, &payload));
    sink->Event(kOuter, kMicrophoneStart, std::move(payload));
    tasks.RunUntilIdle();
    ASSERT_TRUE(provider->start);
  }

  // The playout reference calls sent so far, by operation.
  std::vector<std::string> ReferenceCalls() const {
    std::vector<std::string> sent;
    for (const auto& call : calls) {
      if (call.operation.starts_with("playout-reference-")) {
        sent.push_back(call.operation);
      }
    }
    return sent;
  }

  static AudioWriteResult WriteReference(PlayoutReferenceFront& front,
                                         int sequence) {
    const std::vector<float> pcm(kMicrophonePacketFrames, sequence);
    return front.Write(pcm.data(), pcm.size(),
                       base::TimeTicks::Now() + base::Milliseconds(10 * sequence),
                       0);
  }

  AudioWriteResult Write(int sequence) {
    const std::vector<float> pcm(kMicrophonePacketFrames, sequence);
    return feed->WriteAudio(kOwner.generation, pcm.data(), pcm.size(),
                            base::TimeTicks::Now() + base::Milliseconds(sequence),
                            0);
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
  std::shared_ptr<GuestCaptureFeed> feed;
  std::vector<Call> calls;
  GuestMicrophoneReader reader{kOwner, 1, kDefaultAudioCapacity};
  guest::ExtensionCompletion mapped_reply;
  bool defer_map = false;
  base::ScopedFD deferred_ring;
  struct FrameCall {
    std::string payload;
    base::ScopedFD fd;
    guest::ExtensionCompletion completion;
  };
  std::vector<FrameCall> frames;
  std::vector<FrameCall> audio_rings;
  std::vector<FrameCall> reference_rings;
  std::vector<std::string> frame_operations;
  int mapped = 0;
  bool ready = false;
  // The endpoint refuses every call (the session is closing).
  bool session_closing = false;
  int detached = 0;
  std::function<void()> on_detach = [] {};
};

TEST_F(GuestMicrophoneClientTest, ClockCatalogAndRingPrecedeSamples) {
  Bind();
  std::string request;
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.origin = "https://example.test";
  info.main_frame = info.user_gesture = true;
  info.microphones = {"tone"};
  ASSERT_TRUE(PackDeviceRequest(info, &request));
  sink->Event(kOuter, kDeviceRequest, std::move(request));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->consent);
  EXPECT_FALSE(provider->consent->Allow({"other", ""}));
  EXPECT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"tone", ""}));
  tasks.RunUntilIdle();
  ASSERT_EQ(3u, calls.size());
  EXPECT_EQ(kDeviceConsent, calls.back().operation);
  const auto consent = UnpackDeviceConsent(calls.back().payload);
  ASSERT_TRUE(consent);
  EXPECT_EQ(kOwner, consent->first);
  EXPECT_EQ((DeviceSelection{"tone", ""}), consent->second);
  // The guest ends the admitted request once, before the stream starts.
  std::string ended;
  ASSERT_TRUE(PackCameraRequestEnd(
      {kOwner, CaptureRequestOutcome::kAdmitted, CaptureEndReason::kDocumentEnded},
      &ended));
  sink->Event(kOuter, kDeviceRequestEnded, ended);
  sink->Event(kOuter, kDeviceRequestEnded, ended);
  tasks.RunUntilIdle();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  EXPECT_EQ(AudioWriteResult::kInvalid, Write(1));  // Before Started.
  // Clarification 4: the device's channel count.
  EXPECT_FALSE(provider->start->Started(2, kDefaultAudioCapacity));
  EXPECT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_EQ(1, mapped);
  EXPECT_EQ(AudioWriteResult::kFull, Write(2));  // The guest hasn't mapped it.
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(3));
  tasks.RunUntilIdle();
  EXPECT_EQ(kMicrophonePacket, calls.back().operation);
  const auto credit = UnpackGuestMicrophoneCredit(calls.back().payload);
  ASSERT_TRUE(credit);
  EXPECT_EQ(kOwner, credit->owner);
  EXPECT_EQ(1u, credit->index);
  EXPECT_FALSE(feed->EndStream(kWrong.generation));
  EXPECT_TRUE(feed->EndStream(kOwner.generation));
  EXPECT_EQ(kMicrophoneStop, calls.back().operation);
  EXPECT_EQ(kOwner, UnpackDisplayOwner(calls.back().payload));
  std::string end;
  ASSERT_TRUE(PackCameraEnd({kWrong, CaptureEndReason::kRevoked}, &end));
  sink->Event(kOuter, kMicrophoneEnd, end);
  tasks.RunUntilIdle();
  EXPECT_TRUE(provider->endings.empty());
  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kRevoked}, &end));
  sink->Event(kOuter, kMicrophoneEnd, end);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, provider->endings);
  EXPECT_EQ(AudioWriteResult::kEnded, Write(4));
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "start", "end",
                                      "unbound"}),
            provider->events);
}

// Phase 2C: a guest binding's playout reference travels over one sealed ring
// of its own, sent once with the reference's channels; once the guest mapped
// it each packet names one ring credit, marks come before the packets they
// precede, and the receipt frees the slot.
TEST_F(GuestMicrophoneClientTest, PlayoutReferenceSendsOneRingThenCreditedPackets) {
  Bind();
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(front));
  ASSERT_TRUE(feed->SetPlayoutReference(front));  // The same: nothing more.
  ASSERT_EQ(1u, reference_rings.size());
  const auto ring = UnpackDisplayAudioRing(reference_rings[0].payload);
  ASSERT_TRUE(ring);
  EXPECT_EQ(PlayoutReferenceOwner(1), ring->first);
  EXPECT_EQ((AudioStartSettings{1, kPlayoutReferenceRingCapacity}), ring->second);
  GuestMicrophoneReader guest_ring(PlayoutReferenceOwner(1), 1,
                                   kPlayoutReferenceRingCapacity);
  ASSERT_TRUE(guest_ring.Map(reference_rings[0].fd));
  // Not mapped yet: the binding misses the write; the writer doesn't wait.
  EXPECT_EQ(AudioWriteResult::kAccepted, WriteReference(*front, 1));
  tasks.RunUntilIdle();
  EXPECT_TRUE(ReferenceCalls().empty());
  reference_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kAccepted, WriteReference(*front, 2));
  front->Reset();
  EXPECT_EQ(AudioWriteResult::kAccepted, WriteReference(*front, 3));
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{kPlayoutReferenceMark, kPlayoutReferencePacket,
                                      kPlayoutReferenceMark, kPlayoutReferencePacket}),
            ReferenceCalls());
  EXPECT_EQ(std::pair(uint64_t{1}, false),
            UnpackPlayoutReferenceMark(calls[calls.size() - 4].payload));
  EXPECT_EQ(std::pair(uint64_t{1}, true),
            UnpackPlayoutReferenceMark(calls[calls.size() - 2].payload));
  const auto credit = UnpackGuestMicrophoneCredit(calls[calls.size() - 3].payload);
  ASSERT_TRUE(credit);
  EXPECT_EQ(PlayoutReferenceOwner(1), credit->owner);
  const auto limit = guest_ring.Snapshot();
  ASSERT_TRUE(limit);
  const guest::media::SessionClock clock(base::TimeTicks::Now());
  const auto packet = guest_ring.Read(*credit, clock, *limit);
  ASSERT_TRUE(packet);
  EXPECT_EQ(2.0f, packet->planar_pcm[0]);
  std::string receipt;
  ASSERT_TRUE(PackGuestMicrophoneCredit(*credit, &receipt));
  calls[calls.size() - 3].completion(ProviderResult::kOk, 0, receipt);
  tasks.RunUntilIdle();
}

// Each attachment ends once: clearing it (the guest is told), the app's
// release of the reference (told), Unbind() (the guest's unbind ends it) and
// the view's end. No write reaches a retired attachment.
TEST_F(GuestMicrophoneClientTest, PlayoutReferenceDetachesOnce) {
  Bind();
  auto first = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(first));
  reference_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  ASSERT_TRUE(feed->SetPlayoutReference(nullptr));
  ASSERT_TRUE(feed->SetPlayoutReference(nullptr));
  EXPECT_EQ(AudioWriteResult::kFull, WriteReference(*first, 1));
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{kPlayoutReferenceDetach}, ReferenceCalls());
  EXPECT_EQ(uint64_t{1}, UnpackPlayoutReferenceDetach(calls.back().payload));

  auto second = PlayoutReferenceFront::Create(48000, 2);
  ASSERT_TRUE(feed->SetPlayoutReference(second));
  ASSERT_EQ(2u, reference_rings.size());
  second->End();  // The app released it.
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{kPlayoutReferenceDetach,
                                      kPlayoutReferenceDetach}),
            ReferenceCalls());
  EXPECT_EQ(uint64_t{2}, UnpackPlayoutReferenceDetach(calls.back().payload));

  // A ring the guest refuses (no microphone binding there) detaches here.
  auto refused = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(refused));
  reference_rings.back().completion(ProviderResult::kFailed, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kFull, WriteReference(*refused, 1));

  auto third = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(third));
  reference_rings.back().completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  feed->Unbind();
  EXPECT_EQ(AudioWriteResult::kFull, WriteReference(*third, 1));
  EXPECT_FALSE(feed->SetPlayoutReference(third));
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{kPlayoutReferenceDetach,
                                      kPlayoutReferenceDetach}),
            ReferenceCalls());
}

TEST_F(GuestMicrophoneClientTest, PlayoutReferenceEndsWithTheView) {
  Bind();
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(front));
  reference_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  sink->ViewEnded(guest::ViewEnd::kClosed);
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kFull, WriteReference(*front, 1));
  tasks.RunUntilIdle();
  EXPECT_TRUE(ReferenceCalls().empty());
}

// v3 section 3, row 4: an answered request still ends exactly once, also
// when the guest goes away before ending it.
TEST_F(GuestMicrophoneClientTest, AnsweredRequestEndsOnceOnDisconnect) {
  Bind();
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.origin = "https://example.test";
  info.microphones = {"tone"};
  std::string request;
  ASSERT_TRUE(PackDeviceRequest(info, &request));
  sink->Event(kOuter, kDeviceRequest, std::move(request));
  tasks.RunUntilIdle();
  ASSERT_TRUE(std::exchange(provider->consent, nullptr)->Allow({"tone", ""}));
  tasks.RunUntilIdle();
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "unbound"}),
            provider->events);
}

// Note (2): audio the app writes before the guest mapped the ring is FULL and
// one gap, on the watermark at once (decision k). The guest still maps that
// ring when the loss reached the client before the guest mapped it.
TEST_F(GuestMicrophoneClientTest, LossBeforeTheGuestMapsTheRingKeepsItMappable) {
  defer_map = true;
  Bind();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  // Before the answer runs: the loss is delivered right behind it.
  EXPECT_EQ(AudioWriteResult::kFull, Write(1));
  tasks.RunUntilIdle();
  ASSERT_EQ(1, mapped);
  ASSERT_TRUE(reader.Map(deferred_ring));
  EXPECT_EQ((GuestMicrophoneWatermark{0, 1}), reader.Snapshot());
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(2));
  tasks.RunUntilIdle();
  EXPECT_EQ((GuestMicrophoneWatermark{1, 1}), reader.Snapshot());
}

TEST_F(GuestMicrophoneClientTest, BrowserStopSeesFullLossBeforeDeliveryRuns) {
  Bind();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(mapped_reply);
  std::move(mapped_reply)(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  for (size_t i = 1; i <= kDefaultAudioCapacity; ++i) {
    ASSERT_EQ(AudioWriteResult::kAccepted, Write(i));
  }
  EXPECT_EQ(AudioWriteResult::kFull, Write(kDefaultAudioCapacity + 1));
  // The browser may take its terminal snapshot before any app-side tasks run.
  EXPECT_EQ((GuestMicrophoneWatermark{0, 1}), reader.Snapshot());

  tasks.RunUntilIdle();
  const auto limit = reader.Snapshot();
  ASSERT_EQ((GuestMicrophoneWatermark{kDefaultAudioCapacity, 1}), limit);
  const guest::media::SessionClock clock(base::TimeTicks::Now());
  for (uint32_t index = 1; index <= kDefaultAudioCapacity; ++index) {
    const auto packet = reader.Read({kOwner, index}, clock, *limit);
    ASSERT_TRUE(packet);
    EXPECT_EQ(0u, packet->gap_count);
  }
  EXPECT_EQ(*limit, DrainGuestMicrophoneRing(kOwner, reader, clock));
}

TEST_F(GuestMicrophoneClientTest, OnlyExactCreditAndOwnCompletionReopenRing) {
  Bind();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  for (int i = 1; i <= 8; ++i) {
    ASSERT_EQ(AudioWriteResult::kAccepted, Write(i));
  }
  EXPECT_EQ(AudioWriteResult::kFull, Write(9));
  tasks.RunUntilIdle();
  std::string wrong;
  ASSERT_TRUE(PackGuestMicrophoneCredit({kWrong, 1}, &wrong));
  calls[2].completion(ProviderResult::kOk, 0, wrong);
  calls[3].completion(ProviderResult::kOk, 0, calls[2].payload);
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kFull, Write(10));
  const auto limit = reader.Snapshot();
  ASSERT_TRUE(limit);
  ASSERT_TRUE(reader.Read({kOwner, 1}, guest::media::SessionClock(base::TimeTicks::Now()), *limit));
  calls[2].completion(ProviderResult::kOk, 0, calls[2].payload);
  tasks.RunUntilIdle();
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(11));
  EXPECT_EQ(1, mapped);
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, provider->endings);
}

// Clarification 3: a mute is sent at once and muted writes aren't sent.
TEST_F(GuestMicrophoneClientTest, MuteIsSentAndMutedWritesAreDropped) {
  Bind();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  EXPECT_FALSE(feed->SetMuted(kOwner.generation, true));  // Not started.
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  mapped_reply(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_TRUE(feed->SetMuted(kOwner.generation, true));
  EXPECT_EQ(kMicrophoneMute, calls.back().operation);
  const auto mute = UnpackCameraMute(calls.back().payload);
  ASSERT_TRUE(mute);
  EXPECT_EQ(kOwner, mute->first);
  EXPECT_TRUE(mute->second);
  const auto sent = calls.size();
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(1));
  tasks.RunUntilIdle();
  EXPECT_EQ(sent, calls.size());
  EXPECT_TRUE(feed->SetMuted(kOwner.generation, false));
  EXPECT_EQ(AudioWriteResult::kAccepted, Write(2));
  tasks.RunUntilIdle();
  EXPECT_EQ(kMicrophonePacket, calls.back().operation);
}

// A Fail from the app is sent as the microphone's fail, not a ring.
TEST_F(GuestMicrophoneClientTest, StartFailureIsSentAsAFail) {
  Bind();
  ASSERT_NO_FATAL_FAILURE(StartMicrophone());
  ASSERT_TRUE(provider->start->Fail(CaptureStartFailure::kBusy));
  tasks.RunUntilIdle();
  EXPECT_EQ(0, mapped);
  EXPECT_EQ(kMicrophoneFail, calls.back().operation);
  const auto failed = UnpackCameraFail(calls.back().payload);
  ASSERT_TRUE(failed);
  EXPECT_EQ(kOwner, failed->first);
  EXPECT_EQ(CaptureStartFailure::kBusy, failed->second);
}

class CameraProviderFake final : public CameraProvider {
 public:
  void OnCaptureRequest(const DeviceRequestInfo& info,
                        std::shared_ptr<DeviceConsent> value) override {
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

  std::shared_ptr<DeviceConsent> consent;
  scoped_refptr<VideoStreamStart> start;
  std::vector<std::string> events;
  std::vector<CaptureEndReason> request_ends;
  std::vector<CaptureEndReason> endings;
};

const VideoStreamFormat kCameraFormat{{16, 8, VideoPixelFormat::kNv12}, 10.0f};

DeviceRequestInfo CameraRequest(Owner owner) {
  DeviceRequestInfo info;
  info.owner = owner;
  info.origin = "o";
  info.embedding_origin = "e";
  info.main_frame = info.user_gesture = true;
  info.cameras = {"cam"};
  return info;
}

class GuestCameraClientTest : public GuestMicrophoneClientTest {
 protected:
  void BindCamera() {
    ASSERT_TRUE(BindGuestCapture(
        MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
        {nullptr, {}, camera, {{"cam", "Camera", "", {kCameraFormat}}}},
        [this](bool ok, std::shared_ptr<GuestCaptureFeed> f) {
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
    std::vector<GuestVideoPlane> planes;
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
  std::shared_ptr<GuestCaptureFeed> feed;
};

TEST_F(GuestCameraClientTest, ALaterCatalogIsSentInOrderAndValidatedFirst) {
  BindCamera();
  const size_t sent = calls.size();
  EXPECT_FALSE(feed->SetCameraCatalog({{"cam", "Camera", "", {kCameraFormat}},
                                       {"cam", "Again", "", {kCameraFormat}}}));
  EXPECT_FALSE(feed->SetCameraCatalog({{"", "No ID", "", {kCameraFormat}}}));
  EXPECT_EQ(sent, calls.size());
  ASSERT_TRUE(feed->SetCameraCatalog({{"other", "Other", "", {kCameraFormat}}}));
  ASSERT_TRUE(feed->SetCameraCatalog({}));
  ASSERT_EQ(sent + 2, calls.size());
  EXPECT_EQ(kCameraCatalog, calls[sent].operation);
  const auto replaced = UnpackCameraCatalog(calls[sent].payload);
  ASSERT_TRUE(replaced && replaced->size() == 1u);
  EXPECT_EQ("other", replaced->front().id);
  const auto emptied = UnpackCameraCatalog(calls[sent + 1].payload);
  ASSERT_TRUE(emptied && emptied->empty());
}

// v3 section 2, row 4: a later microphone catalog goes to the guest in call
// order, validated first.
TEST_F(GuestMicrophoneClientTest, ALaterMicrophoneCatalogIsSentValidatedFirst) {
  Bind();
  const size_t sent = calls.size();
  EXPECT_FALSE(feed->SetMicrophoneCatalog({{"tone", "A", 1}, {"tone", "B", 1}}));
  EXPECT_FALSE(feed->SetMicrophoneCatalog({{"tone", "A", 3}}));
  EXPECT_EQ(sent, calls.size());
  ASSERT_TRUE(feed->SetMicrophoneCatalog({{"other", "Other", 2}}));
  ASSERT_EQ(sent + 1, calls.size());
  EXPECT_EQ(kMicrophoneCatalog, calls.back().operation);
  EXPECT_EQ((std::vector<MicrophoneDevice>{{"other", "Other", 2}}),
            UnpackMicrophoneCatalog(calls.back().payload));
}

// v3 section 4, rows 2 and 6: the app's End() and a later Fail of a started
// camera stream go to the guest, naming the stream.
TEST_F(GuestCameraClientTest, AppEndAndLateFailNameTheStartedStream) {
  BindCamera();
  EXPECT_FALSE(feed->EndStream(kOwner.generation));
  StartCamera();
  ASSERT_TRUE(feed->EndStream(kOwner.generation));
  EXPECT_EQ(kCameraStop, calls.back().operation);
  EXPECT_EQ(kOwner, UnpackDisplayOwner(calls.back().payload));
  ASSERT_TRUE(feed->FailStream(kOwner.generation));
  EXPECT_EQ(kCameraDeviceError, calls.back().operation);
  EXPECT_EQ(kOwner, UnpackDisplayOwner(calls.back().payload));
}

// The frame's colour space (the app's SetColorSpace) reaches the guest.
TEST_F(GuestCameraClientTest, FramesCarryTheirColorSpace) {
  BindCamera();
  StartCamera();
  const auto front = camera->start->front();
  ASSERT_TRUE(front);
  const auto layout = VideoFrameLayout::ForFormat(kCameraFormat.frame);
  std::vector<std::vector<uint8_t>> data;
  std::vector<VideoPlaneCopy> planes;
  for (size_t i = 0; i < layout->plane_count; ++i) {
    data.emplace_back(layout->planes[i].stride * layout->planes[i].rows, 1);
  }
  for (size_t i = 0; i < layout->plane_count; ++i) {
    planes.push_back({data[i], layout->planes[i].stride});
  }
  ASSERT_TRUE(WriteVideoFrame(*front, kCameraFormat.frame, planes,
                              base::TimeTicks::Now(),
                              VideoColorSpace::kBt601Full));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, frames.size());
  const auto notice = UnpackCameraFrame(frames[0].payload);
  ASSERT_TRUE(notice);
  EXPECT_EQ(VideoColorSpace::kBt601Full, notice->color_space);
}

TEST_F(GuestMicrophoneClientTest, NoCameraCatalogWithoutACameraProvider) {
  Bind();
  ASSERT_TRUE(feed);
  EXPECT_FALSE(feed->SetCameraCatalog({{"cam", "Camera", "", {kCameraFormat}}}));
}

TEST_F(GuestCameraClientTest, ConsentAnswerNamesTheExactRequest) {
  BindCamera();
  std::string payload;
  ASSERT_TRUE(PackDeviceRequest(CameraRequest(kOwner), &payload));
  CameraEvent(kDeviceRequest, payload);
  ASSERT_TRUE(camera->consent);
  EXPECT_FALSE(camera->consent->Allow({"", "other"}));
  ASSERT_TRUE(camera->consent->Allow({"", "cam"}));
  tasks.RunUntilIdle();
  EXPECT_EQ(kDeviceConsent, calls.back().operation);
  const auto answer = UnpackDeviceConsent(calls.back().payload);
  ASSERT_TRUE(answer);
  EXPECT_EQ(kOwner, answer->first);
  EXPECT_EQ((DeviceSelection{"", "cam"}), answer->second);
}

TEST_F(GuestCameraClientTest, FramesCarrySealedSlotsAndExactCreditsReturn) {
  BindCamera();
  StartCamera();
  ASSERT_TRUE(Write(1));
  ASSERT_TRUE(Write(2));
  EXPECT_FALSE(Write(3));  // Both slots are taken.
  EXPECT_TRUE(frames.empty());  // Sent in order on the binding sequence.
  tasks.RunUntilIdle();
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
  tasks.RunUntilIdle();
  EXPECT_TRUE(frames.empty());
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, false));
  EXPECT_TRUE(Write(2));
  tasks.RunUntilIdle();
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

// v3 section 2, row 2: the app's Unbind() goes to the guest once, in order
// with the binding's calls; the endings come back from the guest, and
// nothing more is sent for the binding.
TEST_F(GuestCameraClientTest, UnbindIsSentOnceAndTheGuestEndsTheBinding) {
  BindCamera();
  StartCamera();
  const size_t sent = calls.size();
  feed->Unbind();
  feed->Unbind();
  ASSERT_EQ(sent + 1, calls.size());
  EXPECT_EQ(Feature::kCapture, calls.back().feature);
  EXPECT_EQ(kCaptureUnbind, calls.back().operation);
  EXPECT_TRUE(calls.back().payload.empty());
  EXPECT_FALSE(feed->SetCameraCatalog({{"other", "Other", "", {kCameraFormat}}}));
  EXPECT_FALSE(feed->SetMuted(kOwner.generation, true));
  EXPECT_EQ(sent + 1, calls.size());
  std::string payload;
  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kUnbound}, &payload));
  CameraEvent(kCameraEnd, payload);
  CameraEvent(kCameraUnbound, {});
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kUnbound}, camera->endings);
  EXPECT_EQ((std::vector<std::string>{"start", "end", "unbound"}), camera->events);
}

// v3 section 2, row 5: a revocation goes to the guest in order with the
// binding's calls; an invalid one, or one after Unbind(), isn't sent.
TEST_F(GuestCameraClientTest, RevokeGrantsSendsTheDocumentAndKinds) {
  BindCamera();
  const size_t sent = calls.size();
  EXPECT_FALSE(feed->RevokeGrants(0, kCaptureKindCamera));
  EXPECT_FALSE(feed->RevokeGrants(kOwner.document, 0));
  EXPECT_FALSE(feed->RevokeGrants(kOwner.document, 1u << 4));
  EXPECT_EQ(sent, calls.size());
  ASSERT_TRUE(feed->RevokeGrants(kOwner.document,
                                 kCaptureKindCamera | kCaptureKindMicrophone));
  ASSERT_EQ(sent + 1, calls.size());
  EXPECT_EQ(kCaptureRevoke, calls.back().operation);
  EXPECT_EQ((CaptureRevoke{kOwner.document,
                           kCaptureKindCamera | kCaptureKindMicrophone}),
            UnpackCaptureRevoke(calls.back().payload));
  feed->Unbind();
  EXPECT_FALSE(feed->RevokeGrants(kOwner.document, kCaptureKindCamera));
  EXPECT_EQ(sent + 2, calls.size());
}

TEST_F(GuestCameraClientTest, DisconnectEndsRequestsAndStreamsThenUnbinds) {
  BindCamera();
  StartCamera();
  std::string payload;
  ASSERT_TRUE(PackDeviceRequest(CameraRequest({2, 3, 9, 9}), &payload));
  CameraEvent(kDeviceRequest, payload);
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, camera->request_ends);
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, camera->endings);
  EXPECT_EQ((std::vector<std::string>{"start", "request", "request-ended", "end",
                                      "unbound"}),
            camera->events);
  EXPECT_FALSE(camera->consent->Allow({"", "cam"}));  // Cancelled, never answered.
}

class DisplayProviderFake final : public DisplayProvider {
 public:
  void OnCaptureRequest(const DisplayRequestInfo& info,
                        std::shared_ptr<DisplayConsent> value) override {
    events.push_back("request");
    consent = std::move(value);
  }
  void OnCaptureRequestEnded(uint64_t id, CaptureRequestOutcome outcome,
                             CaptureEndReason reason) override {
    events.push_back("request-ended");
    request_ends.push_back(reason);
  }
  void OnVideoStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<VideoStreamStart> reply) override {
    events.push_back("start");
    source = info.source;
    start = std::move(reply);
  }
  void OnAudioStreamStart(const DisplayStreamInfo& info,
                          scoped_refptr<AudioStreamStart> reply) override {
    events.push_back("audio-start");
    EXPECT_EQ(DisplayStreamKind::kAudio, info.kind);
    source = info.source;
    audio_start = std::move(reply);
  }
  void OnRefreshRequested(uint64_t id) override { refreshes.push_back(id); }
  void OnStreamEnded(uint64_t id, CaptureEndReason reason) override {
    events.push_back("end");
    endings.push_back(reason);
  }
  void OnUnbound() override { events.push_back("unbound"); }

  std::shared_ptr<DisplayConsent> consent;
  scoped_refptr<VideoStreamStart> start;
  scoped_refptr<AudioStreamStart> audio_start;
  DisplaySource source;
  std::vector<uint64_t> refreshes;
  std::vector<std::string> events;
  std::vector<CaptureEndReason> request_ends;
  std::vector<CaptureEndReason> endings;
};

const DisplaySource kScreen{"node-2", "Screen", DisplaySurface::kMonitor};
const VideoStreamFormat kDisplayInitial{{16, 8, VideoPixelFormat::kArgb8888}, 10};

class GuestDisplayClientTest : public GuestMicrophoneClientTest {
 protected:
  void BindDisplay() {
    GuestCaptureProviders providers;
    providers.display = display;
    providers.ended = [this](CaptureEndReason reason) {
      display->events.push_back("ended");
      ended.push_back(reason);
    };
    ASSERT_TRUE(BindGuestCapture(
        MakeEndpoint(), tasks.GetMainThreadTaskRunner(), std::move(providers),
        [this](bool ok, std::shared_ptr<GuestCaptureFeed> f) {
          ready = ok;
          feed = std::move(f);
        }));
    calls.front().completion(ProviderResult::kOk, 1000, "1000");
    tasks.RunUntilIdle();
    ASSERT_EQ(2u, calls.size());
    EXPECT_EQ(kDisplayBind, calls.back().operation);
    EXPECT_TRUE(calls.back().payload.empty());
    calls.back().completion(ProviderResult::kOk, 0, {});
    tasks.RunUntilIdle();
    ASSERT_TRUE(ready && feed);
  }

  void Send(const char* op, std::string payload) {
    sink->Event(kOuter, op, std::move(payload));
    tasks.RunUntilIdle();
  }

  void StartDisplay() {
    std::string payload;
    ASSERT_TRUE(PackDisplayStart({kOwner, kScreen, 3}, &payload));
    Send(kDisplayStart, payload);
    ASSERT_TRUE(display->start);
    EXPECT_EQ(kScreen, display->source);
    ASSERT_TRUE(display->start->Started(kDisplayInitial, 2));
    tasks.RunUntilIdle();
    EXPECT_EQ(kDisplayStarted, calls.back().operation);
  }

  bool Write(VideoFrameFormat format, uint8_t value) {
    const auto layout = VideoFrameLayout::ForFormat(format);
    std::vector<std::vector<uint8_t>> data;
    std::vector<GuestVideoPlane> planes;
    for (size_t i = 0; i < layout->plane_count; ++i) {
      data.emplace_back(layout->planes[i].stride * layout->planes[i].rows, value);
    }
    for (size_t i = 0; i < layout->plane_count; ++i) {
      planes.push_back({data[i], layout->planes[i].stride});
    }
    return feed->WriteFrame(kOwner.generation, format, planes,
                            base::TimeTicks::Now());
  }

  std::shared_ptr<DisplayProviderFake> display =
      std::make_shared<DisplayProviderFake>();
  std::shared_ptr<GuestCaptureFeed> feed;
  std::vector<CaptureEndReason> ended;
};

TEST_F(GuestDisplayClientTest, SelectionSharesAudioOnlyWhenThePageAskedForIt) {
  BindDisplay();
  DisplayRequestInfo info;
  info.owner = kOwner;
  std::string payload;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  Send(kDisplayRequest, payload);
  ASSERT_TRUE(display->consent);
  EXPECT_FALSE(display->consent->Allow({kScreen, true}));
  ASSERT_TRUE(display->consent->Allow({kScreen, false}));
  tasks.RunUntilIdle();
  EXPECT_EQ(kDisplayConsent, calls.back().operation);
  auto answer = UnpackDisplayConsent(calls.back().payload);
  ASSERT_TRUE(answer && answer->second);
  EXPECT_EQ(kOwner, answer->first);
  EXPECT_EQ(kScreen, answer->second->source);
  EXPECT_FALSE(answer->second->with_audio);
  info.owner = {2, 3, 7, 7};
  info.audio_requested = true;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  Send(kDisplayRequest, payload);
  ASSERT_TRUE(display->consent->Allow({kScreen, true}));
  tasks.RunUntilIdle();
  answer = UnpackDisplayConsent(calls.back().payload);
  ASSERT_TRUE(answer && answer->second);
  EXPECT_EQ(info.owner, answer->first);
  EXPECT_TRUE(answer->second->with_audio);
}

TEST_F(GuestDisplayClientTest, AudioStartedSendsOneRingThenCreditedPackets) {
  BindDisplay();
  std::string payload;
  ASSERT_TRUE(PackDisplayStart({kOwner, kScreen, 3}, &payload));
  Send(kDisplayAudioStart, payload);
  ASSERT_TRUE(display->audio_start);
  EXPECT_FALSE(display->start);
  EXPECT_EQ(kScreen, display->source);
  const auto calls_before = calls.size();
  EXPECT_FALSE(display->audio_start->Started(3, 8));
  ASSERT_TRUE(display->audio_start->Started(2, 16));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, audio_rings.size());
  EXPECT_EQ(calls_before, calls.size());  // The ring is the Started answer.
  const auto ring = UnpackDisplayAudioRing(audio_rings[0].payload);
  ASSERT_TRUE(ring);
  EXPECT_EQ(kOwner, ring->first);
  EXPECT_EQ((AudioStartSettings{2, 16}), ring->second);
  // A ring of the Started capacity maps; any other size doesn't.
  GuestMicrophoneReader wrong_size(kOwner, 2, kDefaultAudioCapacity);
  EXPECT_FALSE(wrong_size.Map(audio_rings[0].fd));
  GuestMicrophoneReader guest_ring(kOwner, 2, 16);
  ASSERT_TRUE(guest_ring.Map(audio_rings[0].fd));
  // 1000 interleaved stereo frames: two whole packets, 40 frames wait.
  const std::vector<float> pcm(2 * 1000, 0.5f);
  auto time = base::TimeTicks::Now();
  // Nothing is sent before the guest has mapped the ring: a gap.
  EXPECT_EQ(AudioWriteResult::kFull,
            feed->WriteAudio(kOwner.generation, pcm.data(), 1000, time, 0));
  // The loss reaches the watermark with the write's delivery, before
  // anything later on the sequence (2A (k)).
  tasks.RunUntilIdle();
  EXPECT_EQ((GuestMicrophoneWatermark{0, 1}), guest_ring.Snapshot());
  audio_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  const auto sent_before = calls.size();
  time += base::Milliseconds(30);
  ASSERT_EQ(AudioWriteResult::kAccepted,
            feed->WriteAudio(kOwner.generation, pcm.data(), 1000, time, 0));
  EXPECT_EQ(sent_before, calls.size());  // Sent in order on the sequence.
  tasks.RunUntilIdle();
  ASSERT_EQ(sent_before + 2, calls.size());
  for (uint32_t index : {1u, 2u}) {
    const auto& call = calls[sent_before + index - 1];
    EXPECT_EQ(kDisplayAudioPacket, call.operation);
    const auto credit = UnpackGuestMicrophoneCredit(call.payload);
    ASSERT_TRUE(credit);
    EXPECT_EQ(kOwner, credit->owner);
    EXPECT_EQ(index, credit->index);
  }
  // The first packet carries the write dropped before the mapping.
  EXPECT_EQ((GuestMicrophoneWatermark{2, 1}), guest_ring.Snapshot());
  EXPECT_EQ(AudioWriteResult::kInvalid,
            feed->WriteAudio(kOwner.generation, nullptr, 480, time, 0));
  // Clarification 3: the audio stream's mute is sent at once, and muted
  // writes aren't sent.
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, true));
  EXPECT_EQ(kDisplayMute, calls.back().operation);
  EXPECT_EQ(std::make_pair(kOwner, true), *UnpackCameraMute(calls.back().payload));
  const auto muted_calls = calls.size();
  time += base::Milliseconds(30);
  // The started stream's front takes the same writes as the feed.
  const auto front = display->audio_start->front();
  ASSERT_TRUE(front);
  EXPECT_EQ(AudioWriteResult::kAccepted,
            front->Write(pcm.data(), 1000, time, 0));
  tasks.RunUntilIdle();
  EXPECT_EQ(muted_calls, calls.size());
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, false));
  ASSERT_TRUE(feed->EndStream(kOwner.generation));
  EXPECT_EQ(kDisplayStop, calls.back().operation);
  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kRevoked}, &payload));
  Send(kDisplayEnd, payload);
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, display->endings);
  time += base::Milliseconds(30);
  EXPECT_EQ(AudioWriteResult::kEnded,
            feed->WriteAudio(kOwner.generation, pcm.data(), 1000, time, 0));
}

TEST_F(GuestDisplayClientTest, AudioStartFailureIsSentAsAFail) {
  BindDisplay();
  std::string payload;
  ASSERT_TRUE(PackDisplayStart({kOwner, kScreen, 3}, &payload));
  Send(kDisplayAudioStart, payload);
  ASSERT_TRUE(display->audio_start);
  ASSERT_TRUE(display->audio_start->Fail(CaptureStartFailure::kNotFound));
  tasks.RunUntilIdle();
  EXPECT_TRUE(audio_rings.empty());
  EXPECT_EQ(kDisplayFail, calls.back().operation);
  const auto failed = UnpackCameraFail(calls.back().payload);
  ASSERT_TRUE(failed);
  EXPECT_EQ(kOwner, failed->first);
  EXPECT_EQ(CaptureStartFailure::kNotFound, failed->second);
  // A disconnect still ends the pending stream once.
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, display->endings);
}

TEST_F(GuestDisplayClientTest, FramesOfAnySizeUseDisplaySlotsAndRefreshArrives) {
  BindDisplay();
  StartDisplay();
  ASSERT_TRUE(Write({16, 8, VideoPixelFormat::kArgb8888}, 1));
  ASSERT_TRUE(Write({64, 32, VideoPixelFormat::kNv12}, 2));
  tasks.RunUntilIdle();
  ASSERT_EQ(2u, frames.size());
  EXPECT_EQ((std::vector<std::string>{guest::kDisplayFrameOperation,
                                      guest::kDisplayFrameOperation}),
            frame_operations);
  EXPECT_EQ((VideoFrameFormat{64, 32, VideoPixelFormat::kNv12}),
            UnpackCameraFrame(frames[1].payload)->format);
  std::string payload;
  ASSERT_TRUE(PackDisplayOwner(kOwner, &payload));
  Send(kDisplayRefresh, payload);
  EXPECT_EQ(std::vector<uint64_t>{kOwner.generation}, display->refreshes);
  ASSERT_TRUE(feed->SetMuted(kOwner.generation, true));
  EXPECT_EQ(kDisplayMute, calls.back().operation);
}

TEST_F(GuestDisplayClientTest, AppEndAndLateFailNameTheStartedStream) {
  BindDisplay();
  EXPECT_FALSE(feed->EndStream(kOwner.generation));
  StartDisplay();
  ASSERT_TRUE(feed->EndStream(kOwner.generation));
  EXPECT_EQ(kDisplayStop, calls.back().operation);
  EXPECT_EQ(kOwner, UnpackDisplayOwner(calls.back().payload));
  ASSERT_TRUE(feed->FailStream(kOwner.generation));
  EXPECT_EQ(kDisplayDeviceError, calls.back().operation);
  std::string payload;
  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kRevoked}, &payload));
  Send(kDisplayEnd, payload);
  Send(kDisplayEnd, payload);
  EXPECT_EQ(std::vector{CaptureEndReason::kRevoked}, display->endings);
  EXPECT_FALSE(feed->EndStream(kOwner.generation));
  EXPECT_FALSE(Write({16, 8, VideoPixelFormat::kArgb8888}, 1));
}

TEST_F(GuestDisplayClientTest, DisconnectEndsRequestsAndStreamsThenUnbinds) {
  BindDisplay();
  StartDisplay();
  DisplayRequestInfo info;
  info.owner = {2, 3, 9, 9};
  std::string payload;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  Send(kDisplayRequest, payload);
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, display->request_ends);
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, display->endings);
  // The binding learns the cause first, once.
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, ended);
  EXPECT_EQ((std::vector<std::string>{"start", "request", "ended",
                                      "request-ended", "end", "unbound"}),
            display->events);
  EXPECT_FALSE(display->consent->Allow({kScreen, false}));
}

// The Note of 2026-12-12: a closed view reaches the app as VIEW_CLOSED; a
// lost connection stays DISCONNECTED (above). The first cause wins.
TEST_F(GuestDisplayClientTest, ViewCloseEndsRequestsAndStreamsAsViewClosed) {
  BindDisplay();
  StartDisplay();
  DisplayRequestInfo info;
  info.owner = {2, 3, 9, 9};
  std::string payload;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  Send(kDisplayRequest, payload);
  sink->ViewEnded(guest::ViewEnd::kClosed);
  sink->ViewEnded(guest::ViewEnd::kDisconnected);
  sink->Retire();
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, display->request_ends);
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, display->endings);
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, ended);
  EXPECT_EQ((std::vector<std::string>{"start", "request", "ended",
                                      "request-ended", "end", "unbound"}),
            display->events);
}


// Clarification 8: a guest bind refused after the binder returned ends the
// binding DISCONNECTED at once, exactly once; the guest drops what it had
// bound, and the view's slot is freed (before the kinds' OnUnbound) once it
// answered. One case per refusal cause the session can produce.
class GuestRefusedBindTest : public GuestMicrophoneClientTest {
 protected:
  // Binds microphone, camera and display; the guest answers the clock.
  void StartBind(ProviderResult clock_result, std::string clock) {
    GuestCaptureProviders providers;
    providers.microphone = provider;
    providers.microphones = {{"tone", "Tone", 1}};
    providers.camera = camera;
    providers.cameras = {{"cam", "Camera", "", {kCameraFormat}}};
    providers.display = display;
    providers.ended = [this](CaptureEndReason reason) { ended.push_back(reason); };
    on_detach = [this] { unbounds_at_detach = Unbounds(); };
    ASSERT_TRUE(BindGuestCapture(
        MakeEndpoint(), tasks.GetMainThreadTaskRunner(), std::move(providers),
        [this](bool ok, std::shared_ptr<GuestCaptureFeed> f) {
          answers.push_back(ok);
          feed = std::move(f);
        }));
    ASSERT_EQ(1u, calls.size());
    session_closing = close_after_clock;
    calls.front().completion(clock_result, 1000, std::move(clock));
    tasks.RunUntilIdle();
  }
  // The guest answers the latest binding call, which must be |operation|.
  void AnswerLast(std::string_view operation, ProviderResult result) {
    ASSERT_EQ(operation, calls.back().operation);
    auto completion = std::move(calls.back().completion);
    completion(result, 0, {});
    tasks.RunUntilIdle();
  }
  int Unbounds() const {
    int count = 0;
    for (const auto* events : {&provider->events, &camera->events, &display->events}) {
      count += std::count(events->begin(), events->end(), "unbound");
    }
    return count;
  }
  // The refusal: the bind is answered false at once, the binding learns
  // DISCONNECTED, the guest is asked to drop what it bound; the kinds'
  // OnUnbound wait for its answer, and the slot is freed before them.
  void ExpectRefusedThenReleased() {
    EXPECT_EQ(std::vector<bool>{false}, answers);
    EXPECT_FALSE(feed);
    EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, ended);
    EXPECT_EQ(0, Unbounds());
    EXPECT_EQ(0, detached);
    AnswerLast(kCaptureUnbind, ProviderResult::kOk);
    EXPECT_EQ(1, detached);
    EXPECT_EQ(0, unbounds_at_detach);
    EXPECT_EQ(3, Unbounds());
    ExpectNothingMore();
  }
  // Exactly once: later events, endings and answers change nothing.
  void ExpectNothingMore() {
    const size_t sent = calls.size();
    std::string request;
    ASSERT_TRUE(PackDeviceRequest(MicrophoneRequest(), &request));
    sink->Event(kOuter, kDeviceRequest, std::move(request));
    sink->ViewEnded(guest::ViewEnd::kClosed);
    sink->Retire();
    tasks.RunUntilIdle();
    EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, ended);
    EXPECT_EQ(3, Unbounds());
    EXPECT_EQ(1, detached);
    EXPECT_EQ(sent, calls.size());
    EXPECT_EQ(1u, answers.size());
  }
  static DeviceRequestInfo MicrophoneRequest() {
    DeviceRequestInfo info;
    info.owner = kOwner;
    info.origin = "https://example.test";
    info.main_frame = info.user_gesture = true;
    info.microphones = {"tone"};
    return info;
  }

  std::shared_ptr<CameraProviderFake> camera =
      std::make_shared<CameraProviderFake>();
  std::shared_ptr<DisplayProviderFake> display =
      std::make_shared<DisplayProviderFake>();
  std::vector<CaptureEndReason> ended;
  std::vector<bool> answers;
  int unbounds_at_detach = -1;
  // The session starts closing once the clock went out.
  bool close_after_clock = false;
};

TEST_F(GuestRefusedBindTest, MalformedClockAnswer) {
  StartBind(ProviderResult::kOk, "garbage");
  ASSERT_EQ(2u, calls.size());
  ExpectRefusedThenReleased();
}

TEST_F(GuestRefusedBindTest, RefusedClock) {
  StartBind(ProviderResult::kFailed, "");
  ASSERT_EQ(2u, calls.size());
  ExpectRefusedThenReleased();
}

TEST_F(GuestRefusedBindTest, RefusedMicrophoneCatalog) {
  StartBind(ProviderResult::kOk, "1000");
  AnswerLast(kMicrophoneCatalog, ProviderResult::kFailed);
  ExpectRefusedThenReleased();
}

// A request that arrived while the bind was still in progress ends first.
TEST_F(GuestRefusedBindTest, RefusedCameraCatalogEndsAnEarlyRequest) {
  StartBind(ProviderResult::kOk, "1000");
  AnswerLast(kMicrophoneCatalog, ProviderResult::kOk);
  std::string request;
  ASSERT_TRUE(PackDeviceRequest(MicrophoneRequest(), &request));
  sink->Event(kOuter, kDeviceRequest, std::move(request));
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->consent);
  AnswerLast(kCameraCatalog, ProviderResult::kFailed);
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended"}), provider->events);
  EXPECT_FALSE(provider->consent->Allow({"tone", ""}));
  ExpectRefusedThenReleased();
  EXPECT_EQ((std::vector<std::string>{"request", "request-ended", "unbound"}),
            provider->events);
}

TEST_F(GuestRefusedBindTest, RefusedDisplayBind) {
  StartBind(ProviderResult::kOk, "1000");
  AnswerLast(kMicrophoneCatalog, ProviderResult::kOk);
  AnswerLast(kCameraCatalog, ProviderResult::kOk);
  AnswerLast(kDisplayBind, ProviderResult::kFailed);
  ExpectRefusedThenReleased();
}

// The session closes mid-bind: no call can be sent, so nothing more can
// come from the guest, and the binding ends and frees the slot at once.
TEST_F(GuestRefusedBindTest, SessionClosingMidBind) {
  close_after_clock = true;
  StartBind(ProviderResult::kOk, "1000");
  EXPECT_EQ(1u, calls.size());  // Only the clock went out.
  EXPECT_EQ(std::vector<bool>{false}, answers);
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, ended);
  EXPECT_EQ(1, detached);
  EXPECT_EQ(0, unbounds_at_detach);
  EXPECT_EQ(3, Unbounds());
  ExpectNothingMore();
}

// The clock can't be sent: the binder returns null, nothing reaches the
// providers, and the view's slot is freed at once (the binder-null case,
// not a refusal).
TEST_F(GuestRefusedBindTest, UnsentClockReturnsNullAndFreesTheSlot) {
  session_closing = true;
  on_detach = [this] { unbounds_at_detach = Unbounds(); };
  EXPECT_FALSE(BindGuestCapture(
      MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
      {provider, {{"tone", "Tone", 1}}, camera, {}, display,
       [this](CaptureEndReason reason) { ended.push_back(reason); }},
      [this](bool ok, std::shared_ptr<GuestCaptureFeed>) { answers.push_back(ok); }));
  sink->ViewEnded(guest::ViewEnd::kClosed);
  tasks.RunUntilIdle();
  EXPECT_EQ(1, detached);
  EXPECT_EQ(0, Unbounds());
  EXPECT_TRUE(ended.empty());
  EXPECT_TRUE(answers.empty());
}

// The view goes away before the guest answered the refusal's unbind.
TEST_F(GuestRefusedBindTest, ViewEndingBeforeTheAnswerReleases) {
  StartBind(ProviderResult::kOk, "1000");
  AnswerLast(kMicrophoneCatalog, ProviderResult::kFailed);
  EXPECT_EQ(0, Unbounds());
  auto answer = std::move(calls.back().completion);
  sink->ViewEnded(guest::ViewEnd::kClosed);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kDisconnected}, ended);
  EXPECT_EQ(1, detached);
  EXPECT_EQ(3, Unbounds());
  answer(ProviderResult::kCancelled, 0, {});
  tasks.RunUntilIdle();
  ExpectNothingMore();
}

// The app's Unbind(): the guest's "-unbound" events end the kinds, but their
// OnUnbound waits for the guest's answer, after the slot was freed; a kind
// whose "-unbound" didn't come ends with the answer.
TEST_F(GuestRefusedBindTest, AppUnbindFreesTheSlotBeforeOnUnbound) {
  StartBind(ProviderResult::kOk, "1000");
  AnswerLast(kMicrophoneCatalog, ProviderResult::kOk);
  AnswerLast(kCameraCatalog, ProviderResult::kOk);
  AnswerLast(kDisplayBind, ProviderResult::kOk);
  ASSERT_EQ(std::vector<bool>{true}, answers);
  feed->Unbind();
  ASSERT_EQ(kCaptureUnbind, calls.back().operation);
  sink->Event(kOuter, kMicrophoneUnbound, {});
  sink->Event(kOuter, kCameraUnbound, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(0, Unbounds());
  EXPECT_EQ(0, detached);
  AnswerLast(kCaptureUnbind, ProviderResult::kOk);
  EXPECT_EQ(1, detached);
  EXPECT_EQ(0, unbounds_at_detach);
  EXPECT_EQ(3, Unbounds());
  EXPECT_TRUE(ended.empty());
}

TEST_F(GuestMicrophoneClientTest,
       OversizedCatalogEnvelopeIsRejectedBeforeQueuing) {
  // Fits PackMicrophoneCatalog alone, but overflows PackExtension with max ID.
  const std::string huge_label(guest::kMaxControlPayload - 30, 'a');
  std::string packed;
  ASSERT_TRUE(PackMicrophoneCatalog(std::vector<MicrophoneDevice>{{"mic", huge_label, 1}},
                                    &packed));
  EXPECT_FALSE(guest::FitsExtensionEnvelope(guest::Feature::kCapture,
                                            kMicrophoneCatalog, packed));
  EXPECT_FALSE(BindGuestCapture(
      MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
      {provider, {{"mic", huge_label, 1}}},
      [](bool, std::shared_ptr<GuestCaptureFeed>) {}));
  Bind();
  const size_t sent = calls.size();
  EXPECT_FALSE(feed->SetMicrophoneCatalog({{"mic", huge_label, 1}}));
  EXPECT_EQ(sent, calls.size());
  // Just below the envelope limit still succeeds.
  const std::string ok_label(guest::kMaxControlPayload - 120, 'b');
  EXPECT_TRUE(feed->SetMicrophoneCatalog({{"mic", ok_label, 1}}));
  EXPECT_EQ(sent + 1, calls.size());
}

TEST_F(GuestCameraClientTest, OversizedCameraCatalogEnvelopeIsRejected) {
  const std::string huge_label(guest::kMaxControlPayload - 80, 'c');
  std::string packed;
  ASSERT_TRUE(PackCameraCatalog(
      std::vector<CameraCatalogEntry>{{"cam", huge_label, "", {kCameraFormat}}},
      &packed));
  EXPECT_FALSE(guest::FitsExtensionEnvelope(guest::Feature::kCapture,
                                            kCameraCatalog, packed));
  EXPECT_FALSE(BindGuestCapture(
      MakeEndpoint(), tasks.GetMainThreadTaskRunner(),
      {nullptr, {}, camera, {{"cam", huge_label, "", {kCameraFormat}}}},
      [](bool, std::shared_ptr<GuestCaptureFeed>) {}));
  BindCamera();
  const size_t sent = calls.size();
  EXPECT_FALSE(
      feed->SetCameraCatalog({{"cam", huge_label, "", {kCameraFormat}}}));
  EXPECT_EQ(sent, calls.size());
}

TEST_F(GuestDisplayClientTest,
       AnsweredDisplayRequestStillEndsOnViewCloseBeforeGuestEvent) {
  BindDisplay();
  DisplayRequestInfo info;
  info.owner = kOwner;
  std::string payload;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  Send(kDisplayRequest, payload);
  ASSERT_TRUE(display->consent);
  ASSERT_TRUE(display->consent->Allow({kScreen, false}));
  tasks.RunUntilIdle();
  EXPECT_EQ(kDisplayConsent, calls.back().operation);
  sink->ViewEnded(guest::ViewEnd::kClosed);
  tasks.RunUntilIdle();
  EXPECT_EQ(std::vector{CaptureEndReason::kViewClosed}, display->request_ends);
}

TEST_F(GuestMicrophoneClientTest,
       PendingEndDuringRingMappingIsAppliedOnceMapped) {
  Bind();
  defer_map = true;
  std::string payload;
  ASSERT_TRUE(PackMicrophoneStart({kOwner, "tone", 1, kOwner.request}, &payload));
  sink->Event(kOuter, kMicrophoneStart, payload);
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(mapped_reply);
  // Ring mapping is still in flight; EndStream must be retained and sent once mapped.
  EXPECT_TRUE(feed->EndStream(kOwner.generation));
  EXPECT_FALSE(feed->FailStream(kOwner.generation));  // First terminal wins.
  EXPECT_NE(kMicrophoneStop, calls.back().operation);
  std::exchange(mapped_reply, {})(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(kMicrophoneStop, calls.back().operation);
}

TEST_F(GuestMicrophoneClientTest,
       PendingFailDuringRingMappingIsAppliedOnceMapped) {
  Bind();
  defer_map = true;
  std::string payload;
  ASSERT_TRUE(PackMicrophoneStart({kOwner, "tone", 1, kOwner.request}, &payload));
  sink->Event(kOuter, kMicrophoneStart, payload);
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(mapped_reply);
  EXPECT_TRUE(feed->FailStream(kOwner.generation));
  EXPECT_NE(kMicrophoneDeviceError, calls.back().operation);
  std::exchange(mapped_reply, {})(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(kMicrophoneDeviceError, calls.back().operation);
}

TEST_F(GuestDisplayClientTest,
       PendingEndAndFailDuringDisplayAudioRingMappingAreAppliedOnceMapped) {
  BindDisplay();
  std::string payload;
  ASSERT_TRUE(PackDisplayStart({kOwner, kScreen, 3, DisplayStreamKind::kAudio},
                               &payload));
  Send(kDisplayAudioStart, payload);
  ASSERT_TRUE(display->audio_start);
  ASSERT_TRUE(display->audio_start->Started(2, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_EQ(1u, audio_rings.size());
  EXPECT_TRUE(feed->EndStream(kOwner.generation));
  audio_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(kDisplayStop, calls.back().operation);

  const Owner second{kOwner.view, kOwner.document, kOwner.request + 1,
                     kOwner.generation + 1};
  ASSERT_TRUE(PackDisplayStart({second, kScreen, 4, DisplayStreamKind::kAudio},
                               &payload));
  Send(kDisplayAudioStart, payload);
  ASSERT_TRUE(display->audio_start->Started(2, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_EQ(2u, audio_rings.size());
  EXPECT_TRUE(feed->FailStream(second.generation));
  audio_rings[1].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();
  EXPECT_EQ(kDisplayDeviceError, calls.back().operation);
}

TEST_F(GuestMicrophoneClientTest, RejectedMicrophoneRingWriteReturnsFrontCredit) {
  Bind();
  std::string payload;
  ASSERT_TRUE(PackMicrophoneStart({kOwner, "tone", 1, kOwner.request}, &payload));
  sink->Event(kOuter, kMicrophoneStart, payload);
  tasks.RunUntilIdle();
  ASSERT_TRUE(provider->start->Started(1, kDefaultAudioCapacity));
  tasks.RunUntilIdle();
  ASSERT_TRUE(mapped_reply);
  std::exchange(mapped_reply, {})(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();

  // Write 960 frames at T (packets at T and T+10ms), then 480 frames at T+1ms
  // (packet at T+1ms <= T+10ms is rejected by ring.Write()).
  const auto t0 = base::TimeTicks::Now();
  const std::vector<float> two_packets(960, 0.25f);
  const std::vector<float> one_packet(480, 0.5f);
  ASSERT_EQ(AudioWriteResult::kAccepted,
            feed->WriteAudio(kOwner.generation, two_packets.data(),
                             two_packets.size(), t0, 0));
  ASSERT_EQ(AudioWriteResult::kAccepted,
            feed->WriteAudio(kOwner.generation, one_packet.data(),
                             one_packet.size(), t0 + base::Milliseconds(1), 0));
  tasks.RunUntilIdle();
  // Release the 2 committed packets.
  size_t packet_calls = 0;
  for (auto& call : calls) {
    if (call.operation == kMicrophonePacket && call.completion) {
      ++packet_calls;
      std::move(call.completion)(ProviderResult::kOk, 0, call.payload);
    }
  }
  EXPECT_EQ(2u, packet_calls);
  tasks.RunUntilIdle();
  // All kDefaultAudioCapacity (8) credits must be available again (none leaked).
  for (size_t i = 0; i < kDefaultAudioCapacity; ++i) {
    EXPECT_EQ(AudioWriteResult::kAccepted,
              feed->WriteAudio(kOwner.generation, one_packet.data(),
                               one_packet.size(),
                               t0 + base::Milliseconds(20 + 10 * i), 0))
        << i;
  }
}

TEST_F(GuestMicrophoneClientTest,
       PlayoutReferenceResetAllowsEarlierFutureTimelineAndReturnsRejectedCredits) {
  Bind();
  auto front = PlayoutReferenceFront::Create(48000, 1);
  ASSERT_TRUE(feed->SetPlayoutReference(front));
  ASSERT_EQ(1u, reference_rings.size());
  GuestMicrophoneReader guest_ring(PlayoutReferenceOwner(1), 1,
                                   kPlayoutReferenceRingCapacity);
  ASSERT_TRUE(guest_ring.Map(reference_rings[0].fd));
  reference_rings[0].completion(ProviderResult::kOk, 0, {});
  tasks.RunUntilIdle();

  // Write a packet audible at now+1s, acknowledge it, then Reset() and write
  // 32 packets starting at now+100ms (earlier future time after output switch).
  const auto now = base::TimeTicks::Now();
  const std::vector<float> pcm(480, 1.0f);
  ASSERT_EQ(AudioWriteResult::kAccepted,
            front->Write(pcm.data(), pcm.size(), now + base::Seconds(1), 0));
  tasks.RunUntilIdle();
  ASSERT_EQ(kPlayoutReferencePacket, calls.back().operation);
  std::move(calls.back().completion)(ProviderResult::kOk, 0, calls.back().payload);
  tasks.RunUntilIdle();

  front->Reset();
  const size_t before_reset_calls = calls.size();
  for (int i = 0; i < 32; ++i) {
    ASSERT_EQ(AudioWriteResult::kAccepted,
              front->Write(pcm.data(), pcm.size(),
                           now + base::Milliseconds(100 + 10 * i), 0))
        << i;
  }
  tasks.RunUntilIdle();
  size_t sent_after_reset = 0;
  for (size_t i = before_reset_calls; i < calls.size(); ++i) {
    if (calls[i].operation == kPlayoutReferencePacket) {
      ++sent_after_reset;
      std::move(calls[i].completion)(ProviderResult::kOk, 0, calls[i].payload);
    }
  }
  EXPECT_EQ(32u, sent_after_reset);
  tasks.RunUntilIdle();
  // Even if a packet's timestamp is rejected by ring.Write() (two-packet write
  // followed by overlapping T+1ms write), its reserved slot must be returned.
  const std::vector<float> two_packets(960, 0.5f);
  ASSERT_EQ(AudioWriteResult::kAccepted,
            front->Write(two_packets.data(), two_packets.size(),
                         now + base::Seconds(2), 0));
  ASSERT_EQ(AudioWriteResult::kAccepted,
            front->Write(pcm.data(), pcm.size(),
                         now + base::Seconds(2) + base::Milliseconds(1), 0));
  tasks.RunUntilIdle();
  for (auto& call : calls) {
    if (call.operation == kPlayoutReferencePacket && call.completion) {
      std::move(call.completion)(ProviderResult::kOk, 0, call.payload);
    }
  }
  tasks.RunUntilIdle();
  // Full ring capacity (32) must still be available without missing any write.
  const uint64_t missed_before = front->missed(1);
  for (size_t i = 0; i < kPlayoutReferenceRingCapacity; ++i) {
    ASSERT_EQ(AudioWriteResult::kAccepted,
              front->Write(pcm.data(), pcm.size(),
                           now + base::Seconds(3) + base::Milliseconds(10 * i),
                           0));
  }
  EXPECT_EQ(missed_before, front->missed(1));
}

}  // namespace
}  // namespace alloy::capture
