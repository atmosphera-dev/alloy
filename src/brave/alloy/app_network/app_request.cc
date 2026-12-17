// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_request.h"

#include <utility>

#include "base/functional/bind.h"
#include "base/strings/string_util.h"
#include "base/task/bind_post_task.h"
#include "components/keyed_service/core/keyed_service_shutdown_notifier.h"
#include "net/base/alloy_app_network_policy.h"
#include "net/base/load_flags.h"
#include "net/base/net_errors.h"
#include "net/http/http_util.h"
#include "net/url_request/redirect_info.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "services/network/public/mojom/url_response_head.mojom.h"

namespace alloy {
namespace {

bool IsReplayableMethod(std::string_view method) {
  return method == "GET" || method == "HEAD";
}

bool IsSupportedMethod(std::string_view method, bool has_upload) {
  return net::HttpUtil::IsToken(method) &&
         !base::EqualsCaseInsensitiveASCII(method, "CONNECT") &&
         !base::EqualsCaseInsensitiveASCII(method, "TRACE") &&
         !base::EqualsCaseInsensitiveASCII(method, "TRACK") &&
         !(has_upload && IsReplayableMethod(method));
}

}  // namespace

std::optional<net::NetworkTrafficAnnotationTag> AlloyAppTrafficAnnotation(
    AlloyAppRequestPurpose purpose) {
  switch (purpose) {
    case AlloyAppRequestPurpose::kAdblockSubscription:
      return net::DefineNetworkTrafficAnnotation(
          "alloy_app_adblock_subscription", R"(
            semantics {
              sender: "Alloy embedder ad block subscription"
              description: "Fetches a filter list selected by the embedder."
              trigger: "The embedder explicitly starts a subscription fetch."
              data: "The subscription URL and request data supplied by the embedder."
              destination: WEBSITE
            }
            policy {
              cookies_allowed: NO
              setting: "Controlled by the embedder, subject to the Alloy Guard."
              policy_exception_justification: "Not a browser-initiated service."
            })");
    case AlloyAppRequestPurpose::kEmbedderAsset:
      return net::DefineNetworkTrafficAnnotation(
          "alloy_app_embedder_asset", R"(
            semantics {
              sender: "Alloy embedder asset request"
              description: "Loads an application resource selected by the embedder."
              trigger: "The embedder explicitly starts an asset request."
              data: "The asset URL and request data supplied by the embedder."
              destination: WEBSITE
            }
            policy {
              cookies_allowed: NO
              setting: "Controlled by the embedder, subject to the Alloy Guard."
              policy_exception_justification: "Not a browser-initiated service."
            })");
    case AlloyAppRequestPurpose::kAppDownload:
      return net::DefineNetworkTrafficAnnotation(
          "alloy_app_download", R"(
            semantics {
              sender: "Alloy embedder download"
              description: "Starts a user download through the native download manager."
              trigger: "The embedder explicitly starts a user download."
              data: "The download URL; continuation range and validators."
              destination: WEBSITE
            }
            policy {
              cookies_allowed: YES
              cookies_store: "The profile's cookie store."
              setting: "Controlled by the embedder, subject to the Alloy Guard."
              policy_exception_justification: "Not a browser-initiated service."
            })");
  }
  return std::nullopt;
}

std::unique_ptr<AppRequest> AppRequest::Start(
    scoped_refptr<network::SharedURLLoaderFactory> factory,
    KeyedServiceShutdownNotifier& shutdown,
    AlloyAppRequestPurpose purpose,
    Options options,
    DataCallback data,
    Completion done) {
  auto request = std::unique_ptr<AppRequest>(
      new AppRequest(std::move(data), std::move(done)));
  request->shutdown_subscription_ = shutdown.Subscribe(
      base::BindOnce(&AppRequest::Cancel, request->weak_factory_.GetWeakPtr()));
  request->StartLoader(factory.get(), purpose, std::move(options));
  return request;
}

AppRequest::AppRequest(DataCallback data, Completion done)
    : data_(std::move(data)),
      done_(base::BindPostTaskToCurrentDefault(std::move(done))) {}

AppRequest::~AppRequest() {
  Cancel();
}

void AppRequest::StartLoader(network::SharedURLLoaderFactory* factory,
                             AlloyAppRequestPurpose purpose,
                             Options options) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const auto annotation = AlloyAppTrafficAnnotation(purpose);
  if (!factory || !annotation || purpose == AlloyAppRequestPurpose::kAppDownload ||
      !IsSupportedMethod(options.method, options.upload.has_value())) {
    Finish({net::ERR_INVALID_ARGUMENT, std::move(options.url), nullptr});
    return;
  }
  if (!net::IsAlloyAppHttpUrl(options.url)) {
    Finish({net::ERR_INVALID_URL, std::move(options.url), nullptr});
    return;
  }

