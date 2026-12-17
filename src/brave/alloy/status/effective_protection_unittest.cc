// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/effective_protection.h"

#include "base/test/task_environment.h"
#include "brave/alloy/site_records/embedded_state.h"
#include "brave/components/brave_shields/core/browser/brave_shields_settings_service.h"
#include "components/content_settings/core/browser/host_content_settings_map.h"
#include "components/sync_preferences/testing_pref_service_syncable.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace alloy::status {
namespace {

using brave_shields::mojom::AdBlockMode;
using brave_shields::mojom::FingerprintMode;
using site_records::EmbeddedStateScope;

TEST(EffectiveProtectionTest, ReadsNativeOverridesAndMasksDisabledShields) {
  base::test::TaskEnvironment task_environment;
  sync_preferences::TestingPrefServiceSyncable prefs;
  HostContentSettingsMap::RegisterProfilePrefs(prefs.registry());
  brave_shields::BraveShieldsSettingsService::RegisterProfilePrefs(
      prefs.registry());
  auto map = base::MakeRefCounted<HostContentSettingsMap>(
      &prefs, false, false, false, false);
  {
    brave_shields::BraveShieldsSettingsService shields(*map, nullptr, &prefs);
    const GURL first("https://alpha.invalid");
    const GURL second("https://beta.invalid");
    shields.SetBraveShieldsEnabled(true, first);
    shields.SetAdBlockMode(AdBlockMode::AGGRESSIVE, first);
    shields.SetFingerprintMode(FingerprintMode::STANDARD_MODE, first);
    shields.SetNoScriptEnabled(true, first);
    shields.SetBraveShieldsEnabled(false, second);
    shields.SetAdBlockMode(AdBlockMode::AGGRESSIVE, second);
    shields.SetNoScriptEnabled(true, second);

    DataReadiness data;
    data.SetDirectoryState(DirectoryState::kAccepted);
    const auto loading =
        ReadProtectionSettings(shields, first, CookieBlocking::kThirdParty,
                               data.GetSnapshot(), false, std::nullopt);
    EXPECT_TRUE(loading.shields_enabled);
    EXPECT_EQ(loading.adblock_mode, AdBlockMode::AGGRESSIVE);
    EXPECT_EQ(loading.fingerprint_mode, FingerprintMode::STANDARD_MODE);
    EXPECT_TRUE(loading.noscript_enabled);
    EXPECT_FALSE(loading.adblock_data_ready);
    EXPECT_FALSE(loading.custom_filters_active);
    EXPECT_FALSE(loading.embedded_state_scope);
    EXPECT_EQ(loading.cookie_blocking, CookieBlocking::kThirdParty);

    for (const auto provider :
         {DataProvider::kAdblockDefaultResources, DataProvider::kAdblockFilters}) {
      const auto generation = data.BeginLoad(provider);
      if (generation) {
        data.CompleteLoad(provider, *generation, true);
      }
    }
    const auto active =
        ReadProtectionSettings(shields, first, CookieBlocking::kThirdParty,
                               data.GetSnapshot(), true, EmbeddedStateScope::kPerTab);
    EXPECT_TRUE(active.adblock_data_ready);
    EXPECT_TRUE(active.custom_filters_active);
    EXPECT_EQ(active.embedded_state_scope, EmbeddedStateScope::kPerTab);

    const auto disabled =
        ReadProtectionSettings(shields, second, CookieBlocking::kBlock,
                               data.GetSnapshot(), true, std::nullopt);
    EXPECT_FALSE(disabled.shields_enabled);
    EXPECT_EQ(disabled.adblock_mode, AdBlockMode::ALLOW);
    EXPECT_EQ(disabled.fingerprint_mode, FingerprintMode::ALLOW_MODE);
    EXPECT_FALSE(disabled.noscript_enabled);
    EXPECT_TRUE(disabled.adblock_data_ready);
    EXPECT_FALSE(disabled.custom_filters_active);
    EXPECT_EQ(disabled.cookie_blocking, CookieBlocking::kBlock);
  }
  map->ShutdownOnUIThread();
}

}  // namespace
}  // namespace alloy::status
