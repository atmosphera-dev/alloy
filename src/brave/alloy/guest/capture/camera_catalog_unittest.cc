// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/capture/camera_catalog.h"

#include <utility>

#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::capture {
namespace {

constexpr VideoStreamFormat kArgb{{160, 96, VideoPixelFormat::kArgb8888}, 10};
constexpr VideoStreamFormat kNv12{{160, 96, VideoPixelFormat::kNv12}, 10};
constexpr VideoStreamFormat kYuy2{{160, 96, VideoPixelFormat::kYuy2}, 10};

TEST(CameraCatalog, ConvertsNativeFormatsWithoutChangingGeometryOrRate) {
  for (const auto& [format, pixel_format] :
       {std::pair{kArgb, media::PIXEL_FORMAT_ARGB},
        std::pair{kNv12, media::PIXEL_FORMAT_NV12},
        std::pair{kYuy2, media::PIXEL_FORMAT_YUY2}}) {
    EXPECT_EQ(ToChromiumCameraFormat(format),
              media::VideoCaptureFormat(gfx::Size(160, 96), 10, pixel_format));
  }
}

TEST(CameraCatalog, FindsTheFormatChromiumRequests) {
  const VideoStreamFormat formats[] = {kArgb, kNv12};
  EXPECT_EQ(kNv12, FindCameraFormat(formats, *ToChromiumCameraFormat(kNv12)));
  EXPECT_FALSE(FindCameraFormat(formats, *ToChromiumCameraFormat(kYuy2)));
  EXPECT_FALSE(FindCameraFormat({}, *ToChromiumCameraFormat(kArgb)));
}

TEST(CameraCatalog, ResolvesExactFormatForTheSelectedDevice) {
  const CameraCatalogEntry catalog[] = {
      {"first", "First", "group", {kArgb}},
      {"second", "Second", "group", {kNv12}},
  };
  media::VideoCaptureFormat selected(gfx::Size(160, 96), 10,
                                      media::PIXEL_FORMAT_ARGB);
  EXPECT_EQ(ResolveCameraFormat(catalog, "first", selected), kArgb);
  EXPECT_FALSE(ResolveCameraFormat(catalog, "second", selected));
  EXPECT_FALSE(ResolveCameraFormat(catalog, "retired", selected));
  selected.pixel_format = media::PIXEL_FORMAT_NV12;
  EXPECT_EQ(ResolveCameraFormat(catalog, "second", selected), kNv12);
  selected.frame_rate = 5;
  EXPECT_FALSE(ResolveCameraFormat(catalog, "second", selected));
  selected.frame_rate = 10;
  selected.frame_size.SetSize(80, 48);
  EXPECT_FALSE(ResolveCameraFormat(catalog, "second", selected));
}

TEST(CameraCatalog, RejectsInvalidCatalogBeforeItCanReplaceTheOldOne) {
  CameraCatalogEntry catalog[] = {
      {"first", "First", "group", {kArgb}},
      {"second", "Second", "group", {kNv12}},
  };
  EXPECT_TRUE(IsValidCameraCatalog(catalog));
  catalog[1].id = "first";
  EXPECT_FALSE(IsValidCameraCatalog(catalog));
  catalog[1].id.clear();
  EXPECT_FALSE(IsValidCameraCatalog(catalog));
  catalog[1].id = "second";
  catalog[1].formats[0].frame.pixel_format = static_cast<VideoPixelFormat>(99);
  EXPECT_FALSE(IsValidCameraCatalog(catalog));
}

TEST(CameraCatalog, ListsTheDevicesANewCatalogRemoves) {
  const CameraCatalogEntry before[] = {
      {"first", "First", "group", {kArgb}},
      {"second", "Second", "group", {kNv12}},
      {"third", "Third", "group", {kYuy2}},
  };
  // "second" changes its formats and stays; "first" and "third" leave.
  const CameraCatalogEntry after[] = {
      {"second", "Second", "group", {kArgb, kYuy2}},
      {"fourth", "Fourth", "group", {kNv12}},
  };
  EXPECT_EQ(RemovedCameraIds(before, after),
            (std::vector<std::string>{"first", "third"}));
  EXPECT_EQ(RemovedCameraIds(before, {}),
            (std::vector<std::string>{"first", "second", "third"}));
  EXPECT_TRUE(RemovedCameraIds({}, after).empty());
  EXPECT_TRUE(RemovedCameraIds(after, after).empty());
}

TEST(CameraCatalog, ResolvesOnlyAlignedLiveCandidatesInRendererOrder) {
  const CameraCatalogEntry catalog[] = {
      {"first", "First", "group", {kArgb}},
      {"second", "Second", "group", {kNv12}},
  };
  const std::string reversed[] = {"second", "first"};
  const media::VideoCaptureFormat argb = *ToChromiumCameraFormat(kArgb);
  const media::VideoCaptureFormat nv12 = *ToChromiumCameraFormat(kNv12);
  const media::VideoCaptureFormat aligned[] = {nv12, argb};
  const auto selected = ResolveCameraCandidates(catalog, reversed, aligned);
  ASSERT_TRUE(selected);
  ASSERT_EQ(selected->size(), 2u);
  EXPECT_EQ((*selected)[0].id, "second");
  EXPECT_EQ((*selected)[0].format, kNv12);
  EXPECT_EQ((*selected)[1].id, "first");
  EXPECT_EQ((*selected)[1].format, kArgb);

  const media::VideoCaptureFormat swapped[] = {argb, nv12};
  EXPECT_FALSE(ResolveCameraCandidates(catalog, reversed, swapped));
  EXPECT_FALSE(ResolveCameraCandidates(catalog, reversed, {}));
  EXPECT_FALSE(ResolveCameraCandidates(base::span(catalog).first<1>(),
                                       reversed, aligned));
}

TEST(CameraCatalog, VisibleCatalogChangeIgnoresFormatsAndDetectsVisibleEdits) {
  const CameraCatalogEntry base[] = {
      {"first", "Front", "grp-a", {kArgb}},
      {"second", "Back", "grp-b", {kNv12}},
  };
  const CameraCatalogEntry same_formats_changed[] = {
      {"first", "Front", "grp-a", {kNv12, kYuy2}},
      {"second", "Back", "grp-b", {kArgb}},
  };
  const CameraCatalogEntry renamed[] = {
      {"first", "Front HD", "grp-a", {kArgb}},
      {"second", "Back", "grp-b", {kNv12}},
  };
  const CameraCatalogEntry group_changed[] = {
      {"first", "Front", "grp-c", {kArgb}},
      {"second", "Back", "grp-b", {kNv12}},
  };
  const CameraCatalogEntry reordered[] = {
      {"second", "Back", "grp-b", {kNv12}},
      {"first", "Front", "grp-a", {kArgb}},
  };
  const CameraCatalogEntry added[] = {
      {"first", "Front", "grp-a", {kArgb}},
      {"second", "Back", "grp-b", {kNv12}},
      {"third", "Desk", "grp-c", {kYuy2}},
  };
  EXPECT_FALSE(HasVisibleCameraCatalogChanged({}, {}));
  EXPECT_FALSE(HasVisibleCameraCatalogChanged(base, base));
  EXPECT_FALSE(HasVisibleCameraCatalogChanged(base, same_formats_changed));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged({}, base));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(base, {}));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(base, renamed));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(base, group_changed));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(base, reordered));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(base, added));
  EXPECT_TRUE(HasVisibleCameraCatalogChanged(added, base));
}

}  // namespace
}  // namespace alloy::capture
