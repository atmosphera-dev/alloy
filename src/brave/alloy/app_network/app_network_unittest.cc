// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_download.h"
#include "brave/alloy/app_network/app_network_context.h"
#include "brave/alloy/app_network/app_request.h"

#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include "base/check.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/process/process.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "components/download/public/common/download_create_info.h"
#include "components/download/public/common/download_item_impl.h"
#include "components/download/public/common/download_item_impl_delegate.h"
#include "components/download/public/common/download_save_info.h"
#include "components/download/public/common/download_url_parameters.h"
#include "components/download/public/common/download_utils.h"
#include "components/keyed_service/content/browser_context_dependency_manager.h"
#include "components/keyed_service/core/keyed_service_base_factory.h"
#include "components/keyed_service/core/keyed_service_shutdown_notifier.h"
#include "content/public/browser/network_service_util.h"
#include "content/public/test/browser_task_environment.h"
#include "content/public/test/test_browser_context.h"
#include "content/public/test/test_content_browser_client.h"
#include "content/public/test/test_content_client_initializer.h"
#include "content/public/test/test_utils.h"
#include "content/public/test/url_loader_interceptor.h"
#include "mojo/core/embedder/embedder.h"
#include "net/base/alloy_traffic_class.h"
#include "net/base/net_errors.h"
#include "net/http/http_response_headers.h"
#include "net/url_request/redirect_info.h"
#include "services/network/public/cpp/url_loader_completion_status.h"
#include "services/network/public/cpp/weak_wrapper_shared_url_loader_factory.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/url_response_head.mojom.h"
#include "services/network/test/test_url_loader_factory.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/origin.h"

