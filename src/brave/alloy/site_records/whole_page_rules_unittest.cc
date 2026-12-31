// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// Brave checks whole pages before they load. The service of the page's own
// context decides, and nobody else's.
#include "brave/alloy/site_records/profile_filter_preferences.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "base/functional/callback_helpers.h"
#include "base/test/bind.h"
#include "brave/browser/brave_shields/profile_adblock_service_factory.h"
#include "brave/components/brave_shields/content/browser/ad_block_custom_filters_provider.h"
#include "brave/components/brave_shields/content/browser/ad_block_service.h"
#include "brave/components/brave_shields/content/browser/ad_block_subscription_service_manager.h"
#include "brave/components/brave_shields/content/browser/domain_block_navigation_throttle.h"
#include "brave/components/brave_shields/core/browser/ad_block_component_service_manager.h"
#include "brave/components/brave_shields/core/browser/brave_shields_utils.h"
#include "chrome/browser/content_settings/host_content_settings_map_factory.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "chrome/test/base/testing_profile.h"
#include "content/public/test/mock_navigation_handle.h"
#include "content/public/test/mock_navigation_throttle_registry.h"
#include "net/base/net_errors.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace brave_shields {
// Defined in //brave/browser/download:chromium_impl.
AdBlockSubscriptionServiceManager* GetAdBlockSubscriptionServiceManager(
    base::WeakPtr<content::BrowserContext> context);
}  // namespace brave_shields

namespace alloy::site_records {
namespace {
using brave_shields::AdBlockServiceForContext;
using brave_shields::DomainBlockNavigationThrottle;
using content::NavigationThrottle;

class WholePageRulesTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    RequestContextPolicy::AttachMemory(*profile());
    settings_ = HostContentSettingsMapFactory::GetForProfile(profile());
    brave_shields::SetCosmeticFilteringControlType(
        settings_, brave_shields::ControlType::BLOCK, GURL());
  }
  void TearDown() override {
    check_.reset();
    settings_ = nullptr;
    task_environment()->RunUntilIdle();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  static void SetRules(content::BrowserContext& context, const char* rules) {
    auto* service = AdBlockServiceForContext(context);
    ASSERT_TRUE(service);
    service->component_service_manager()->SetFilterListCatalog({});
    ASSERT_TRUE(service->custom_filters_provider()->UpdateCustomFilters(rules));
  }
  // A page of profile() that asks the service of |context|.
  NavigationThrottle::ThrottleCheckResult Begin(content::BrowserContext& context) {
    handle_ = std::make_unique<content::MockNavigationHandle>(
        GURL("https://whole.invalid/"), main_rfh());
    registry_ = std::make_unique<content::MockNavigationThrottleRegistry>(
        handle_.get(),
        content::MockNavigationThrottleRegistry::RegistrationMode::kHold);
    check_ = std::make_unique<DomainBlockNavigationThrottle>(
        *registry_, brave_shields::AdBlockServiceLease(context).Getter(),
        nullptr, settings_, "en");
    resumed_ = false;
    cancelled_.reset();
    check_->set_resume_callback_for_testing(
        base::BindLambdaForTesting([&] { resumed_ = true; }));
    check_->set_cancel_deferred_navigation_callback_for_testing(
        base::BindLambdaForTesting(
            [&](NavigationThrottle::ThrottleCheckResult result) {
              cancelled_ = result.net_error_code();
            }));
    return check_->WillStartRequest();
  }
  raw_ptr<HostContentSettingsMap> settings_;
  std::unique_ptr<content::MockNavigationHandle> handle_;
  std::unique_ptr<content::MockNavigationThrottleRegistry> registry_;
  std::unique_ptr<DomainBlockNavigationThrottle> check_;
  bool resumed_ = false;
  std::optional<net::Error> cancelled_;
};

TEST_F(WholePageRulesTest, OwnRulesDecideInTheirOwnContextOnly) {
  auto other = TestingProfile::Builder().Build();
  RequestContextPolicy::AttachMemory(*other);
  SetRules(*profile(), "||whole.invalid^");
  SetRules(*other, "||another.invalid^");
  task_environment()->RunUntilIdle();
  EXPECT_EQ(NavigationThrottle::DEFER, Begin(*profile()).action());
  task_environment()->RunUntilIdle();
  EXPECT_FALSE(resumed_);
  EXPECT_EQ(net::ERR_BLOCKED_BY_CLIENT, cancelled_);
  EXPECT_EQ(NavigationThrottle::DEFER, Begin(*other).action());
  task_environment()->RunUntilIdle();
  EXPECT_TRUE(resumed_);
  EXPECT_FALSE(cancelled_);
  check_.reset();
}

// A closed context has no rules, and its requests are refused, too. The page
// neither borrows the rules of another context nor goes without any.
TEST_F(WholePageRulesTest, AClosedContextRefusesThePage) {
  SetRules(*profile(), "||another.invalid^");
  task_environment()->RunUntilIdle();
  RequestContextPolicy::Get(*profile())->Revoke();
  const auto result = Begin(*profile());
  EXPECT_EQ(NavigationThrottle::CANCEL, result.action());
  EXPECT_EQ(net::ERR_ABORTED, result.net_error_code());
}

TEST_F(WholePageRulesTest, AContextThatClosesDuringTheCheckRefusesThePage) {
  SetRules(*profile(), "||another.invalid^");
  task_environment()->RunUntilIdle();
  EXPECT_EQ(NavigationThrottle::DEFER, Begin(*profile()).action());
  RequestContextPolicy::Get(*profile())->Revoke();
  task_environment()->RunUntilIdle();
  EXPECT_FALSE(resumed_);
  EXPECT_EQ(net::ERR_ABORTED, cancelled_);
}

TEST_F(WholePageRulesTest, DownloadsOfSubscriptionsBelongToTheirContext) {
  auto* service = AdBlockServiceForContext(*profile());
  ASSERT_TRUE(service);
  EXPECT_EQ(service->subscription_service_manager(),
            brave_shields::GetAdBlockSubscriptionServiceManager(
                static_cast<content::BrowserContext*>(profile())->GetWeakPtr()));
  EXPECT_EQ(nullptr, brave_shields::GetAdBlockSubscriptionServiceManager(nullptr));
}
}  // namespace
}  // namespace alloy::site_records
