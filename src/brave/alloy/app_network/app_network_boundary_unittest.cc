// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/scoped_observation.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/allow_check_is_test_for_testing.h"
#include "base/test/scoped_run_loop_timeout.h"
#include "base/test/test_future.h"
#include "cef/include/alloy/alloy_app_network.h"
#include "cef/include/alloy/alloy_guard.h"
#include "cef/include/cef_api_hash.h"
#include "cef/include/cef_app.h"
#include "cef/include/cef_client.h"
#include "cef/include/cef_task.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "components/download/public/common/download_item_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/download_manager.h"
#include "content/public/browser/network_service_instance.h"
#include "content/public/browser/network_service_util.h"
#include "net/base/alloy_traffic_class.h"
#include "net/test/embedded_test_server/embedded_test_server.h"
#include "net/test/embedded_test_server/http_request.h"
#include "net/test/embedded_test_server/http_response.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

constexpr auto kAsset = ALLOY_APP_REQUEST_PURPOSE_EMBEDDER_ASSET;
constexpr auto kSubscription = ALLOY_APP_REQUEST_PURPOSE_ADBLOCK_SUBSCRIPTION;
constexpr auto kDownload = ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD;
constexpr auto kNestable = base::RunLoop::Type::kNestableTasksAllowed;
constexpr char kBody[] = "test app payload\n";

CefRefPtr<CefRequest> MakeRequest(const GURL& url) {
  auto request = CefRequest::Create();
  request->SetURL(url.spec());
  return request;
}

class Client final : public AlloyAppRequestClient {
 public:
  void OnData(const void* data, size_t size) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    EXPECT_EQ(0, completions);
    bytes.append(static_cast<const char*>(data), size);
    if (first_data) {
      std::move(first_data).Run();
    }
  }

  void OnComplete(cef_errorcode_t error,
                  CefRefPtr<CefResponse> response) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    if (++completions == 1) {
      done.SetValue(error, std::move(response));
    }
  }

  std::string bytes;
  base::OnceClosure first_data;
  base::test::TestFuture<cef_errorcode_t, CefRefPtr<CefResponse>> done;
  int completions = 0;

 private:
  IMPLEMENT_REFCOUNTING(Client);
};

class LoopbackServer {
 public:
  explicit LoopbackServer(net::EmbeddedTestServer::Type type) : server(type) {
    server.RegisterRequestHandler(base::BindRepeating(
        &LoopbackServer::Respond, base::Unretained(this)));
  }

  std::atomic<int> requests{0};
  net::EmbeddedTestServer server;

 private:
  std::unique_ptr<net::test_server::HttpResponse> Respond(
      const net::test_server::HttpRequest& request) {
    ++requests;
    auto response = std::make_unique<net::test_server::BasicHttpResponse>();
    const bool download = request.relative_url == "/download";
    response->set_content_type(download ? "application/octet-stream"
                                        : "text/plain");
    response->set_content(request.relative_url == "/echo" ? request.content
                                                          : kBody);
    return response;
  }
};

TEST(AppNetworkBoundary, RejectsUnknownAndMisplacedPurposes) {
  auto context = CefRequestContext::GetGlobalContext();
  auto request = MakeRequest(GURL("http://127.0.0.1/unused"));
  CefRefPtr<Client> client = new Client;
  // All values 0..3 are representable for this C enum. Only 0..2 are declared.
  EXPECT_FALSE(AlloyCreateAppRequest(
      context, static_cast<alloy_app_request_purpose_t>(3), request, client));
  EXPECT_FALSE(AlloyCreateAppRequest(context, kDownload, request, client));
  EXPECT_FALSE(AlloyCreateAppRequest(nullptr, kAsset, request, client));
  EXPECT_FALSE(AlloyCreateAppRequest(
      context, kAsset, MakeRequest(GURL("file:///not-an-app-request")), client));
  base::RunLoop(kNestable).RunUntilIdle();
  EXPECT_EQ(0, client->completions);
}

