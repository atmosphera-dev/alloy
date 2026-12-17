// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/allow_check_is_test_for_testing.h"
#include "base/test/scoped_run_loop_timeout.h"
#include "base/test/test_future.h"
#include "base/time/time.h"
#include "base/values.h"
#include "cef/include/alloy/alloy_guard.h"
#include "cef/include/cef_api_hash.h"
#include "cef/include/cef_app.h"
#include "cef/include/cef_task.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "chrome/browser/browser_process.h"
#include "chrome/browser/net/alloy_traffic_prefs.h"
#include "chrome/browser/policy/chrome_browser_policy_connector.h"
#include "components/policy/core/browser/configuration_policy_handler.h"
#include "components/policy/core/browser/configuration_policy_handler_list.h"
#include "components/policy/core/common/configuration_policy_provider.h"
#include "components/policy/core/common/policy_bundle.h"
#include "components/policy/policy_constants.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/network_service_instance.h"
#include "content/public/browser/network_service_util.h"
#include "content/public/browser/storage_partition.h"
#include "net/base/address_list.h"
#include "net/base/alloy_traffic_class.h"
#include "net/base/host_port_pair.h"
#include "net/base/net_errors.h"
#include "net/base/network_anonymization_key.h"
#include "net/dns/public/host_resolver_results.h"
#include "net/dns/public/resolve_error_info.h"
#include "services/network/public/cpp/simple_host_resolver.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/network_service.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

constexpr auto kTrafficSetting = ALLOY_TRAFFIC_SETTING_FAVICONS;
constexpr int kCapacity = 64;
constexpr int kOverload = 5;
constexpr int kResolvePort = 443;
constexpr char kFirstHost[] = "127.0.0.1";

// Supply a managed value through Chromium's policy store, with a test-local
// mapping because Alloy's custom pref has no platform policy name.
class ManagedTrafficProvider final : public policy::ConfigurationPolicyProvider {
 public:
  void SetManaged(bool managed) {
    policy::PolicyBundle bundle;
    if (managed) {
      bundle.Get(policy::PolicyNamespace(policy::POLICY_DOMAIN_CHROME, ""))
          .Set(policy::key::kShowHomeButton, policy::POLICY_LEVEL_MANDATORY,
               policy::POLICY_SCOPE_USER, policy::POLICY_SOURCE_PLATFORM,
               base::Value(false), nullptr);
    }
    UpdatePolicy(std::move(bundle));
  }

  void RefreshPolicies(policy::PolicyFetchReason reason) override {
    UpdatePolicy(policies().Clone());
  }
};

ManagedTrafficProvider* traffic_provider;

TEST(RegularGuard, ManagedTrafficToggleRefusesWrite) {
  auto context = CefRequestContext::GetGlobalContext();
  ASSERT_TRUE(context);
  ASSERT_TRUE(AlloySetTrafficSetting(context, kTrafficSetting, true));
  auto state = AlloyGetTrafficSetting(context, kTrafficSetting);
  ASSERT_TRUE(state);
  EXPECT_TRUE(state->IsEnabled());
  EXPECT_FALSE(state->IsManaged());
  EXPECT_TRUE(state->IsUserModifiable());

  auto* connector = g_browser_process->browser_policy_connector();
  // The connector owns a mutable list and exposes it read-only to consumers.
  auto* handlers = const_cast<policy::ConfigurationPolicyHandlerList*>(
      connector->GetHandlerList());
  handlers->AddHandler(std::make_unique<policy::SimplePolicyHandler>(
      policy::key::kShowHomeButton, alloy::kFaviconsEnabled,
      base::Value::Type::BOOLEAN));

  traffic_provider->SetManaged(true);
  base::ScopedClosureRunner clear(
      base::BindOnce(&ManagedTrafficProvider::SetManaged,
                     base::Unretained(traffic_provider), false));
  base::RunLoop(base::RunLoop::Type::kNestableTasksAllowed).RunUntilIdle();
  state = AlloyGetTrafficSetting(context, kTrafficSetting);
  ASSERT_TRUE(state);
  EXPECT_FALSE(state->IsEnabled());
  EXPECT_TRUE(state->IsManaged());
  EXPECT_FALSE(state->IsUserModifiable());
  EXPECT_FALSE(AlloySetTrafficSetting(context, kTrafficSetting, true));
  state = AlloyGetTrafficSetting(context, kTrafficSetting);
  ASSERT_TRUE(state);
  EXPECT_FALSE(state->IsEnabled());
}

