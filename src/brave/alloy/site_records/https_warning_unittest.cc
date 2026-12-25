// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "base/test/scoped_feature_list.h"
#include "chrome/browser/ssl/https_upgrades_util.h"
#include "chrome/common/chrome_features.h"
#include "chrome/common/pref_names.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "components/prefs/pref_service.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {

// Whether Chromium's warning page comes before a plain HTTP page. It is the
// app's choice, made through the profile preferences.
class HttpsWarningTest : public ChromeRenderViewHostTestHarness {
 protected:
  bool Warns() {
    return IsInterstitialEnabled(ComputeInterstitialState(
        web_contents(), GURL("http://plain-http.example/")));
  }
};

TEST_F(HttpsWarningTest, IsOffUntilTheAppTurnsItOn) {
  EXPECT_FALSE(Warns());
  profile()->GetPrefs()->SetBoolean(prefs::kHttpsOnlyModeEnabled, true);
  EXPECT_TRUE(Warns());
  profile()->GetPrefs()->SetBoolean(prefs::kHttpsOnlyModeEnabled, false);
  EXPECT_FALSE(Warns());
}

// Brave turns balanced mode off. An app that enables the feature still decides
// per profile; the feature alone must not start the warnings.
class HttpsBalancedWarningTest : public HttpsWarningTest {
 private:
  base::test::ScopedFeatureList features_{features::kHttpsFirstBalancedMode};
};

TEST_F(HttpsBalancedWarningTest, FeatureAloneDoesNotWarn) {
  EXPECT_FALSE(Warns());
  profile()->GetPrefs()->SetBoolean(prefs::kHttpsFirstBalancedMode, true);
  EXPECT_TRUE(Warns());
}

}  // namespace
}  // namespace alloy::site_records
