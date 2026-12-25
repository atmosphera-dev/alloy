// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Chrome services that hold a profile or number downloads, in contexts that
// ProfileManager does not own and that have no parent to ask.
#include <memory>

#include "base/test/test_future.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "chrome/browser/download/chrome_download_manager_delegate.h"
#include "chrome/browser/download/download_core_service.h"
#include "chrome/browser/download/download_core_service_factory.h"
#include "chrome/browser/notifications/metrics/notification_metrics_logger_factory.h"
#include "chrome/browser/notifications/notification_platform_bridge.h"
#include "chrome/browser/profiles/keep_alive/profile_keep_alive_types.h"
#include "chrome/browser/profiles/keep_alive/scoped_profile_keep_alive.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/create_browser_window.h"
#include "chrome/test/base/testing_browser_process.h"
#include "chrome/test/base/testing_profile.h"
#include "chrome/test/base/testing_profile_manager.h"
#include "components/download/public/common/download_item.h"
#include "content/public/browser/download_manager.h"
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
  static uint32_t NextId(Profile* profile) {
    ChromeDownloadManagerDelegate delegate(profile);
    base::test::TestFuture<uint32_t> id;
    delegate.GetNextId(id.GetCallback());
    EXPECT_TRUE(id.IsReady());
    const uint32_t result = id.Get();
    delegate.Shutdown();
    return result;
  }
  static DownloadCoreService* Downloads(Profile* profile) {
    return DownloadCoreServiceFactory::GetForBrowserContext(profile);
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

TEST_F(DownloadOwnershipTest, NoDiskContextsNumberDownloadsWithoutTheirParent) {
  auto parent = TestingProfile::Builder().Build();
  RequestContextPolicy::AttachStateless(*parent, NetworkState::kKeep);
  auto* memory = TestingProfile::Builder().BuildOffTheRecord(
      parent.get(), Profile::OTRProfileID::CreateUniqueForTesting());
  RequestContextPolicy::AttachMemory(*memory);
  auto* stateless = TestingProfile::Builder().BuildOffTheRecord(
      parent.get(), Profile::OTRProfileID::CreateUniqueForTesting());
  RequestContextPolicy::AttachStateless(*stateless, NetworkState::kCut);
  for (Profile* profile : {static_cast<Profile*>(memory),
                           static_cast<Profile*>(stateless),
                           static_cast<Profile*>(parent.get())}) {
    EXPECT_EQ(download::DownloadItem::kInvalidId, NextId(profile));
    EXPECT_FALSE(Downloads(parent.get())->HasCreatedDownloadManager());
  }
}

TEST_F(DownloadOwnershipTest, NoContextStartsChromesDownloadUi) {
  auto stateless = Unmanaged();
  RequestContextPolicy::AttachStateless(*stateless, NetworkState::kKeep);
  auto memory = Unmanaged();
  RequestContextPolicy::AttachMemory(*memory);
  auto other = Unmanaged();
  for (Profile* profile : {stateless.get(), memory.get(), other.get()}) {
    // Builds the real delegate, as the first download of a context does.
    auto* downloads = Downloads(profile);
    ASSERT_TRUE(downloads->GetDownloadManagerDelegate());
    EXPECT_TRUE(downloads->HasCreatedDownloadManager());
    EXPECT_EQ(nullptr, downloads->GetDownloadUIController());
    // TestingProfile's manager does not shut its delegate down.
    downloads->SetDownloadManagerDelegateForTesting(nullptr);
  }
}

TEST_F(DownloadOwnershipTest, NothingOpensAChromeWindowForAnUnmanagedProfile) {
  using Status = BrowserWindowInterface::CreationStatus;
  EXPECT_EQ(Status::kErrorProfileUnsuitable,
            GetBrowserWindowCreationStatusForProfile(*Unmanaged()));
  EXPECT_EQ(Status::kOk, GetBrowserWindowCreationStatusForProfile(
                             *manager_.CreateTestingProfile("managed")));
}

TEST_F(DownloadOwnershipTest, NotificationsFindTheContextThatShowedThem) {
  auto first = Unmanaged();
  auto second = Unmanaged();
  RequestContextPolicy::AttachMemory(*second);
  const auto first_id = NotificationPlatformBridge::GetProfileId(first.get());
  const auto second_id = NotificationPlatformBridge::GetProfileId(second.get());
  EXPECT_NE(first_id, second_id);
  auto load = [](const std::string& id) {
    base::test::TestFuture<Profile*> found;
    NotificationPlatformBridge::LoadProfile(id, false, found.GetCallback());
    EXPECT_TRUE(found.IsReady());
    return found.Get();
  };
  EXPECT_EQ(first.get(), load(first_id));
  EXPECT_EQ(second.get(), load(second_id));
  EXPECT_TRUE(NotificationMetricsLoggerFactory::GetForBrowserContext(second.get()));
  second.reset();
  EXPECT_EQ(nullptr, load(second_id));
  auto* managed = manager_.CreateTestingProfile("managed");
  EXPECT_EQ("managed", NotificationPlatformBridge::GetProfileId(managed));
}

TEST_F(DownloadOwnershipTest, OnlyOrdinaryProfilesWriteNotificationPictures) {
  auto memory = Unmanaged();
  RequestContextPolicy::AttachMemory(*memory);
  auto stateless = Unmanaged();
  RequestContextPolicy::AttachStateless(*stateless, NetworkState::kKeep);
  EXPECT_FALSE(NotificationPlatformBridge::MayWriteFiles(*memory));
  EXPECT_FALSE(NotificationPlatformBridge::MayWriteFiles(*stateless));
  EXPECT_TRUE(NotificationPlatformBridge::MayWriteFiles(
      *manager_.CreateTestingProfile("managed")));
}

}  // namespace
}  // namespace alloy::site_records