int Resolve(network::SimpleHostResolver& resolver,
            const std::string& host,
            bool page_owned) {
  auto params = network::mojom::ResolveHostParameters::New();
  if (page_owned) {
    params->alloy_request_annotation =
        net::AlloyAnnotationHash("blink_resource_loader");
  }
  base::test::TestFuture<int, const net::ResolveErrorInfo&,
                         const net::AddressList&,
                         const net::HostResolverEndpointResults&> result;
  resolver.ResolveHost(
      network::mojom::HostResolverHost::NewHostPortPair(
          net::HostPortPair(host, kResolvePort)),
      net::NetworkAnonymizationKey::CreateTransient(), std::move(params),
      result.GetCallback());
  if (!result.Wait(base::RunLoop::Type::kNestableTasksAllowed)) {
    ADD_FAILURE() << "No network-service response for " << host;
    return net::ERR_FAILED;
  }
  return result.Get<0>();
}

class BlockObserver final : public AlloyBlockEventObserver {
 public:
  explicit BlockObserver(network::SimpleHostResolver& resolver)
      : resolver_(resolver) {}

  void OnBlockEvent(CefRefPtr<AlloyBlockEvent> event) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    ASSERT_TRUE(event);
    EXPECT_EQ(ALLOY_TRAFFIC_CLASS_PAGE_LOAD, event->GetTrafficClass());
    EXPECT_EQ(ALLOY_BLOCK_REASON_PARENTAL_POLICY_DENIED, event->GetReason());
    EXPECT_FALSE(event->GetEntryPoint().empty());
    EXPECT_EQ(0u, event->GetViewId());
    EXPECT_EQ(0u, event->GetDocumentId());
    hosts.push_back(event->GetUrlOrHost().ToString());
    dropped.push_back(event->GetDroppedBefore());
    if (hosts.size() == 1) {
      // Keep this delivery unacknowledged while the real service finishes
      // every request. This establishes overload without sleeps or races.
      for (int index = 2; index <= kCapacity + kOverload; ++index) {
        const auto host = "127.0.0." + std::to_string(index);
        EXPECT_EQ(net::ERR_NETWORK_ACCESS_DENIED, Resolve(resolver_, host, true))
            << host;
      }
      EXPECT_EQ(1u, hosts.size());
    }
    if (hosts.size() == kCapacity)
      drained.SetValue();
  }

  std::vector<std::string> hosts;
  std::vector<uint32_t> dropped;
  base::test::TestFuture<void> drained;

 private:
  network::SimpleHostResolver& resolver_;
  IMPLEMENT_REFCOUNTING(BlockObserver);
};

