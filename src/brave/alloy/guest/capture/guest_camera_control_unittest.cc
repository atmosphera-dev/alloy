// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_camera_control.h"

#include "base/functional/bind.h"
#include "brave/alloy/guest/capture/guest_display_control.h"
#include "brave/alloy/guest/capture/guest_microphone_control.h"
#include "brave/alloy/guest/session/extensions.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{2, 3, 4, 5};
const VideoStreamFormat kNv12{{160, 96, VideoPixelFormat::kNv12}, 10.0f};
const VideoStreamFormat kYuy2{{640, 480, VideoPixelFormat::kYuy2}, 29.97f};

TEST(GuestCameraControlTest, CatalogRoundTripsAndRejectsDamage) {
  const std::vector<CameraCatalogEntry> catalog = {
      {"front", "Front camera", "group", {kNv12, kYuy2}},
      {"rear", "Rear camera", "", {kYuy2}}};
  std::string payload;
  ASSERT_TRUE(PackCameraCatalog(catalog, &payload));
  const auto parsed = UnpackCameraCatalog(payload);
  ASSERT_TRUE(parsed);
  ASSERT_EQ(2u, parsed->size());
  EXPECT_EQ("front", (*parsed)[0].id);
  EXPECT_EQ("Front camera", (*parsed)[0].label);
  EXPECT_EQ("group", (*parsed)[0].group_id);
  EXPECT_EQ((std::vector{kNv12, kYuy2}), (*parsed)[0].formats);
  EXPECT_EQ(std::vector{kYuy2}, (*parsed)[1].formats);
  ASSERT_TRUE(PackCameraCatalog({}, &payload));
  EXPECT_TRUE(UnpackCameraCatalog(payload) && UnpackCameraCatalog(payload)->empty());
  EXPECT_FALSE(UnpackCameraCatalog(payload + "x"));
  EXPECT_FALSE(UnpackCameraCatalog("garbage"));
}

TEST(GuestCameraControlTest, RequestConsentAndEndsRoundTrip) {
  std::string payload;
  DeviceRequestInfo info;
  info.owner = kOwner;
  info.origin = "https://a.test";
  info.embedding_origin = "https://b.test";
  info.user_gesture = true;
  info.cameras = {"front", "rear"};
  info.requested = {{}, false, {"rear"}, true};
  info.catalog_generation = 7;
  ASSERT_TRUE(PackDeviceRequest(info, &payload));
  const auto request = UnpackDeviceRequest(payload);
  ASSERT_TRUE(request);
  EXPECT_EQ(kOwner, request->owner);
  EXPECT_EQ("https://a.test", request->origin);
  EXPECT_EQ("https://b.test", request->embedding_origin);
  EXPECT_FALSE(request->main_frame);
  EXPECT_TRUE(request->user_gesture);
  EXPECT_TRUE(request->microphones.empty());
  EXPECT_EQ((std::vector<std::string>{"front", "rear"}), request->cameras);
  // Decision (f): the requested devices, their exactness and the catalog
  // generation reach the app.
  EXPECT_EQ(info.requested, request->requested);
  EXPECT_EQ(7u, request->catalog_generation);
  // No candidate to grant.
  ASSERT_TRUE(PackCaptureControl(
      kOwner, {"o", "e", "1", "1", "", "", "", "0", "", "0", "1"}, &payload));
  EXPECT_FALSE(UnpackDeviceRequest(payload));

  ASSERT_TRUE(PackDeviceConsent(kOwner, {}, &payload));
  const auto deny = UnpackDeviceConsent(payload);
  ASSERT_TRUE(deny);
  EXPECT_EQ(kOwner, deny->first);
  EXPECT_EQ(DeviceSelection(), deny->second);

  ASSERT_TRUE(PackCameraRequestEnd(
      {kOwner, CaptureRequestOutcome::kCancelled, CaptureEndReason::kViewClosed},
      &payload));
  const auto ended = UnpackCameraRequestEnd(payload);
  ASSERT_TRUE(ended);
  EXPECT_EQ(CaptureRequestOutcome::kCancelled, ended->outcome);
  EXPECT_EQ(CaptureEndReason::kViewClosed, ended->reason);
  ASSERT_TRUE(PackCaptureControl(kOwner, {"4", "0"}, &payload));
  EXPECT_FALSE(UnpackCameraRequestEnd(payload));  // Unknown outcome.

  ASSERT_TRUE(PackCameraEnd({kOwner, CaptureEndReason::kProtocolFault}, &payload));
  ASSERT_TRUE(UnpackCameraEnd(payload));
  EXPECT_EQ(CaptureEndReason::kProtocolFault, UnpackCameraEnd(payload)->reason);
  ASSERT_TRUE(PackCaptureControl(kOwner, {"12"}, &payload));
  EXPECT_FALSE(UnpackCameraEnd(payload));  // Unknown reason.
}