TEST(AppNetworkBoundary, DeliversHttpAndHttpsResponses) {
  auto context = CefRequestContext::GetGlobalContext();
  for (const auto type : {net::EmbeddedTestServer::TYPE_HTTP,
                          net::EmbeddedTestServer::TYPE_HTTPS}) {
    LoopbackServer fixture(type);
    ASSERT_TRUE(fixture.server.Start());
    const auto url = fixture.server.GetURL("/echo");
    auto request = MakeRequest(url);
    request->SetMethod("POST");
    request->SetHeaderByName("Content-Type", "text/plain", true);
    auto upload = CefPostData::Create();
    auto element = CefPostDataElement::Create();
    element->SetToBytes(sizeof(kBody) - 1, kBody);
    ASSERT_TRUE(upload->AddElement(element));
    request->SetPostData(upload);
    CefRefPtr<Client> client = new Client;
    auto handle = AlloyCreateAppRequest(context, kSubscription, request, client);
    ASSERT_TRUE(handle);
    EXPECT_EQ(0, client->completions);
    request->SetURL("http://127.0.0.1/changed-after-start");
    ASSERT_TRUE(client->done.Wait(kNestable));
    EXPECT_EQ(ERR_NONE, client->done.Get<0>());
    auto response = client->done.Get<1>();
    ASSERT_TRUE(response);
    EXPECT_TRUE(response->IsReadOnly());
    EXPECT_EQ(url.spec(), response->GetURL().ToString());
    EXPECT_EQ(200, response->GetStatus());
    EXPECT_EQ(kBody, client->bytes);
    EXPECT_EQ(1, client->completions);
    EXPECT_EQ(1, fixture.requests.load());
  }
}

TEST(AppNetworkBoundary, CancelsFromDataAndOnLastRelease) {
  LoopbackServer fixture(net::EmbeddedTestServer::TYPE_HTTP);
  ASSERT_TRUE(fixture.server.Start());
  auto context = CefRequestContext::GetGlobalContext();
  for (const bool release_in_callback : {false, true}) {
    CefRefPtr<Client> client = new Client;
    auto handle = AlloyCreateAppRequest(
        context, kAsset, MakeRequest(fixture.server.GetURL("/data")), client);
    ASSERT_TRUE(handle);
    client->first_data = base::BindOnce(
        [](CefRefPtr<AlloyAppRequest>& owner, bool release) {
          if (release) {
            owner = nullptr;
          } else {
            owner->Cancel();
            owner->Cancel();
          }
        },
        std::ref(handle), release_in_callback);
    ASSERT_TRUE(client->done.Wait(kNestable));
    EXPECT_EQ(ERR_ABORTED, client->done.Get<0>());
    EXPECT_FALSE(client->done.Get<1>());
    EXPECT_FALSE(client->bytes.empty());
    base::RunLoop(kNestable).RunUntilIdle();
    EXPECT_EQ(1, client->completions);
  }
  EXPECT_EQ(2, fixture.requests.load());
}

class BlockObserver final : public AlloyBlockEventObserver {
 public:
  explicit BlockObserver(const GURL& url) : url_(url.spec()) {}

  void OnBlockEvent(CefRefPtr<AlloyBlockEvent> event) override {
    EXPECT_TRUE(CefCurrentlyOn(TID_UI));
    if (event->GetUrlOrHost().ToString() != url_) {
      return;
    }
    if (++deliveries == 1) {
      blocked.SetValue(std::move(event));
    }
  }

  base::test::TestFuture<CefRefPtr<AlloyBlockEvent>> blocked;
  int deliveries = 0;

 private:
  const std::string url_;
  IMPLEMENT_REFCOUNTING(BlockObserver);
};

