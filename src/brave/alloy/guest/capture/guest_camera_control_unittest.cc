// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_camera_control.h"

#include "brave/alloy/guest/capture/guest_microphone_control.h"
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
  ASSERT_TRUE(PackCameraRequest({kOwner, "https://a.test", "https://b.test",
                                 false, true, {"front", "rear"}},
                                &payload));
  const auto request = UnpackCameraRequest(payload);
  ASSERT_TRUE(request);
  EXPECT_EQ(kOwner, request->owner);
  EXPECT_EQ("https://a.test", request->origin);
  EXPECT_EQ("https://b.test", request->embedding_origin);
  EXPECT_FALSE(request->main_frame);
  EXPECT_TRUE(request->user_gesture);
  EXPECT_EQ((std::vector<std::string>{"front", "rear"}), request->candidates);
  ASSERT_TRUE(PackCameraRequest({kOwner, "o", "e", true, true, {}}, &payload));
  EXPECT_FALSE(UnpackCameraRequest(payload));  // No candidate to grant.

  ASSERT_TRUE(PackCameraConsent(kOwner, "", &payload));
  const auto deny = UnpackCameraConsent(payload);
  ASSERT_TRUE(deny);
  EXPECT_EQ(kOwner, deny->first);
  EXPECT_TRUE(deny->second.empty());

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
  ASSERT_TRUE(PackCameraFrame({{kOwner, 0, 1}, kNv12.frame, 1}, &payload));
  EXPECT_FALSE(UnpackCameraFrame(payload));  // Token zero is never issued.

  ASSERT_TRUE(PackCameraCredit(frame.credit, &payload));
  EXPECT_EQ(frame.credit, UnpackCameraCredit(payload));
}

TEST(GuestCameraControlTest, OnlyEndingsBypassOuterOwnerChecks) {
  EXPECT_TRUE(IsCaptureEndEvent(kMicrophoneEnd));
  EXPECT_TRUE(IsCaptureEndEvent(kMicrophoneRequestEnded));
  EXPECT_TRUE(IsCaptureEndEvent(kMicrophoneUnbound));
  EXPECT_FALSE(IsCaptureEndEvent(kMicrophoneStop));
  EXPECT_TRUE(IsCaptureEndEvent(kCameraEnd));
  EXPECT_TRUE(IsCaptureEndEvent(kCameraRequestEnded));
  EXPECT_TRUE(IsCaptureEndEvent(kCameraUnbound));
  EXPECT_FALSE(IsCaptureEndEvent(kCameraRequest));
  EXPECT_FALSE(IsCaptureEndEvent(kCameraStart));
  EXPECT_FALSE(IsCaptureEndEvent(kMicrophoneConsent));
}

TEST(GuestMicrophoneControlTest, RequestAndStartRoundTrip) {
  const guest::Owner owner{1, 2, 3, 4};
  std::string payload;
  ASSERT_TRUE(PackMicrophoneRequest(
      {owner, "https://a.test", "https://b.test", false, true, {"m1", "m2"}},
      &payload));
  const auto request = UnpackMicrophoneRequest(payload);
  ASSERT_TRUE(request);
  EXPECT_EQ(owner, request->owner);
  EXPECT_EQ("https://a.test", request->origin);
  EXPECT_EQ("https://b.test", request->embedding_origin);
  EXPECT_FALSE(request->main_frame);
  EXPECT_TRUE(request->user_gesture);
  EXPECT_EQ((std::vector<std::string>{"m1", "m2"}), request->candidates);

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