TEST(GuestCameraControlTest, StartAnswersAndMuteRoundTrip) {
  std::string payload;
  ASSERT_TRUE(PackCameraStart({kOwner, "front", kNv12, {kNv12, kYuy2}, 9},
                              &payload));
  const auto start = UnpackCameraStart(payload);
  ASSERT_TRUE(start);
  EXPECT_EQ("front", start->device);
  EXPECT_EQ(kNv12, start->requested_format);
  EXPECT_EQ((std::vector{kNv12, kYuy2}), start->formats);
  EXPECT_EQ(9u, start->request_id);
  // The requested format must be one of the frozen device formats.
  ASSERT_TRUE(PackCameraStart({kOwner, "front", kNv12, {kYuy2}, 9}, &payload));
  EXPECT_FALSE(UnpackCameraStart(payload));

  ASSERT_TRUE(PackCameraStarted(kOwner, {kYuy2, 4}, &payload));
  const auto started = UnpackCameraStarted(payload);
  ASSERT_TRUE(started);
  EXPECT_EQ((VideoStartSettings{kYuy2, 4}), started->second);

  ASSERT_TRUE(PackCameraFail(kOwner, CaptureStartFailure::kNotFound, &payload));
  ASSERT_TRUE(UnpackCameraFail(payload));
  EXPECT_EQ(CaptureStartFailure::kNotFound, UnpackCameraFail(payload)->second);

  ASSERT_TRUE(PackCameraMute(kOwner, true, &payload));
  ASSERT_TRUE(UnpackCameraMute(payload));
  EXPECT_TRUE(UnpackCameraMute(payload)->second);
  ASSERT_TRUE(PackCaptureControl(kOwner, {"2"}, &payload));
  EXPECT_FALSE(UnpackCameraMute(payload));
}

TEST(GuestCameraControlTest, FrameNoticeAndCreditRoundTrip) {
  std::string payload;
  const CameraFrameNotice frame{{kOwner, 7, 1}, kNv12.frame, 123456};
  ASSERT_TRUE(PackCameraFrame(frame, &payload));
  const auto parsed = UnpackCameraFrame(payload);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(frame.credit, parsed->credit);
  EXPECT_EQ(frame.format, parsed->format);
  EXPECT_EQ(frame.session_us, parsed->session_us);
  EXPECT_EQ(VideoColorSpace::kBt709Limited, parsed->color_space);
  ASSERT_TRUE(PackCameraFrame({{kOwner, 0, 1}, kNv12.frame, 1}, &payload));
  EXPECT_FALSE(UnpackCameraFrame(payload));  // Token zero is never issued.
  // The app's colour space travels with the frame; unknown ones are refused.
  ASSERT_TRUE(PackCameraFrame(
      {{kOwner, 7, 1}, kNv12.frame, 1, VideoColorSpace::kBt601Full}, &payload));
  ASSERT_TRUE(UnpackCameraFrame(payload));
  EXPECT_EQ(VideoColorSpace::kBt601Full, UnpackCameraFrame(payload)->color_space);
  ASSERT_TRUE(PackCaptureControl(kOwner, {"7", "1", "16", "8", "1", "1", "4"},
                                 &payload));
  EXPECT_FALSE(UnpackCameraFrame(payload));

  ASSERT_TRUE(PackCameraCredit(frame.credit, &payload));
  EXPECT_EQ(frame.credit, UnpackCameraCredit(payload));
}

TEST(GuestCameraControlTest, OnlyEndingsBypassOuterOwnerChecks) {
  EXPECT_TRUE(IsCaptureEndEvent(kDeviceRequestEnded));
  EXPECT_FALSE(IsCaptureEndEvent(kDeviceRequest));
  EXPECT_FALSE(IsCaptureEndEvent(kDeviceConsent));
  EXPECT_TRUE(IsCaptureEndEvent(kMicrophoneEnd));
  EXPECT_TRUE(IsCaptureEndEvent(kMicrophoneUnbound));
  EXPECT_FALSE(IsCaptureEndEvent(kMicrophoneStop));
  EXPECT_TRUE(IsCaptureEndEvent(kCameraEnd));
  EXPECT_TRUE(IsCaptureEndEvent(kCameraUnbound));
  EXPECT_FALSE(IsCaptureEndEvent(kCameraStart));
}

// PR #37 #6/#8: every Feature::kCapture operation is view-scoped (capture
// hosts/brokers enforce exact inner stream/document ticket ownership), so
// cancelled or HTTP 204 navigations changing outer owner_ never cancel
// in-flight capture packet replies or release mapped frame slots early.
TEST(GuestCaptureControlTest, BindingCallsAreTheViewScopedOnes) {
  using guest::Feature;
  for (const char* operation : {guest::kCaptureClockOperation, kMicrophoneCatalog,
                                kCameraCatalog, kDisplayBind, kCaptureUnbind,
                                kCaptureRevoke, kDeviceConsent, kMicrophoneFail,
                                kMicrophonePacket, kMicrophoneStop,
                                kMicrophoneMute, kCameraStarted, kCameraFail,
                                kCameraStop, kDisplayConsent, kDisplayStarted,
                                kDisplayStop, kDisplayAudioPacket,
                                guest::kCameraFrameOperation,
                                guest::kDisplayFrameOperation,
                                guest::kMicrophoneRingOperation,
                                guest::kDisplayAudioRingOperation}) {
    EXPECT_TRUE(guest::IsViewScopedCall(Feature::kCapture, operation)) << operation;
    EXPECT_FALSE(guest::IsViewScopedCall(Feature::kMedia, operation)) << operation;
    EXPECT_FALSE(guest::IsViewScopedCall(Feature::kStream, operation)) << operation;
  }
  EXPECT_FALSE(guest::IsViewScopedCall(Feature::kCapture, ""));
}

