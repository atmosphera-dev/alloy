// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/public_capture_model.h"

#include <string>
#include <vector>

#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

const VideoStreamFormat kNv12{{640, 480, VideoPixelFormat::kNv12}, 30.0f};

PublicDevice Microphone(std::string id, int channels) {
  auto device = MakePublicDevice(kCaptureKindMicrophone, std::move(id), "Mic",
                                 "group");
  EXPECT_TRUE(device && AddPublicAudioFormat(*device, 48000, channels));
  return *device;
}

PublicDevice Camera(std::string id) {
  auto device = MakePublicDevice(kCaptureKindCamera, std::move(id), "Cam", "g");
  EXPECT_TRUE(device && AddPublicVideoFormat(*device, kNv12));
  return *device;
}

// v3 section 2, row 3; decision (f): a microphone has one 48 kHz format.
TEST(PublicCaptureModelTest, DevicesTakeOnlyTheirKindsFormats) {
  EXPECT_FALSE(MakePublicDevice(kCaptureKindDisplayVideo, "d", "", ""));
  EXPECT_FALSE(MakePublicDevice(kCaptureKindMicrophone, "", "", ""));
  auto mic = MakePublicDevice(kCaptureKindMicrophone, "m", "Mic", "");
  ASSERT_TRUE(mic);
  EXPECT_FALSE(AddPublicAudioFormat(*mic, 44100, 1));
  EXPECT_FALSE(AddPublicAudioFormat(*mic, 48000, 3));
  EXPECT_FALSE(AddPublicVideoFormat(*mic, kNv12));
  EXPECT_TRUE(AddPublicAudioFormat(*mic, 48000, 2));
  EXPECT_FALSE(AddPublicAudioFormat(*mic, 48000, 1));
  EXPECT_EQ(2, mic->channels);
  auto cam = MakePublicDevice(kCaptureKindCamera, "c", "Cam", "g");
  ASSERT_TRUE(cam);
  EXPECT_FALSE(AddPublicAudioFormat(*cam, 48000, 1));
  EXPECT_FALSE(AddPublicVideoFormat(*cam, {{0, 480, VideoPixelFormat::kNv12}, 30}));
  EXPECT_FALSE(AddPublicVideoFormat(*cam, {{640, 480, VideoPixelFormat::kNv12}, 0}));
  EXPECT_TRUE(AddPublicVideoFormat(*cam, kNv12));
  EXPECT_TRUE(AddPublicVideoFormat(
      *cam, {{1280, 720, VideoPixelFormat::kYuy2}, 15.0f}));
  EXPECT_EQ(2u, cam->formats.size());
}

// v3 section 2, row 4: SetDevices takes the whole list of one kind or
// nothing.
TEST(PublicCaptureModelTest, CatalogsAreWholeListsOfOneKind) {
  const std::vector<PublicDevice> mics{Microphone("a", 1), Microphone("b", 2)};
  EXPECT_EQ((std::vector<MicrophoneDevice>{{"a", "Mic", 1}, {"b", "Mic", 2}}),
            ToMicrophoneCatalog(mics));
  EXPECT_FALSE(ToMicrophoneCatalog(std::vector{Microphone("a", 1), Camera("c")}));
  EXPECT_FALSE(
      ToMicrophoneCatalog(std::vector{Microphone("a", 1), Microphone("a", 2)}));
  auto unformatted = MakePublicDevice(kCaptureKindMicrophone, "u", "", "");
  EXPECT_FALSE(ToMicrophoneCatalog(std::vector{*unformatted}));
  EXPECT_EQ(std::vector<MicrophoneDevice>(), ToMicrophoneCatalog({}));

  const auto cameras = ToCameraCatalog(std::vector{Camera("c"), Camera("d")});
  ASSERT_TRUE(cameras);
  ASSERT_EQ(2u, cameras->size());
  EXPECT_EQ("g", (*cameras)[0].group_id);
  EXPECT_EQ(std::vector{kNv12}, (*cameras)[0].formats);
  EXPECT_FALSE(ToCameraCatalog(std::vector{Camera("c"), Camera("c")}));
  EXPECT_FALSE(ToCameraCatalog(std::vector{Microphone("m", 1)}));
}

// v3 section 3, row 2.
TEST(PublicCaptureModelTest, SelectionsNameADeviceOfAKindOrASource) {
  PublicSelection selection;
  EXPECT_FALSE(SelectPublicDevice(selection, kCaptureKindDisplayAudio, "x"));
  EXPECT_FALSE(SelectPublicDevice(selection, kCaptureKindCamera, ""));
  EXPECT_TRUE(SelectPublicDevice(selection, kCaptureKindMicrophone, "m"));
  EXPECT_TRUE(SelectPublicDevice(selection, kCaptureKindCamera, "c"));
  EXPECT_EQ((DeviceSelection{"m", "c"}), selection.devices);
  EXPECT_FALSE(SelectPublicDisplay(selection, {{"", "L"}, false}));
  EXPECT_FALSE(selection.display);
  EXPECT_TRUE(SelectPublicDisplay(
      selection, {{"node-7", "Screen", DisplaySurface::kWindow}, true}));
  ASSERT_TRUE(selection.display);
  EXPECT_EQ("node-7", selection.display->source.id);
  EXPECT_TRUE(selection.display->with_audio);
}