TEST(AppNetworkBoundary, DenialCompletesAndEmitsTransientBlockEvent) {
  LoopbackServer fixture(net::EmbeddedTestServer::TYPE_HTTP);
  ASSERT_TRUE(fixture.server.Start());
  const auto url = fixture.server.GetURL("/denied");
  auto context = CefRequestContext::GetGlobalContext();
  base::ScopedClosureRunner clear(base::BindOnce(
      [](CefRefPtr<CefRequestContext> owner) {
        EXPECT_TRUE(AlloySetBlockEventObserver(owner, nullptr));
        EXPECT_TRUE(AlloySetParentalPolicy(owner, nullptr));
      },
      context));
  CefRefPtr<BlockObserver> observer = new BlockObserver(url);
  ASSERT_TRUE(AlloySetBlockEventObserver(context, observer));
  content::FlushNetworkServiceInstanceForTesting();
  auto deny = AlloyCreateParentalPolicy(
      1u << ALLOY_TRAFFIC_CLASS_BROWSER_SERVICE, {});
  ASSERT_TRUE(deny);
  ASSERT_TRUE(AlloySetParentalPolicy(context, deny));
  CefRefPtr<Client> client = new Client;
  auto handle = AlloyCreateAppRequest(context, kAsset, MakeRequest(url), client);
  ASSERT_TRUE(handle);
  ASSERT_TRUE(client->done.Wait(kNestable));
  EXPECT_EQ(ERR_NETWORK_ACCESS_DENIED, client->done.Get<0>());
  EXPECT_TRUE(client->bytes.empty());
  ASSERT_TRUE(observer->blocked.Wait(kNestable));
  auto event = observer->blocked.Get();
  EXPECT_EQ(ALLOY_TRAFFIC_CLASS_BROWSER_SERVICE, event->GetTrafficClass());
  EXPECT_EQ(ALLOY_BLOCK_REASON_PARENTAL_POLICY_DENIED, event->GetReason());
  EXPECT_FALSE(event->GetEntryPoint().empty());
  EXPECT_EQ(0, fixture.requests.load());

  CefRefPtr<BlockObserver> replacement = new BlockObserver(url);
  ASSERT_TRUE(AlloySetBlockEventObserver(context, replacement));
  ASSERT_TRUE(AlloySetParentalPolicy(context, nullptr));
  CefRefPtr<Client> allowed = new Client;
  auto allowed_handle =
      AlloyCreateAppRequest(context, kAsset, MakeRequest(url), allowed);
  ASSERT_TRUE(allowed_handle);
  ASSERT_TRUE(allowed->done.Wait(kNestable));
  EXPECT_EQ(ERR_NONE, allowed->done.Get<0>());
  EXPECT_EQ(kBody, allowed->bytes);
  EXPECT_EQ(1, fixture.requests.load());
  EXPECT_EQ(1, observer->deliveries);
  EXPECT_EQ(0, replacement->deliveries);
}

class DownloadClient final : public CefClient,
                             public CefDownloadHandler,
                             public CefLifeSpanHandler,
                             public CefLoadHandler,
                             public CefRenderHandler {
 public:
  explicit DownloadClient(base::FilePath target) : target_(std::move(target)) {}

  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }

  void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
    rect = CefRect(0, 0, 400, 300);
  }

  void OnPaint(CefRefPtr<CefBrowser>,
               PaintElementType,
               const RectList&,
               const void*,
               int,
               int) override {}

  void OnLoadEnd(CefRefPtr<CefBrowser>,
                 CefRefPtr<CefFrame> frame,
                 int) override {
    if (frame->IsMain() && !loaded.IsReady()) {
      loaded.SetValue();
    }
  }

  bool OnBeforeDownload(CefRefPtr<CefBrowser>,
                        CefRefPtr<CefDownloadItem>,
                        const CefString& suggested_name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    EXPECT_EQ("alloy-app.txt", suggested_name.ToString());
    callback->Continue(target_.value(), false);
    return true;
  }

  void OnDownloadUpdated(CefRefPtr<CefBrowser>,
                         CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback>) override {
    if (!finished.IsReady() &&
        (item->IsComplete() || item->IsCanceled() || item->IsInterrupted())) {
      finished.SetValue(item->IsComplete(), item->GetInterruptReason());
    }
  }

  void OnBeforeClose(CefRefPtr<CefBrowser>) override { closed.SetValue(); }

  base::test::TestFuture<void> loaded;
  base::test::TestFuture<bool, cef_download_interrupt_reason_t> finished;
  base::test::TestFuture<void> closed;

 private:
  const base::FilePath target_;
  IMPLEMENT_REFCOUNTING(DownloadClient);
};

