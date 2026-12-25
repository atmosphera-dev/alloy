// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "base/feature_list.h"
#include "components/contextual_tasks/public/features.h"
#include "components/universal_optout/features.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {

// Chromium 158 turned these on. Each starts a service with every profile that
// contacts Google or keeps a history of its own.
TEST(UpstreamDefaultsTest, ServicesAlloyLeavesOutStayOff) {
  EXPECT_FALSE(contextual_tasks::IsContextualTasksUIEnabled());
  EXPECT_FALSE(base::FeatureList::IsEnabled(
      universal_optout::features::kUniversalOptOut));
}

}  // namespace
}  // namespace alloy::site_records
