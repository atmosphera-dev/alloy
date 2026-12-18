// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/libcef/browser/alloy/alloy_runtime_style.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

TEST(ApiCompatibilityRuntimeStyleTest, RejectsChromeHostedCreation) {
  EXPECT_FALSE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_DEFAULT));
  EXPECT_FALSE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_CHROME));
  EXPECT_TRUE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_ALLOY));
}

TEST(ApiCompatibilityRuntimeStyleTest, WindowlessCreationKeepsAlloyStyle) {
  EXPECT_TRUE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_DEFAULT, true));
  EXPECT_TRUE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_CHROME, true));
  EXPECT_TRUE(alloy::IsRuntimeStyleSupported(CEF_RUNTIME_STYLE_ALLOY, true));
}

}  // namespace