TEST(RegularGuard, DenyOnlyPolicyLiveEventsOverloadAndClear) {
  auto context = CefRequestContext::GetGlobalContext();
  ASSERT_TRUE(context);
  auto* profile = CefRequestContextImpl::GetBrowserContext(context);
  auto resolver = network::SimpleHostResolver::Create(
      profile->GetDefaultStoragePartition()->GetNetworkContext());
  base::ScopedClosureRunner clear(base::BindOnce(
      [](CefRefPtr<CefRequestContext> request_context) {
        EXPECT_TRUE(AlloySetBlockEventObserver(request_context, nullptr));
        EXPECT_TRUE(AlloySetParentalPolicy(request_context, nullptr));
      },
      context));

  ASSERT_EQ(net::OK, Resolve(*resolver, kFirstHost, true));
  auto empty_policy = AlloyCreateParentalPolicy(0, {});
  ASSERT_TRUE(empty_policy);
  ASSERT_TRUE(AlloySetParentalPolicy(context, empty_policy));
  EXPECT_EQ(net::ERR_NETWORK_ACCESS_DENIED,
            Resolve(*resolver, kFirstHost, false));

  CefRefPtr<BlockObserver> observer = new BlockObserver(*resolver);
  ASSERT_TRUE(AlloySetBlockEventObserver(context, observer));
  // Registration and admission use different Mojo pipes.
  content::FlushNetworkServiceInstanceForTesting();
  const auto policy = AlloyCreateParentalPolicy(
      1u << ALLOY_TRAFFIC_CLASS_PAGE_LOAD, {});
  ASSERT_TRUE(policy);
  ASSERT_TRUE(AlloySetParentalPolicy(context, policy));
  EXPECT_EQ(net::ERR_NETWORK_ACCESS_DENIED, Resolve(*resolver, kFirstHost, true));
  ASSERT_TRUE(observer->drained.Wait(
      base::RunLoop::Type::kNestableTasksAllowed));
  ASSERT_EQ(static_cast<size_t>(kCapacity), observer->hosts.size());
  for (int index = 0; index < kCapacity; ++index) {
    const net::HostPortPair endpoint("127.0.0." + std::to_string(index + 1),
                                     kResolvePort);
    EXPECT_EQ(endpoint.ToString(), observer->hosts[index]);
    EXPECT_EQ(index == 1 ? static_cast<uint32_t>(kOverload) : 0u,
              observer->dropped[index]);
  }

  ASSERT_TRUE(AlloySetParentalPolicy(context, nullptr));
  EXPECT_EQ(net::OK, Resolve(*resolver, kFirstHost, true));
  EXPECT_EQ(static_cast<size_t>(kCapacity), observer->hosts.size());
  ASSERT_TRUE(AlloySetBlockEventObserver(context, nullptr));
  EXPECT_EQ(net::ERR_NETWORK_ACCESS_DENIED,
            Resolve(*resolver, kFirstHost, false));
}

class TestApp final : public CefApp, public CefBrowserProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override {
    return this;
  }

  void OnContextInitialized() override {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&TestApp::Run, this));
  }

  int result = 1;

 private:
  void Run() {
    base::test::ScopedRunLoopTimeout deadline(FROM_HERE, base::Seconds(45));
    result = RUN_ALL_TESTS();
    CefQuitMessageLoop();
  }

  IMPLEMENT_REFCOUNTING(TestApp);
};

}  // namespace

int main(int argc, char** argv) {
  CefMainArgs args(argc, argv);
  if (!cef_api_hash(CEF_EXPERIMENTAL, 0))
    return 1;
  const int child_result = CefExecuteProcess(args, nullptr, nullptr);
  if (child_result >= 0)
    return child_result;
  testing::InitGoogleTest(&argc, argv);
  base::test::AllowCheckIsTestForTesting();
  // The native fixture links CEF internals. Keep the real Mojo NetworkService
  // on its IO sequence without launching this test binary as its subprocess.
  content::ForceInProcessNetworkService();
  ManagedTrafficProvider provider;
  traffic_provider = &provider;
  policy::BrowserPolicyConnectorBase::SetPolicyProviderForTesting(&provider);
  base::ScopedTempDir profile;
  if (!profile.CreateUniqueTempDir())
    return 1;
  CefSettings settings;
  settings.no_sandbox = true;
  settings.windowless_rendering_enabled = true;
  CefString(&settings.root_cache_path) = profile.GetPath().value();
  CefString(&settings.cache_path) = profile.GetPath().value();
  CefRefPtr<TestApp> app = new TestApp;
  if (!CefInitialize(CefMainArgs(argc, argv), settings, app, nullptr))
    return 1;
  CefRunMessageLoop();
  CefShutdown();
  return app->result;
}
