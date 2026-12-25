// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/data_readiness.h"

#include <array>
#include <utility>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "base/version.h"
#include "brave/components/brave_shields/core/browser/ad_block_component_filters_provider.h"
#include "brave/components/brave_shields/core/browser/ad_block_filters_provider_manager.h"
#include "brave/components/brave_shields/core/browser/ad_block_load_epoch.h"
#include "brave/components/brave_shields/core/browser/filter_list_catalog_entry.h"
#include "brave/components/brave_shields/core/common/adblock/rs/src/lib.rs.h"
#include "brave/components/query_filter/browser/query_filter_component_installer.h"
#include "crypto/sha2.h"
#include "testing/gtest/include/gtest/gtest.h"

// The native component provider exposes its delivery hook to this fixture.
class AdBlockComponentFiltersProviderTest : public testing::Test {
 protected:
  void AppendList(const base::FilePath& directory,
                  rust::Box<adblock::FilterSet>& filters) {
    constexpr std::array<uint8_t, crypto::kSHA256Length> key{};
    brave_shields::AdBlockFiltersProviderManager manager(false);
    brave_shields::AdBlockComponentFiltersProvider provider(
        nullptr, &manager, key, "Bundled filters", 0, true);
    provider.OnComponentReady(directory);
    base::test::TestFuture<
        base::OnceCallback<void(rust::Box<adblock::FilterSet>*)>>
        parsed;
    provider.LoadFilterSet(parsed.GetCallback());
    parsed.Take().Run(&filters);
  }

  base::test::TaskEnvironment task_environment_;
};

TEST_F(AdBlockComponentFiltersProviderTest, DistinguishesEmptyMissingAndInvalid) {
  base::ScopedTempDir directory;
  ASSERT_TRUE(directory.CreateUniqueTempDir());
  const auto list = directory.GetPath().AppendASCII("list.txt");

  auto non_bundled = adblock::new_filter_set(false);
  non_bundled->add_filter_list({'|', '|', 'x', '^'});
  EXPECT_EQ(adblock::BundledFilters::Absent, non_bundled->bundled_filters());

  auto missing = adblock::new_filter_set(false);
  AppendList(directory.GetPath(), missing);
  EXPECT_EQ(adblock::BundledFilters::Rejected, missing->bundled_filters());

  ASSERT_TRUE(base::WriteFile(list, ""));
  auto empty = adblock::new_filter_set(false);
  AppendList(directory.GetPath(), empty);
  EXPECT_EQ(adblock::BundledFilters::Accepted, empty->bundled_filters());
  ASSERT_TRUE(base::WriteFile(list, std::string_view("\xff")));
  AppendList(directory.GetPath(), empty);
  EXPECT_EQ(adblock::BundledFilters::Rejected, empty->bundled_filters());

  ASSERT_TRUE(base::WriteFile(list, "||example.test^"));
  AppendList(directory.GetPath(), empty);
  EXPECT_EQ(adblock::BundledFilters::Rejected, empty->bundled_filters());
}

