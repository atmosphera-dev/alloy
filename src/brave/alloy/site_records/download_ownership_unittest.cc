// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Chrome services that hold a profile or number downloads, in contexts that
// ProfileManager does not own and that have no parent to ask.
#include <memory>

#include "chrome/browser/profiles/keep_alive/profile_keep_alive_types.h"
#include "chrome/browser/profiles/keep_alive/scoped_profile_keep_alive.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/test/base/testing_browser_process.h"
#include "chrome/test/base/testing_profile.h"
#include "chrome/test/base/testing_profile_manager.h"
#include "content/public/test/browser_task_environment.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {

constexpr auto kOrigin = ProfileKeepAliveOrigin::kNotification;

class DownloadOwnershipTest : public testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(manager_.SetUp()); }

  // A context as Alloy creates them: ProfileManager never hears of it.
  static std::unique_ptr<TestingProfile> Unmanaged() {
    auto profile = TestingProfile::Builder().Build();
    profile->set_lifecycle_state(Profile::LifecycleState::kNotRegistered);
    return profile;
  }

  content::BrowserTaskEnvironment tasks_;
  TestingProfileManager manager_{TestingBrowserProcess::GetGlobal()};
};

TEST_F(DownloadOwnershipTest, KeepAliveLeavesUnmanagedProfilesToTheirOwner) {
  auto profile = Unmanaged();
  auto acquired = ScopedProfileKeepAlive::TryAcquire(profile.get(), kOrigin);
  ASSERT_TRUE(acquired);
  EXPECT_EQ(profile.get(), acquired->profile());
  ScopedProfileKeepAlive constructed(profile.get(), kOrigin);
  // Releasing after the owner destroyed the profile is not an error either.
  profile.reset();
  EXPECT_EQ(nullptr, acquired->profile());
  acquired.reset();
}

TEST_F(DownloadOwnershipTest, KeepAliveStillCountsManagedProfiles) {
  auto* profile = manager_.CreateTestingProfile("managed");
  auto* profiles = manager_.profile_manager();
  auto held = ScopedProfileKeepAlive::TryAcquire(profile, kOrigin);
  ASSERT_TRUE(held);
  EXPECT_TRUE(profiles->HasKeepAliveForTesting(profile, kOrigin));
  // A keep-alive that began unmanaged must not release somebody else's.
  profile->set_lifecycle_state(Profile::LifecycleState::kNotRegistered);
  auto unmanaged = ScopedProfileKeepAlive::TryAcquire(profile, kOrigin);
  profile->set_lifecycle_state(Profile::LifecycleState::kRegistered);
  unmanaged.reset();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(profiles->HasKeepAliveForTesting(profile, kOrigin));
}

}  // namespace
}  // namespace alloy::site_records