class DownloadOwnership final : public content::DownloadManager::Observer {
 public:
  DownloadOwnership(content::DownloadManager& manager, GURL url)
      : url_(std::move(url)) {
    observation_.Observe(&manager);
  }

  void OnDownloadCreated(content::DownloadManager*,
                         download::DownloadItem* item) override {
    if (item->GetOriginalUrl() == url_) {
      owner = static_cast<download::DownloadItemImpl*>(item)
                  ->alloy_download_owner();
    }
  }

  int owner = 0;

 private:
  const GURL url_;
  base::ScopedObservation<content::DownloadManager,
                          content::DownloadManager::Observer>
      observation_{this};
};

TEST(AppNetworkBoundary, StartsDownloadWithNativeTrustedOwnership) {
  LoopbackServer fixture(net::EmbeddedTestServer::TYPE_HTTP);
  ASSERT_TRUE(fixture.server.Start());
  const auto url = fixture.server.GetURL("/download");
  base::ScopedTempDir files;
  ASSERT_TRUE(files.CreateUniqueTempDir());
  const auto target = files.GetPath().AppendASCII("saved-app.txt");
  auto context = CefRequestContext::GetGlobalContext();
  auto* native = CefRequestContextImpl::GetBrowserContext(context);
  DownloadOwnership ownership(*native->GetDownloadManager(), url);
  CefRefPtr<DownloadClient> client = new DownloadClient(target);
  CefWindowInfo window;
  window.SetAsWindowless(0);
  auto browser = CefBrowserHost::CreateBrowserSync(
      window, client, "about:blank", CefBrowserSettings(), nullptr, context);
  ASSERT_TRUE(browser);
  auto host = browser->GetHost();
  base::ScopedClosureRunner close(base::BindOnce(
      [](CefRefPtr<CefBrowserHost> host, CefRefPtr<DownloadClient> client) {
        host->CloseBrowser(true);
        EXPECT_TRUE(client->closed.Wait(kNestable));
      },
      host, client));
  ASSERT_TRUE(client->loaded.Wait(kNestable));
  EXPECT_FALSE(AlloyStartAppDownload(host, kAsset, url.spec(), "unused.txt"));
  EXPECT_FALSE(AlloyStartAppDownload(host, kSubscription, url.spec(), ""));
  EXPECT_FALSE(AlloyStartAppDownload(host, kDownload, "file:///unused", ""));
  ASSERT_TRUE(AlloyStartAppDownload(host, kDownload, url.spec(),
                                    "alloy-app.txt"));
  ASSERT_TRUE(client->finished.Wait(kNestable));
  EXPECT_TRUE(client->finished.Get<0>()) << client->finished.Get<1>();
  EXPECT_TRUE(net::IsAlloyAppDownloadOwner(ownership.owner));
  EXPECT_EQ(1, fixture.requests.load());
  std::string body;
  ASSERT_TRUE(base::ReadFileToString(target, &body));
  EXPECT_EQ(kBody, body);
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
  const int child = CefExecuteProcess(args, nullptr, nullptr);
  if (child >= 0)
    return child;
  testing::InitGoogleTest(&argc, argv);
  base::test::AllowCheckIsTestForTesting();
  content::ForceInProcessNetworkService();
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