// v3 section 3, row 1; decision (f).
TEST(PublicCaptureModelTest, RequestGettersReportAskedKindsAndRequestedIds) {
  DeviceRequestInfo info;
  info.microphones = {"m"};
  info.requested = {{"m"}, false, {}, false};
  EXPECT_EQ(kCaptureKindMicrophone, DeviceRequestKinds(info));
  EXPECT_EQ(std::vector<std::string>{"m"},
            RequestedDeviceIds(info, kCaptureKindMicrophone));
  EXPECT_TRUE(RequestedDeviceIds(info, kCaptureKindCamera).empty());
  EXPECT_TRUE(RequestedDeviceIds(info, kCaptureKindDisplayVideo).empty());
  EXPECT_FALSE(IsExactDeviceRequest(info));
  info.cameras = {"c"};
  info.requested.camera_exact = true;
  EXPECT_EQ(kCaptureKindMicrophone | kCaptureKindCamera, DeviceRequestKinds(info));
  EXPECT_TRUE(IsExactDeviceRequest(info));

  DisplayRequestInfo display;
  EXPECT_EQ(kCaptureKindDisplayVideo, DisplayRequestKinds(display));
  display.audio_requested = true;
  EXPECT_EQ(kCaptureKindDisplayVideo | kCaptureKindDisplayAudio,
            DisplayRequestKinds(display));
}

// v3 section 1, row 4 and section 2, row 2: one OnUnbound, after every bound
// kind, with UNBOUND after the app's Unbind() or the view's ending.
TEST(PublicCaptureModelTest, UnboundRunsOnceAfterEveryKindWithItsReason) {
  UnboundGate gate(kCaptureKindMicrophone | kCaptureKindCamera);
  gate.AppUnbound();
  gate.KindUnbound(kCaptureKindMicrophone);
  EXPECT_FALSE(gate.Take());
  gate.ViewEnded(CaptureEndReason::kViewClosed);
  gate.KindUnbound(kCaptureKindCamera);
  EXPECT_EQ(CaptureEndReason::kUnbound, gate.Take());
  EXPECT_FALSE(gate.Take());

  // Guest kinds may unbind before the view's ending is known.
  UnboundGate guest(kCaptureKindDisplayVideo);
  guest.KindUnbound(kCaptureKindDisplayVideo);
  EXPECT_FALSE(guest.Take());
  guest.ViewEnded(CaptureEndReason::kDisconnected);
  guest.ViewEnded(CaptureEndReason::kViewClosed);
  EXPECT_EQ(CaptureEndReason::kDisconnected, guest.Take());
}

// v3 section 2, row 1: a view is bound once; after its binding released it
// (after OnUnbound) it can be bound again.
TEST(PublicCaptureModelTest, ARegularViewIsBoundOnceAtATime) {
  CaptureBindingRegistry registry;
  EXPECT_TRUE(registry.Claim(7));
  EXPECT_FALSE(registry.Claim(7));
  EXPECT_TRUE(registry.Claim(8));
  registry.Release(7);
  EXPECT_TRUE(registry.Claim(7));
}

// Records the feed operations a test runs, by stream ID, in order.
class RecordingFeed final : public GuestCaptureFeed {
 public:
  explicit RecordingFeed(std::vector<uint64_t>* log) : log_(log) {}
  bool WriteFrame(uint64_t, VideoFrameFormat, base::span<const GuestVideoPlane>,
                  base::TimeTicks) override {
    return false;
  }
  bool SetMuted(uint64_t stream_id, bool) override {
    log_->push_back(stream_id);
    return true;
  }
  bool SetCameraCatalog(std::vector<CameraCatalogEntry>) override { return false; }
  bool SetMicrophoneCatalog(std::vector<MicrophoneDevice>) override {
    return false;
  }
  bool EndStream(uint64_t) override { return false; }
  bool FailStream(uint64_t) override { return false; }
  AudioWriteResult WriteAudio(uint64_t, const float*, size_t, base::TimeTicks,
                              uint32_t) override {
    return AudioWriteResult::kEnded;
  }
  void Unbind() override {}
  bool RevokeGrants(uint64_t, uint32_t) override { return false; }
  bool SetPlayoutReference(scoped_refptr<PlayoutReferenceFront>) override {
    return false;
  }

 private:
  raw_ptr<std::vector<uint64_t>> log_;
};

GuestFeedQueue::Operation Mute(uint64_t stream_id) {
  return base::BindOnce(
      [](uint64_t id, GuestCaptureFeed& feed) { feed.SetMuted(id, true); },
      stream_id);
}

// Operations before the guest accepted the binding wait for the feed and
// then run in order, before later ones.
TEST(PublicCaptureModelTest, FeedOperationsWaitForTheFeedInOrder) {
  std::vector<uint64_t> log;
  GuestFeedQueue queue;
  queue.Run(Mute(1));
  queue.Run(Mute(2));
  EXPECT_TRUE(log.empty());
  queue.Ready(std::make_shared<RecordingFeed>(&log));
  queue.Run(Mute(3));
  EXPECT_EQ((std::vector<uint64_t>{1, 2, 3}), log);
  std::vector<uint64_t> other;
  queue.Ready(std::make_shared<RecordingFeed>(&other));  // Once only.
  queue.Run(Mute(4));
  EXPECT_EQ((std::vector<uint64_t>{1, 2, 3, 4}), log);
  EXPECT_TRUE(other.empty());
}

// After a failed bind, queued and later operations are dropped.
TEST(PublicCaptureModelTest, FeedOperationsAfterAFailedBindAreDropped) {
  std::vector<uint64_t> log;
  GuestFeedQueue queue;
  queue.Run(Mute(1));
  queue.Ready(nullptr);
  queue.Run(Mute(2));
  queue.Ready(std::make_shared<RecordingFeed>(&log));
  queue.Run(Mute(3));
  EXPECT_TRUE(log.empty());
}

}  // namespace
}  // namespace alloy::capture
