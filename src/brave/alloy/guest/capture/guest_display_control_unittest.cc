// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/guest_display_control.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr guest::Owner kOwner{3, 4, 5, 6};
const DisplaySource kWindow{"node-7", "Editor", DisplaySurface::kWindow};

TEST(GuestDisplayControlTest, RequestRoundTripsEveryField) {
  DisplayRequestInfo info;
  info.owner = kOwner;
  info.origin = "https://a.test";
  info.embedding_origin = "https://b.test";
  info.main_frame = false;
  info.user_gesture = true;
  info.audio_requested = true;
  std::string payload;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  auto back = UnpackDisplayRequest(payload);
  ASSERT_TRUE(back);
  EXPECT_EQ(kOwner, back->owner);
  EXPECT_EQ("https://a.test", back->origin);
  EXPECT_EQ("https://b.test", back->embedding_origin);
  EXPECT_FALSE(back->main_frame);
  EXPECT_TRUE(back->user_gesture);
  EXPECT_TRUE(back->audio_requested);
  EXPECT_FALSE(back->preferred_surface);
  info.preferred_surface = DisplaySurface::kBrowser;
  ASSERT_TRUE(PackDisplayRequest(info, &payload));
  EXPECT_EQ(DisplaySurface::kBrowser, UnpackDisplayRequest(payload)->preferred_surface);
}

TEST(GuestDisplayControlTest, ConsentCarriesSelectionOrDenial) {
  std::string payload;
  ASSERT_TRUE(PackDisplayConsent(kOwner, DisplaySelection{kWindow, true}, &payload));
  auto allow = UnpackDisplayConsent(payload);
  ASSERT_TRUE(allow && allow->second);
  EXPECT_EQ(kOwner, allow->first);
  EXPECT_EQ(kWindow, allow->second->source);
  EXPECT_TRUE(allow->second->with_audio);
  ASSERT_TRUE(PackDisplayConsent(kOwner, std::nullopt, &payload));
  auto deny = UnpackDisplayConsent(payload);
  ASSERT_TRUE(deny);
  EXPECT_FALSE(deny->second);
  // An empty source ID is not a selection.
  EXPECT_FALSE(PackDisplayConsent(
      kOwner, DisplaySelection{{"", "x", DisplaySurface::kMonitor}, false},
      &payload));
}

TEST(GuestDisplayControlTest, StartAndOwnerMessagesRejectMalformedInput) {
  std::string payload;
  ASSERT_TRUE(PackDisplayStart({kOwner, kWindow, 9}, &payload));
  auto start = UnpackDisplayStart(payload);
  ASSERT_TRUE(start);
  EXPECT_EQ(kOwner, start->owner);
  EXPECT_EQ(kWindow, start->source);
  EXPECT_EQ(9u, start->request_id);
  EXPECT_FALSE(UnpackDisplayStart("garbage"));
  ASSERT_TRUE(PackCaptureControl(kOwner, {"id", "label", "9", "9"}, &payload));
  EXPECT_FALSE(UnpackDisplayStart(payload));  // Unknown surface.
  ASSERT_TRUE(PackCaptureControl(kOwner, {"id", "label", "0", "0"}, &payload));
  EXPECT_FALSE(UnpackDisplayStart(payload));  // No request.
  ASSERT_TRUE(PackDisplayOwner(kOwner, &payload));
  EXPECT_EQ(kOwner, UnpackDisplayOwner(payload));
  ASSERT_TRUE(PackCaptureControl({0, 4, 5, 6}, {}, &payload));
  EXPECT_FALSE(UnpackDisplayOwner(payload));
}

TEST(GuestDisplayControlTest, AudioRingCarriesOnlyValidStartedSettings) {
  std::string payload;
  ASSERT_TRUE(PackDisplayAudioRing(kOwner, {2, 16}, &payload));
  const auto ring = UnpackDisplayAudioRing(payload);
  ASSERT_TRUE(ring);
  EXPECT_EQ(kOwner, ring->first);
  EXPECT_EQ((AudioStartSettings{2, 16}), ring->second);
  EXPECT_FALSE(PackDisplayAudioRing(kOwner, {3, 16}, &payload));
  EXPECT_FALSE(PackDisplayAudioRing(kOwner, {1, 7}, &payload));
  ASSERT_TRUE(PackCaptureControl(kOwner, {"2", "65"}, &payload));
  EXPECT_FALSE(UnpackDisplayAudioRing(payload));
  ASSERT_TRUE(PackCaptureControl(kOwner, {"0", "8"}, &payload));
  EXPECT_FALSE(UnpackDisplayAudioRing(payload));
  ASSERT_TRUE(PackCaptureControl(kOwner, {"x", "8"}, &payload));
  EXPECT_FALSE(UnpackDisplayAudioRing(payload));
  EXPECT_FALSE(UnpackDisplayAudioRing("garbage"));
}

}  // namespace
}  // namespace alloy::capture