namespace alloy {
namespace {

using Purpose = AlloyAppRequestPurpose;

class AppNetworkTestBrowserClient : public content::TestContentBrowserClient {
 public:
  bool ConfigureNetworkContextParams(
      content::BrowserContext* context,
      bool in_memory,
      const base::FilePath& partition,
      network::mojom::NetworkContextParams* params,
      cert_verifier::mojom::CertVerifierCreationParams* verifier) override {
    const bool configured =
        TestContentBrowserClient::ConfigureNetworkContextParams(
            context, in_memory, partition, params, verifier);
    params->alloy_guard_log_path =
        context->GetPath().AppendASCII("app-network-guard.log");
    return configured;
  }
};

bool IsAppRequestShutdownFactory(const DependencyNode* node) {
  const auto* factory = static_cast<const KeyedServiceBaseFactory*>(node);
  return std::string_view(factory->name()) == "AlloyAppRequestShutdown";
}

bool ServeAppAsset(const GURL& url,
                   content::URLLoaderInterceptor::RequestParams* params) {
  if (params->url_request.url != url)
    return false;
  content::URLLoaderInterceptor::WriteResponse(
      "HTTP/1.1 200 OK\nContent-Type: text/plain\n\n", "asset",
      params->client.get());
  return true;
}

void RequestAfterFactoryRegistrationIsFrozen() {
  mojo::core::Init();
  content::BrowserTaskEnvironment tasks;
  content::TestContentClientInitializer content_client;
  AppNetworkTestBrowserClient browser_client;
  content::ScopedContentBrowserClientSetting browser_client_setting(
      &browser_client);
  content::ForceInProcessNetworkService();

  auto* manager = BrowserContextDependencyManager::GetInstance();
  EnsureAppRequestShutdownNotifierFactoryBuilt();
  std::vector<raw_ptr<DependencyNode, VectorExperimental>> factories;
  ASSERT_TRUE(manager->GetDependencyGraphForTesting().GetConstructionOrder(
      &factories));
  const bool registered_before_freeze =
      std::ranges::any_of(factories, IsAppRequestShutdownFactory);
  manager->DisallowKeyedServiceFactoryRegistration(
      "EnsureAppRequestShutdownNotifierFactoryBuilt()");

  const GURL url("https://app-network.test/asset");
  content::URLLoaderInterceptor interceptor(
      base::BindRepeating(&ServeAppAsset, url));
  content::TestBrowserContext context;
  manager->MarkBrowserContextLive(&context);
  manager->CreateBrowserContextServicesForTest(&context);
  base::ScopedClosureRunner shutdown(base::BindOnce(
      &BrowserContextDependencyManager::DestroyBrowserContextServices,
      base::Unretained(manager), base::Unretained(&context)));

  AppRequest::Options options;
  options.url = url;
  base::test::TestFuture<AppRequest::Result> done;
  auto request = StartAppRequest(context, Purpose::kEmbedderAsset,
                                 std::move(options), {}, done.GetCallback());
  ASSERT_TRUE(request);
  const auto& result = done.Get();
  ASSERT_EQ(net::OK, result.net_error);
  ASSERT_EQ(url, result.final_url);
  // Exercise the request path above, then verify the registration order even
  // when the manager's DCHECK is compiled out.
  CHECK(registered_before_freeze)
      << "App request shutdown factory was missing before the "
         "registration freeze";
}

TEST(AppNetworkContextDeathTest,
     StartsRequestAfterFactoryRegistrationIsFrozen) {
  // The dependency manager's registration freeze is process-wide.
  ASSERT_EXIT(
      {
        RequestAfterFactoryRegistrationIsFrozen();
        base::Process::TerminateCurrentProcessImmediately(
            testing::Test::HasFailure() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

class AppRequestTest : public testing::Test {
 protected:
  static void SetUpTestSuite() { mojo::core::Init(); }

  std::unique_ptr<AppRequest> Start(
      AppRequest::Completion done,
      AppRequest::DataCallback data = {},
      Purpose purpose = Purpose::kEmbedderAsset,
      std::string method = "GET") {
    AppRequest::Options options;
    options.url = url_;
    options.method = std::move(method);
    return AppRequest::Start(factory_.GetSafeWeakWrapper(), shutdown_, purpose,
                             std::move(options), std::move(data),
                             std::move(done));
  }

  const GURL url_{"https://example.com/list"};
  base::test::TaskEnvironment tasks_;
  network::TestURLLoaderFactory factory_;
  KeyedServiceShutdownNotifier shutdown_;
};

TEST_F(AppRequestTest, StreamsReviewedAppRequest) {
  std::string body;
  base::test::TestFuture<AppRequest::Result> done;
  auto request = Start(done.GetCallback(), base::BindLambdaForTesting(
      [&](std::string_view bytes) { body.append(bytes); }),
      Purpose::kAdblockSubscription);
  ASSERT_EQ(factory_.NumPending(), 1);
  const auto* pending = factory_.GetPendingRequest(0);
  EXPECT_EQ(pending->traffic_annotation.unique_id_hash_code,
            net::AlloyAnnotationHash("alloy_app_adblock_subscription"));
  EXPECT_EQ(pending->request.credentials_mode,
            network::mojom::CredentialsMode::kOmit);
  ASSERT_TRUE(factory_.SimulateResponseForPendingRequest(url_.spec(), "filter"));
  auto result = done.Take();
  EXPECT_EQ(result.net_error, net::OK);
  EXPECT_EQ(result.final_url, url_);
  ASSERT_TRUE(result.headers);
  EXPECT_EQ(result.headers->response_code(), 200);
  EXPECT_EQ(body, "filter");
}

TEST_F(AppRequestTest, RejectsUnsupportedInitialUrlsAndPurposes) {
  for (const GURL& url : {GURL("data:text/plain,example"),
                         GURL("https://user:pass@example.com/")}) {
    base::test::TestFuture<AppRequest::Result> done;
    AppRequest::Options options;
    options.url = url;
    auto request = AppRequest::Start(
        factory_.GetSafeWeakWrapper(), shutdown_, Purpose::kEmbedderAsset,
        std::move(options), {}, done.GetCallback());
    EXPECT_EQ(done.Get().net_error, net::ERR_INVALID_URL);
    EXPECT_EQ(factory_.NumPending(), 0);
  }
  for (Purpose purpose : {Purpose::kAppDownload, static_cast<Purpose>(99)}) {
    base::test::TestFuture<AppRequest::Result> done;
    auto request = Start(done.GetCallback(), {}, purpose);
    EXPECT_EQ(done.Get().net_error, net::ERR_INVALID_ARGUMENT);
    EXPECT_EQ(factory_.NumPending(), 0);
  }
}

TEST_F(AppRequestTest, CancelsInvalidRedirectBeforeFollowing) {
  base::test::TestFuture<AppRequest::Result> done;
  auto request = Start(done.GetCallback());
  ASSERT_EQ(factory_.NumPending(), 1);
  net::RedirectInfo redirect;
  redirect.new_url = GURL("file:///unused");
  factory_.GetPendingRequest(0)->client->OnReceiveRedirect(
      redirect, network::mojom::URLResponseHead::New());
  EXPECT_EQ(done.Get().net_error, net::ERR_UNSAFE_REDIRECT);
  EXPECT_EQ(factory_.NumPending(), 0);
}

TEST_F(AppRequestTest, DnsFailureRetriesReadOnlyRequestsWithTheSamePurpose) {
  for (const std::string method : {"GET", "POST"}) {
    SCOPED_TRACE(method);
    base::test::TestFuture<AppRequest::Result> done;
    auto request = Start(done.GetCallback(), {}, Purpose::kEmbedderAsset, method);
    ASSERT_EQ(factory_.NumPending(), 1);
    ASSERT_TRUE(factory_.SimulateResponseForPendingRequest(
        url_, network::URLLoaderCompletionStatus(net::ERR_NAME_NOT_RESOLVED),
        nullptr, ""));
    tasks_.RunUntilIdle();
    if (method == "GET") {
      ASSERT_EQ(factory_.NumPending(), 1);
      EXPECT_EQ(factory_.GetPendingRequest(0)->traffic_annotation.unique_id_hash_code,
                net::AlloyAnnotationHash("alloy_app_embedder_asset"));
      EXPECT_FALSE(done.IsReady());
      ASSERT_TRUE(factory_.SimulateResponseForPendingRequest(url_.spec(), "asset"));
      EXPECT_EQ(done.Get().net_error, net::OK);
    } else {
      EXPECT_EQ(factory_.NumPending(), 0);
      EXPECT_EQ(done.Get().net_error, net::ERR_NAME_NOT_RESOLVED);
    }
  }
}

TEST_F(AppRequestTest, RepeatedCancellationSettlesOnce) {
  int completions = 0;
  int error = net::OK;
  auto request = Start(base::BindLambdaForTesting([&](AppRequest::Result result) {
    ++completions;
    error = result.net_error;
  }));
  ASSERT_EQ(factory_.NumPending(), 1);
  request->Cancel();
  request->Cancel();
  tasks_.RunUntilIdle();
  EXPECT_EQ(error, net::ERR_ABORTED);
  EXPECT_EQ(completions, 1);
  EXPECT_EQ(factory_.NumPending(), 0);
}

TEST_F(AppRequestTest, ProfileShutdownSettlesWithoutCallerIntervention) {
  int completions = 0;
  int error = net::OK;
  std::unique_ptr<AppRequest> request;
  request = Start(base::BindLambdaForTesting([&](AppRequest::Result result) {
    ++completions;
    error = result.net_error;
    request.reset();
  }));
  ASSERT_EQ(factory_.NumPending(), 1);
  static_cast<KeyedService&>(shutdown_).Shutdown();
  tasks_.RunUntilIdle();
  EXPECT_FALSE(request);
  EXPECT_EQ(error, net::ERR_ABORTED);
  EXPECT_EQ(completions, 1);
  EXPECT_EQ(factory_.NumPending(), 0);
}

TEST_F(AppRequestTest, DestroyingHandleFromBodyCallbackCancelsSafely) {
  base::test::TestFuture<AppRequest::Result> done;
  std::unique_ptr<AppRequest> request;
  request = Start(done.GetCallback(),
      base::BindLambdaForTesting([&](std::string_view) { request.reset(); }));
  ASSERT_EQ(factory_.NumPending(), 1);
  ASSERT_TRUE(factory_.SimulateResponseForPendingRequest(url_.spec(), "body"));
  EXPECT_EQ(done.Get().net_error, net::ERR_ABORTED);
  EXPECT_FALSE(request);
}

TEST(AppDownloadTest, OnlyTheReviewedAppDownloadCanClaimOwnership) {
  for (Purpose purpose : {Purpose::kAdblockSubscription, Purpose::kEmbedderAsset,
                          Purpose::kAppDownload}) {
    auto annotation = AlloyAppTrafficAnnotation(purpose);
    ASSERT_TRUE(annotation);
    download::DownloadUrlParameters params(GURL("https://example.com/file"),
                                           *annotation);
    const auto page = url::Origin::Create(GURL("https://page.example"));
    params.set_initiator(page);
    const bool app_download = purpose == Purpose::kAppDownload;
    EXPECT_EQ(ConfigureAppDownload(params, u"example.bin"), app_download);
    EXPECT_FALSE(net::IsAlloyPageDownloadOwner(params.alloy_download_owner()));
    if (app_download) {
      EXPECT_EQ(params.alloy_download_owner(), annotation->unique_id_hash_code);
      EXPECT_FALSE(params.initiator());
      EXPECT_EQ(params.suggested_name(), u"example.bin");
      EXPECT_TRUE(params.skip_service_worker_interception());
    } else {
      EXPECT_EQ(params.alloy_download_owner(), 0);
      ASSERT_TRUE(params.initiator());
      EXPECT_EQ(page, *params.initiator());
    }
  }
}

class ResumeDownloadDelegate final : public download::DownloadItemImplDelegate {
 public:
  void ResumeInterruptedDownload(
      std::unique_ptr<download::DownloadUrlParameters> params,
      const std::string&) override {
    resumed = std::move(params);
  }

  std::unique_ptr<download::DownloadUrlParameters> resumed;
};

TEST(AppDownloadTest, DownloadItemResumeRetainsAppOwnershipOnTheWire) {
  base::test::TaskEnvironment tasks;
  const GURL url("https://example.com/file");
  const auto annotation = AlloyAppTrafficAnnotation(Purpose::kAppDownload);
  ASSERT_TRUE(annotation);
  download::DownloadUrlParameters initial(url, *annotation);
  ASSERT_TRUE(ConfigureAppDownload(initial, u"file"));
  auto initial_request = download::CreateResourceRequest(&initial);
  ASSERT_TRUE(initial_request->trusted_params);

  download::DownloadCreateInfo info;
  info.url_chain.push_back(url);
  info.save_info = std::make_unique<download::DownloadSaveInfo>();
  info.start_time = base::Time::Now();
  info.result = download::DOWNLOAD_INTERRUPT_REASON_NETWORK_FAILED;
  info.alloy_download_owner = initial_request->trusted_params->alloy_download_owner;
  ResumeDownloadDelegate delegate;
  download::DownloadItemImpl item(&delegate, 1, info);
  item.SetStateForTesting(download::DownloadItem::INTERRUPTED);
  item.Resume(true);

  ASSERT_TRUE(delegate.resumed);
  EXPECT_EQ(delegate.resumed->alloy_download_owner(),
            annotation->unique_id_hash_code);
  EXPECT_EQ(delegate.resumed->GetNetworkTrafficAnnotation().unique_id_hash_code,
            net::AlloyAnnotationHash("download_manager_resume"));
  EXPECT_TRUE(delegate.resumed->skip_service_worker_interception());
  auto resumed_request = download::CreateResourceRequest(delegate.resumed.get());
  ASSERT_TRUE(resumed_request->trusted_params);
  EXPECT_EQ(resumed_request->trusted_params->alloy_download_owner,
            annotation->unique_id_hash_code);
  EXPECT_FALSE(net::IsAlloyPageDownloadOwner(
      resumed_request->trusted_params->alloy_download_owner));
}

}  // namespace
}  // namespace alloy