namespace alloy::status {
namespace {

TEST(NativeDataReadinessTest, CustomEvidenceRequiresAParsedCustomRule) {
  auto filters = adblock::new_filter_set(false);
  filters->add_bundled_filter_list({'|', '|', 'x', '^'}, 0, true);
  filters->add_custom_filter_list({'!', 'c', 'o', 'm', 'm', 'e', 'n', 't'}, 255);
  filters->add_custom_filter_list({0xff}, 255);
  EXPECT_FALSE(filters->load_evidence().custom_rules);
  EXPECT_EQ(filters->load_evidence().bundled, adblock::BundledFilters::Accepted);
  filters->add_custom_filter_list({'|', '|', 'y', '^'}, 255);
  EXPECT_TRUE(filters->load_evidence().custom_rules);
  EXPECT_FALSE(adblock::new_filter_set(false)->load_evidence().custom_rules);
}

TEST(NativeDataReadinessTest, CommittedCustomEvidenceSurvivesEpochInvalidation) {
  auto filters = adblock::new_filter_set(false);
  filters->add_custom_filter_list({'|', '|', 'x', '^'}, 255);
  brave_shields::AdBlockLoadEpoch epoch;
  std::optional<bool> committed_rules;
  ASSERT_TRUE(epoch.Publish(
      [&] { committed_rules = filters->load_evidence().custom_rules; }));
  epoch.Revoke();

  CustomFilterReadiness readiness;
  EXPECT_FALSE(
      readiness.RecordEnginePublication(committed_rules, epoch.current()));
  EXPECT_TRUE(readiness.active());
  EXPECT_TRUE(readiness.RecordEnginePublication(std::nullopt, true));
  EXPECT_TRUE(readiness.active());
  EXPECT_TRUE(readiness.RecordEnginePublication(false, true));
  EXPECT_FALSE(readiness.active());
}

TEST(NativeDataReadinessTest, EmptyResourceListParses) {
  bool parsed = false;
  auto storage = adblock::new_resource_storage_with_status("[]", parsed);
  EXPECT_TRUE(parsed);
  EXPECT_FALSE(adblock::has_resource_for_testing(*storage, "missing.js"));
}

TEST(NativeDataReadinessTest, MalformedResourceListFallsBackButFailsReadiness) {
  for (const char* input : {"", "{}", "[", "[{}]", "[\"\xff\"]"}) {
    bool parsed = true;
    auto storage = adblock::new_resource_storage_with_status(input, parsed);
    EXPECT_FALSE(parsed);
    EXPECT_FALSE(adblock::has_resource_for_testing(*storage, "missing.js"));
  }
}

TEST(NativeDataReadinessTest, EmptyCatalogIsAccepted) {
  bool accepted = false;
  EXPECT_TRUE(brave_shields::FilterListCatalogFromJSON("[]", &accepted).empty());
  EXPECT_TRUE(accepted);
}

TEST(NativeDataReadinessTest, InvalidCatalogIsNotReportedAsReady) {
  for (const char* input : {"", "{}", "[", "[{}]"}) {
    bool accepted = true;
    EXPECT_TRUE(
        brave_shields::FilterListCatalogFromJSON(input, &accepted).empty());
    EXPECT_FALSE(accepted);
  }
}

TEST(NativeDataReadinessTest, QueryFilterReadinessFollowsTheInstalledParser) {
  base::test::TaskEnvironment task_environment;
  base::ScopedTempDir bundle;
  ASSERT_TRUE(bundle.CreateUniqueTempDir());
  const auto rules = bundle.GetPath().AppendASCII("query-filter.json");
  static DataReadiness& readiness = []() -> DataReadiness& {
    auto& process_readiness = ProcessDataReadiness();
    process_readiness.SetDirectoryState(DirectoryState::kAccepted);
    return process_readiness;
  }();
  component_updater::QueryFilterComponentInstallerPolicy policy;
  const base::Version chrome_version("158.0.8127.108");

  for (const auto& [contents, expected] :
       {std::pair{R"([{"include":["*://*/*"],"exclude":[],"params":["fbclid"]}])",
                  DataState::kReady},
        std::pair{"[]", DataState::kFailed},
        std::pair{"{}", DataState::kFailed}}) {
    ASSERT_TRUE(base::WriteFile(rules, contents));
    policy.ComponentReady(chrome_version, bundle.GetPath(), {});
    EXPECT_EQ(DataState::kLoading, readiness.GetSnapshot()
                                       .Get(DataProvider::kLocalDataFiles)
                                       .state);
    task_environment.RunUntilIdle();
    const auto result =
        readiness.GetSnapshot().Get(DataProvider::kLocalDataFiles);
    EXPECT_EQ(expected, result.state);
    EXPECT_NE(0u, result.generation);
    EXPECT_FALSE(result.version);
  }
  ASSERT_TRUE(base::DeleteFile(rules));
  policy.ComponentReady(chrome_version, bundle.GetPath(), {});
  task_environment.RunUntilIdle();
  EXPECT_EQ(DataState::kFailed, readiness.GetSnapshot()
                                    .Get(DataProvider::kLocalDataFiles)
                                    .state);
}

}  // namespace
}  // namespace alloy::status
