// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// A request that passes Brave's request handler always gets one answer, and it is the
// target's own answer whenever the target gave one.
#include "brave/browser/net/brave_proxying_url_loader_factory.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/callback_helpers.h"
#include "base/test/scoped_feature_list.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "brave/browser/net/fake_brave_request_handler.h"
#include "chrome/test/base/testing_profile.h"
#include "content/public/browser/content_browser_client.h"
#include "content/public/test/browser_task_environment.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/receiver_set.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "mojo/public/cpp/system/data_pipe_utils.h"
#include "mojo/public/cpp/system/string_data_source.h"
#include "mojo/public/cpp/system/data_pipe_producer.h"
#include "net/base/net_errors.h"
#include "net/http/http_request_headers.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "net/url_request/redirect_info.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/url_loader_factory_builder.h"
#include "services/network/public/mojom/url_loader_factory.mojom.h"
#include "services/network/public/mojom/url_response_head.mojom.h"
#include "services/network/test/test_url_loader_client.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/mojom/loader/resource_load_info.mojom-shared.h"

namespace alloy::site_records {
namespace {
// Answers "not yet", as it does while a filter list is asked.
class SlowHandler final : public FakeBraveRequestHandler<std::shared_ptr> {
 public:
  int OnBeforeURLRequest(std::shared_ptr<brave::BraveRequestInfo>,
                         net::CompletionOnceCallback callback, GURL*) override {
    request = std::move(callback);
    return net::ERR_IO_PENDING;
  }
  // Names the languages with the noise of the site, as long as nobody else has named any.
  int OnBeforeStartTransaction(std::shared_ptr<brave::BraveRequestInfo> ctx, net::CompletionOnceCallback,
                               net::HttpRequestHeaders* sent) override {
    if (!noise || sent->HasHeader(net::HttpRequestHeaders::kAcceptLanguage)) return net::OK;
    sent->SetHeader(net::HttpRequestHeaders::kAcceptLanguage, noise);
    ctx->mutable_modified_headers().insert(net::HttpRequestHeaders::kAcceptLanguage);
    return net::OK;
  }
  int OnHeadersReceived(std::shared_ptr<brave::BraveRequestInfo>, net::CompletionOnceCallback callback,
                        const net::HttpResponseHeaders*, scoped_refptr<net::HttpResponseHeaders>*,
                        GURL*) override {
    if (!slow_headers) return net::OK;
    headers = std::move(callback);
    return net::ERR_IO_PENDING;
  }
  bool slow_headers = false;
  const char* noise = nullptr;
  net::CompletionOnceCallback request, headers;
};

// What a target was told when it had to follow a redirect.
class Following final : public network::mojom::URLLoader {
 public:
  void FollowRedirect(network::HttpRequestHeadersUpdateParams params, const std::optional<GURL>&) override {
    for (const auto& name : params.removed_headers) headers.RemoveHeader(name);
    headers.MergeFrom(params.modified_headers);
  }
  void SetPriority(net::RequestPriority, int32_t) override {}
  net::HttpRequestHeaders headers;
};

// Takes requests and keeps them.
class Target final : public network::mojom::URLLoaderFactory {
 public:
  void CreateLoaderAndStart(mojo::PendingReceiver<network::mojom::URLLoader> loader, int32_t, uint32_t,
      const network::ResourceRequest& request, mojo::PendingRemote<network::mojom::URLLoaderClient> client,
      const net::MutableNetworkTrafficAnnotationTag&) override {
    following.headers = request.headers;
    loaders.push_back(std::move(loader));
    clients.emplace_back(std::move(client));
  }
  void Clone(mojo::PendingReceiver<network::mojom::URLLoaderFactory> receiver) override {
    receivers.Add(this, std::move(receiver));
  }
  // All that a network service sends for a body, and the end of the pipe right behind it.
  void AnswerAndLeave(const std::string& body) {
    mojo::ScopedDataPipeProducerHandle producer;
    mojo::ScopedDataPipeConsumerHandle consumer;
    ASSERT_EQ(MOJO_RESULT_OK, mojo::CreateDataPipe(64, producer, consumer));
    writer = std::make_unique<mojo::DataPipeProducer>(std::move(producer));
    writer->Write(std::make_unique<mojo::StringDataSource>(body,
        mojo::StringDataSource::AsyncWritingMode::STRING_MAY_BE_INVALIDATED_BEFORE_COMPLETION),
        base::BindOnce([](std::unique_ptr<mojo::DataPipeProducer>* writer, MojoResult) { writer->reset(); },
                       &writer));
    clients[0]->OnReceiveResponse(network::mojom::URLResponseHead::New(), std::move(consumer), std::nullopt);
    clients[0]->OnComplete(network::URLLoaderCompletionStatus(net::OK));
    clients.clear(); loaders.clear(); receivers.Clear();
  }
  Following following;
  std::vector<mojo::PendingReceiver<network::mojom::URLLoader>> loaders;
  std::vector<mojo::Remote<network::mojom::URLLoaderClient>> clients;
  mojo::ReceiverSet<network::mojom::URLLoaderFactory> receivers;
  std::unique_ptr<mojo::DataPipeProducer> writer;
};

class RequestProxyTest : public testing::Test {
 protected:
  // The end of a profile asks the desktop for global shortcuts over D-Bus, and the answer
  // can come when this environment ends.
  RequestProxyTest() {
    features_.InitFromCommandLine("", "GlobalShortcutsPortal");
    profile_ = TestingProfile::Builder().Build();
  }
  // The profile leaves work behind that has to end before the environment does.
  void TearDown() override {
    loader_.reset(); factory_.reset(); proxy_.reset(); profile_.reset();
    tasks_.RunUntilIdle();
  }
  void Ask(const GURL& url) {
    network::URLLoaderFactoryBuilder builder;
    proxy_ = std::make_unique<BraveProxyingURLLoaderFactory<std::shared_ptr>>(
        handler_, profile_.get(), content::GlobalRenderFrameHostToken(), builder,
        content::ContentBrowserClient::URLLoaderFactoryType::kDocumentSubResource,
        url::Origin::Create(GURL("https://beta.test/")), net::IsolationInfo(), std::nullopt,
        base::MakeRefCounted<RequestIDGenerator>(), base::DoNothing(), nullptr);
    mojo::PendingRemote<network::mojom::URLLoaderFactory> target;
    target_.Clone(target.InitWithNewPipeAndPassReceiver());
    std::move(builder).Finish(factory_.BindNewPipeAndPassReceiver(), std::move(target));
    network::ResourceRequest request;
    request.url = url;
    request.resource_type = static_cast<int>(type_);
    request.request_initiator = url::Origin::Create(GURL("https://beta.test/"));
    factory_->CreateLoaderAndStart(loader_.BindNewPipeAndPassReceiver(), 1, 0, request,
        client_.CreateRemote(), net::MutableNetworkTrafficAnnotationTag(TRAFFIC_ANNOTATION_FOR_TESTS));
    tasks_.RunUntilIdle();
    ASSERT_TRUE(handler_.request);
  }
  // Until the target has the request.
  void Reach(const GURL& url = GURL("https://beta.test/page")) {
    Ask(url);
    std::move(handler_.request).Run(net::OK);
    tasks_.RunUntilIdle();
    ASSERT_EQ(1u, target_.clients.size());
    ASSERT_FALSE(client_.has_received_completion());
  }
  // TestURLLoaderClient itself fails a second completion.
  void Expect(int error) {
    tasks_.RunUntilIdle();
    ASSERT_TRUE(client_.has_received_completion());
    EXPECT_EQ(error, client_.completion_status().error_code);
    EXPECT_FALSE(loader_.is_connected());
  }
  // The languages that the target has, after a redirect of a request of this type.
  std::optional<std::string> LanguagesAfterRedirect(blink::mojom::ResourceType type, const char* next) {
    type_ = type;
    handler_.noise = "first";
    Reach();
    mojo::Receiver<network::mojom::URLLoader> loader(&target_.following, std::move(target_.loaders[0]));
    EXPECT_EQ("first", target_.following.headers.GetHeader(net::HttpRequestHeaders::kAcceptLanguage));
    net::RedirectInfo redirect;
    redirect.status_code = 302; redirect.new_method = "GET"; redirect.new_url = GURL("https://gamma.test/");
    target_.clients[0]->OnReceiveRedirect(redirect, network::mojom::URLResponseHead::New());
    client_.RunUntilRedirectReceived();
    handler_.noise = next;
    loader_->FollowRedirect({}, std::nullopt);
    tasks_.RunUntilIdle();
    std::move(handler_.request).Run(net::OK);
    tasks_.RunUntilIdle();
    return target_.following.headers.GetHeader(net::HttpRequestHeaders::kAcceptLanguage);
  }
  blink::mojom::ResourceType type_ = blink::mojom::ResourceType::kImage;
  base::test::ScopedFeatureList features_;
  content::BrowserTaskEnvironment tasks_;
  SlowHandler handler_;
  std::unique_ptr<TestingProfile> profile_;
  Target target_;
  std::unique_ptr<BraveProxyingURLLoaderFactory<std::shared_ptr>> proxy_;
  mojo::Remote<network::mojom::URLLoaderFactory> factory_;
  mojo::Remote<network::mojom::URLLoader> loader_;
  network::TestURLLoaderClient client_;
};

TEST_F(RequestProxyTest, ATargetThatWentAwayMeanwhileIsAFailure) {
  Ask(GURL("https://beta.test/page"));
  target_.receivers.Clear();
  tasks_.RunUntilIdle();
  std::move(handler_.request).Run(net::OK);
  Expect(net::ERR_FAILED);
}

TEST_F(RequestProxyTest, ATargetThatWentAwayUnnoticedIsAFailure) {
  Ask(GURL("https://beta.test/page"));
  target_.receivers.Clear();
  std::move(handler_.request).Run(net::OK);
  Expect(net::ERR_FAILED);
}

TEST_F(RequestProxyTest, ATargetThatLeavesARequestBehindIsAFailure) {
  Reach();
  target_.clients.clear();
  Expect(net::ERR_FAILED);
}

// CEF ends a link that it hands to the system this way.
TEST_F(RequestProxyTest, ALinkForTheSystemIsCanceled) {
  Reach(GURL("mailto:someone@beta.test"));
  target_.clients.clear();
  Expect(net::ERR_ABORTED);
}

TEST_F(RequestProxyTest, TheErrorOfTheTargetCounts) {
  Reach();
  target_.clients[0]->OnComplete(network::URLLoaderCompletionStatus(net::ERR_CERT_AUTHORITY_INVALID));
  target_.clients.clear();
  Expect(net::ERR_CERT_AUTHORITY_INVALID);
}

TEST_F(RequestProxyTest, ABodyThatIsStillReadIsWholeAfterTheTargetLeft) {
  Reach();
  const std::string body(100000, 'b');  // Far more than fits into the pipe.
  target_.AnswerAndLeave(body);
  Expect(net::OK);
  ASSERT_TRUE(client_.has_received_response());
  std::string read;
  while (read.size() < body.size()) {
    std::string part(4096, 0);
    size_t bytes = 0;
    const auto result = client_.response_body().ReadData(
        MOJO_READ_DATA_FLAG_NONE, base::as_writable_byte_span(part), bytes);
    if (result == MOJO_RESULT_OK) read += part.substr(0, bytes);
    else ASSERT_EQ(MOJO_RESULT_SHOULD_WAIT, result);
    tasks_.RunUntilIdle();
  }
  EXPECT_EQ(body, read);
}

TEST_F(RequestProxyTest, HeadersThatAreStillLookedAtDoNotLoseTheAnswer) {
  handler_.slow_headers = true;
  Reach();
  target_.AnswerAndLeave("body");
  tasks_.RunUntilIdle();
  ASSERT_TRUE(handler_.headers);
  EXPECT_FALSE(client_.has_received_response()); EXPECT_FALSE(client_.has_received_completion());
  std::move(handler_.headers).Run(net::OK);
  Expect(net::OK);
  EXPECT_TRUE(client_.has_received_response());
}

TEST_F(RequestProxyTest, ATopPageNamesLanguagesWithTheNoiseOfTheSiteItWasSentTo) {
  EXPECT_EQ("second", LanguagesAfterRedirect(blink::mojom::ResourceType::kMainFrame, "second"));
}

TEST_F(RequestProxyTest, ATopPageTakesNoNoiseToASiteThatGetsNone) {
  EXPECT_EQ(std::nullopt, LanguagesAfterRedirect(blink::mojom::ResourceType::kMainFrame, nullptr));
}

TEST_F(RequestProxyTest, WhatAPageLoadsKeepsTheNoiseOfThePage) {
  EXPECT_EQ("first", LanguagesAfterRedirect(blink::mojom::ResourceType::kImage, "second"));
}

TEST_F(RequestProxyTest, AStatelessContextIsLeftAsItWas) {
  RequestContextPolicy::AttachStateless(*profile_, NetworkState::kKeep);
  EXPECT_EQ("first", LanguagesAfterRedirect(blink::mojom::ResourceType::kMainFrame, "second"));
}

class RedirectProxyTest : public RequestProxyTest, public testing::WithParamInterface<bool> {};
INSTANTIATE_TEST_SUITE_P(TargetLeaves, RedirectProxyTest, testing::Bool());

TEST_P(RedirectProxyTest, GoesOnAndEndsOnce) {
  Reach();
  net::RedirectInfo redirect;
  redirect.status_code = 302; redirect.new_method = "GET"; redirect.new_url = GURL("https://beta.test/next");
  target_.clients[0]->OnReceiveRedirect(redirect, network::mojom::URLResponseHead::New());
  client_.RunUntilRedirectReceived();
  loader_->FollowRedirect({}, std::nullopt);
  tasks_.RunUntilIdle();
  ASSERT_TRUE(handler_.request);
  std::move(handler_.request).Run(net::OK);
  tasks_.RunUntilIdle();
  EXPECT_FALSE(client_.has_received_completion());
  ASSERT_EQ(1u, target_.clients.size());
  if (GetParam()) target_.clients.clear();
  else target_.AnswerAndLeave("body");
  Expect(GetParam() ? net::ERR_FAILED : net::OK);
}
}  // namespace
}  // namespace alloy::site_records
