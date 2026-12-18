// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_APP_NETWORK_APP_REQUEST_H_
#define BRAVE_ALLOY_APP_NETWORK_APP_REQUEST_H_

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/callback_list.h"
#include "base/functional/callback.h"
#include "base/memory/scoped_refptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "net/http/http_request_headers.h"
#include "net/http/http_response_headers.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "services/network/public/cpp/simple_url_loader_stream_consumer.h"
#include "url/gurl.h"

class KeyedServiceShutdownNotifier;

namespace net {
struct RedirectInfo;
}  // namespace net

namespace network {
class SharedURLLoaderFactory;
class SimpleURLLoader;
namespace mojom {
class URLResponseHead;
}  // namespace mojom
}  // namespace network

namespace alloy {

enum class AlloyAppRequestPurpose {
  kAdblockSubscription,
  kEmbedderAsset,
  kAppDownload,
};

std::optional<net::NetworkTrafficAnnotationTag> AlloyAppTrafficAnnotation(
    AlloyAppRequestPurpose purpose);

// Single-use and sequence-bound. Profile shutdown and explicit cancellation
// both close the loader before posting the terminal callback. Destroying the
// handle cancels it too. The data callback's view is valid only during the call.
class AppRequest final : private network::SimpleURLLoaderStreamConsumer {
 public:
  struct Options {
    GURL url;
    std::string method = "GET";
    net::HttpRequestHeaders headers;
    std::optional<std::string> upload;
  };

  struct Result {
    int net_error;
    GURL final_url;
    scoped_refptr<net::HttpResponseHeaders> headers;
  };

  using DataCallback = base::RepeatingCallback<void(std::string_view)>;
  using Completion = base::OnceCallback<void(Result)>;

  // The factory must be the profile's browser-process factory. No page or
  // renderer factory is used. APP_DOWNLOAD belongs to the download pipeline.
  static std::unique_ptr<AppRequest> Start(
      scoped_refptr<network::SharedURLLoaderFactory> factory,
      KeyedServiceShutdownNotifier& shutdown,
      AlloyAppRequestPurpose purpose,
      Options options,
      DataCallback data,
      Completion done);

  ~AppRequest() override;
  void Cancel();

 private:
  AppRequest(DataCallback data, Completion done);
  void StartLoader(network::SharedURLLoaderFactory* factory,
                   AlloyAppRequestPurpose purpose,
                   Options options);
  void Redirect(const GURL& before,
                const net::RedirectInfo& redirect,
                const network::mojom::URLResponseHead& head,
                std::vector<std::string>* removed_headers);
  void OnDataReceived(std::string_view bytes, base::OnceClosure resume) override;
  void OnComplete(bool success) override;
  void OnRetry(base::OnceClosure start_retry) override;
  void Finish(Result result);

  DataCallback data_;
  Completion done_;
  std::unique_ptr<network::SimpleURLLoader> loader_;
  base::CallbackListSubscription shutdown_subscription_;
  bool delivered_data_ = false;
  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<AppRequest> weak_factory_{this};
};

}  // namespace alloy
#endif  // BRAVE_ALLOY_APP_NETWORK_APP_REQUEST_H_
