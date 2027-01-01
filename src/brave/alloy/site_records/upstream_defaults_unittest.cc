// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "base/alloy/buildflags.h"
#include "base/check.h"
#include "base/debug/dump_without_crashing.h"
#include "base/feature_list.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/not_fatal_until.h"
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

// Chromium ships a check of a later version as not fatal. The product does the
// same; verification builds end at once, so that our own rounds find it.
TEST(ChecksOfALaterVersionTest, EndOnlyVerificationBuilds) {
#if BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
  EXPECT_DEATH_IF_SUPPORTED(CHECK(false, base::NotFatalUntil::M235), "");
#else
  CHECK(false, base::NotFatalUntil::M235);
#endif
}

TEST(ChecksOfALaterVersionTest, EndEveryBuildFromTheirVersionOn) {
  EXPECT_DEATH_IF_SUPPORTED(CHECK(false, base::NotFatalUntil::M158), "");
  EXPECT_DEATH_IF_SUPPORTED(CHECK(false), "");
}

#if !BUILDFLAG(ALLOY_ENABLE_DIAGNOSTIC_LOGGING)
int g_dumps = 0;

// Not even when something asks for a dump and there is a place to write to.
TEST(ChecksOfALaterVersionTest, LeaveNoTraceInTheProduct) {
  base::ScopedTempDir folder;
  ASSERT_TRUE(folder.CreateUniqueTempDir());
  base::FilePath before;
  ASSERT_TRUE(base::GetCurrentDirectory(&before));
  ASSERT_TRUE(base::SetCurrentDirectory(folder.GetPath()));
  g_dumps = 0;
  base::debug::SetDumpWithoutCrashingFunction([] { ++g_dumps; });
  testing::internal::CaptureStderr();
  testing::internal::CaptureStdout();
  CHECK(false, base::NotFatalUntil::M235) << "a line";
  EXPECT_EQ(testing::internal::GetCapturedStdout(), "");
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "");
  EXPECT_EQ(g_dumps, 0);
  base::debug::SetDumpWithoutCrashingFunction(nullptr);
  EXPECT_TRUE(base::IsDirectoryEmpty(folder.GetPath()));
  EXPECT_TRUE(base::SetCurrentDirectory(before));
}
#endif

}  // namespace
}  // namespace alloy::site_records
