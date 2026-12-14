// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "third_party/blink/renderer/modules/mediastream/alloy_video_constraints.h"

#include "testing/gtest/include/gtest/gtest.h"

namespace blink {
namespace {

using Type = mojom::MediaStreamType;

TEST(AlloyVideoConstraintsTest, CameraMayRestartInAnotherCatalogFormat) {
  EXPECT_EQ(AlloyVideoConstraintsPathFor(Type::DEVICE_VIDEO_CAPTURE),
            AlloyVideoConstraintsPath::kDeviceFormats);
}

TEST(AlloyVideoConstraintsTest, DisplaysAdaptFramesAndNeverRestart) {
  for (Type type : {Type::DISPLAY_VIDEO_CAPTURE,
                    Type::DISPLAY_VIDEO_CAPTURE_THIS_TAB,
                    Type::DISPLAY_VIDEO_CAPTURE_SET,
                    Type::GUM_DESKTOP_VIDEO_CAPTURE,
                    Type::GUM_TAB_VIDEO_CAPTURE}) {
    EXPECT_EQ(AlloyVideoConstraintsPathFor(type),
              AlloyVideoConstraintsPath::kAdaptFrames)
        << type;
  }
}

TEST(AlloyVideoConstraintsTest, NoOtherSourceRestarts) {
  for (Type type : {Type::NO_SERVICE, Type::DEVICE_AUDIO_CAPTURE,
                    Type::DISPLAY_AUDIO_CAPTURE}) {
    EXPECT_EQ(AlloyVideoConstraintsPathFor(type),
              AlloyVideoConstraintsPath::kAdaptFrames)
        << type;
  }
}

TEST(AlloyVideoConstraintsTest, DisplayVideoTypesIncludePreferCurrentTab) {
  EXPECT_TRUE(IsAlloyDisplayVideoType(Type::DISPLAY_VIDEO_CAPTURE));
  EXPECT_TRUE(IsAlloyDisplayVideoType(Type::DISPLAY_VIDEO_CAPTURE_THIS_TAB));
  for (Type type : {Type::NO_SERVICE, Type::DEVICE_AUDIO_CAPTURE,
                    Type::DEVICE_VIDEO_CAPTURE, Type::DISPLAY_AUDIO_CAPTURE,
                    Type::DISPLAY_VIDEO_CAPTURE_SET,
                    Type::GUM_DESKTOP_VIDEO_CAPTURE,
                    Type::GUM_TAB_VIDEO_CAPTURE}) {
    EXPECT_FALSE(IsAlloyDisplayVideoType(type)) << type;
  }
}

}  // namespace
}  // namespace blink