// Clarification 8: the guest answers an unbind only after the "-unbound"
// event of every kind it had bound, and keeps the unbinds' order.
TEST(GuestCaptureControlTest, UnbindIsAnsweredAfterItsKindsUnbound) {
  CaptureUnbindAnswers answers;
  std::vector<std::string> log;
  auto answer = [&log](std::string name) {
    return base::BindOnce([](std::vector<std::string>* log,
                             std::string name) { log->push_back(name); },
                          &log, std::move(name));
  };
  // Nothing bound: answered at once.
  answers.Add({}, answer("empty"));
  EXPECT_EQ(std::vector<std::string>{"empty"}, log);
  answers.Add({kMicrophoneUnbound, kCameraUnbound}, answer("first"));
  answers.Add({kMicrophoneUnbound}, answer("second"));
  answers.Add({}, answer("third"));  // Waits for the earlier ones.
  answers.Unbound(kDisplayUnbound);  // Not awaited: ignored.
  answers.Unbound(kDeviceRequestEnded);
  answers.Unbound(kMicrophoneUnbound);  // Counts for "first".
  EXPECT_EQ(std::vector<std::string>{"empty"}, log);
  answers.Unbound(kCameraUnbound);
  EXPECT_EQ((std::vector<std::string>{"empty", "first"}), log);
  answers.Unbound(kMicrophoneUnbound);
  EXPECT_EQ((std::vector<std::string>{"empty", "first", "second", "third"}), log);
  // The view closes: pending unbinds are answered, in order.
  answers.Add({kDisplayUnbound}, answer("fourth"));
  answers.Add({}, answer("fifth"));
  EXPECT_EQ(4u, log.size());
  answers.Flush();
  EXPECT_EQ((std::vector<std::string>{"empty", "first", "second", "third",
                                      "fourth", "fifth"}),
            log);
}

TEST(GuestCaptureControlTest, RevokeRoundTripsOnlyAValidDocumentAndKinds) {
  std::string payload;
  ASSERT_TRUE(PackCaptureRevoke({7, kCaptureKindCamera | kCaptureKindDisplayAudio},
                                &payload));
  EXPECT_EQ((CaptureRevoke{7, kCaptureKindCamera | kCaptureKindDisplayAudio}),
            UnpackCaptureRevoke(payload));
  EXPECT_FALSE(PackCaptureRevoke({0, kCaptureKindCamera}, &payload));
  EXPECT_FALSE(PackCaptureRevoke({7, 0}, &payload));
  EXPECT_FALSE(PackCaptureRevoke({7, 1u << 4}, &payload));
  ASSERT_TRUE(guest::PackFields({"7", "16"}, &payload));
  EXPECT_FALSE(UnpackCaptureRevoke(payload));
  ASSERT_TRUE(guest::PackFields({"0", "1"}, &payload));
  EXPECT_FALSE(UnpackCaptureRevoke(payload));
}

TEST(GuestMicrophoneControlTest, CatalogRoundTripsAndRejectsDamage) {
  std::string payload;
  const std::vector<MicrophoneDevice> devices{{"mic", "Microphone", 1},
                                              {"stereo", "", 2}};
  ASSERT_TRUE(PackMicrophoneCatalog(devices, &payload));
  EXPECT_EQ(devices, UnpackMicrophoneCatalog(payload));
  ASSERT_TRUE(PackMicrophoneCatalog({}, &payload));
  EXPECT_EQ(std::vector<MicrophoneDevice>(), UnpackMicrophoneCatalog(payload));
  EXPECT_FALSE(UnpackMicrophoneCatalog("garbage"));
  ASSERT_TRUE(PackMicrophoneCatalog(devices, &payload));
  EXPECT_FALSE(UnpackMicrophoneCatalog(payload + "x"));
}

TEST(GuestMicrophoneControlTest, StartRoundTrip) {
  const guest::Owner owner{1, 2, 3, 4};
  std::string payload;
  ASSERT_TRUE(PackMicrophoneStart({owner, "m2", 2, 7}, &payload));
  const auto start = UnpackMicrophoneStart(payload);
  ASSERT_TRUE(start);
  EXPECT_EQ(owner, start->owner);
  EXPECT_EQ("m2", start->device);
  EXPECT_EQ(2, start->channels);
  EXPECT_EQ(7u, start->request_id);
  EXPECT_FALSE(PackMicrophoneStart({owner, "", 1, 7}, &payload));
  ASSERT_TRUE(PackCaptureControl(owner, {"m2", "3", "7"}, &payload));
  EXPECT_FALSE(UnpackMicrophoneStart(payload));
}

}  // namespace
}  // namespace alloy::capture