  const bool replayable = IsReplayableMethod(options.method);
  auto resource = std::make_unique<network::ResourceRequest>();
  resource->url = std::move(options.url);
  resource->method = std::move(options.method);
  resource->headers = std::move(options.headers);
  resource->credentials_mode = network::mojom::CredentialsMode::kOmit;
  resource->do_not_prompt_for_login = true;
  resource->load_flags = net::LOAD_DISABLE_CACHE;
  loader_ = network::SimpleURLLoader::Create(std::move(resource), *annotation);
  if (options.upload)
    loader_->AttachStringForUpload(std::move(*options.upload));
  loader_->SetAllowHttpErrorResults(true);
  loader_->SetOnRedirectCallback(
      base::BindRepeating(&AppRequest::Redirect, weak_factory_.GetWeakPtr()));
  if (replayable) {
    loader_->SetRetryOptions(
        1, network::SimpleURLLoader::RETRY_ON_NAME_NOT_RESOLVED |
               network::SimpleURLLoader::RETRY_ON_NETWORK_CHANGE);
  }
  // Native per-profile URL loading retains the annotation across redirects,
  // DNS, and retries; each boundary rechecks the profile's current Guard.
  loader_->DownloadAsStream(factory, this);
}

void AppRequest::Cancel() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  Finish({net::ERR_ABORTED, {}, nullptr});
}

void AppRequest::Redirect(const GURL& before,
                          const net::RedirectInfo& redirect,
                          const network::mojom::URLResponseHead&,
                          std::vector<std::string>*) {
  if (!net::IsAlloyAppHttpUrl(redirect.new_url))
    Finish({net::ERR_UNSAFE_REDIRECT, before, nullptr});
}

void AppRequest::OnDataReceived(std::string_view bytes,
                                base::OnceClosure resume) {
  if (data_) {
    delivered_data_ |= !bytes.empty();
    auto alive = weak_factory_.GetWeakPtr();
    const auto deliver = data_;
    deliver.Run(bytes);
    if (!alive)
      return;
  }
  std::move(resume).Run();
}

void AppRequest::OnComplete(bool) {
  const auto* response = loader_->ResponseInfo();
  Finish({loader_->NetError(), loader_->GetFinalURL(),
          response ? response->headers : nullptr});
}

void AppRequest::OnRetry(base::OnceClosure start_retry) {
  // Streaming consumers have no rollback. Once they saw bytes, a replay
  // could otherwise splice two responses or deliver the same bytes twice.
  if (delivered_data_) {
    Finish({net::ERR_NETWORK_CHANGED, loader_->GetFinalURL(), nullptr});
    return;
  }
  std::move(start_retry).Run();
}

void AppRequest::Finish(Result result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!done_)
    return;
  weak_factory_.InvalidateWeakPtrs();
  loader_.reset();
  shutdown_subscription_ = {};
  auto done = std::move(done_);
  data_.Reset();
  std::move(done).Run(std::move(result));
}

}  // namespace alloy
