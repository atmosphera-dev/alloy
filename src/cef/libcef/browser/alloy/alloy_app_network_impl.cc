// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/libcef/browser/alloy/alloy_app_network_impl.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "base/functional/bind.h"
#include "brave/alloy/app_network/app_network_context.h"
#include "brave/alloy/site_records/native_profile_configuration.h"
#include "cef/libcef/browser/browser_context.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "cef/libcef/common/api_version_util.h"
#include "cef/libcef/common/response_impl.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/web_contents.h"
#include "net/base/alloy_app_network_policy.h"
#include "net/http/http_util.h"
#include "url/gurl.h"

namespace alloy {

AlloyAppRequestImpl::AlloyAppRequestImpl(std::unique_ptr<AppRequest> request)
    : request_(std::move(request)) {}

AlloyAppRequestImpl::~AlloyAppRequestImpl() = default;

void AlloyAppRequestImpl::Cancel() {
  if (CEF_CURRENTLY_ON_UIT()) {
    request_->Cancel();
  }
}

}  // namespace alloy

namespace {

std::optional<alloy::AlloyAppRequestPurpose> ToNativePurpose(
    alloy_app_request_purpose_t purpose) {
  using Purpose = alloy::AlloyAppRequestPurpose;
  switch (purpose) {
    case ALLOY_APP_REQUEST_PURPOSE_ADBLOCK_SUBSCRIPTION:
      return Purpose::kAdblockSubscription;
    case ALLOY_APP_REQUEST_PURPOSE_EMBEDDER_ASSET:
      return Purpose::kEmbedderAsset;
    case ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD:
      return Purpose::kAppDownload;
  }
  return std::nullopt;
}

bool IsAdmitted(content::BrowserContext& context) {
  const auto* config =
      alloy::site_records::NativeProfileConfiguration::Get(context);
  return !context.ShutdownStarted() && (!config || config->admitted());
}

content::BrowserContext* ResolveRequestContext(CefRequestContext& context) {
  auto& impl = static_cast<CefRequestContextImpl&>(context);
  if (!impl.VerifyBrowserContext()) {
    return nullptr;
  }
  auto* native = impl.GetBrowserContext()->AsBrowserContext();
  return native && IsAdmitted(*native) ? native : nullptr;
}

bool CopyUpload(CefRequest& request, std::optional<std::string>& upload) {
  auto post = request.GetPostData();
  if (!post) {
    return true;
  }
  CefPostData::ElementVector elements;
  post->GetElements(elements);
  if (post->HasExcludedElements() || elements.size() > 1) {
    return false;
  }
  if (elements.empty()) {
    return true;
  }
  const auto& bytes = elements.front();
  if (bytes->GetType() != PDE_TYPE_BYTES) {
    return false;
  }
  auto& body = upload.emplace(bytes->GetBytesCount(), '\0');
  return body.empty() || bytes->GetBytes(body.size(), body.data()) == body.size();
}

std::optional<alloy::AppRequest::Options> SnapshotRequest(CefRequest& request) {
  alloy::AppRequest::Options options;
  options.url = GURL(request.GetURL().ToString());
  if (!net::IsAlloyAppHttpUrl(options.url) ||
      request.GetFlags() != UR_FLAG_NONE || !request.GetReferrerURL().empty() ||
      !CopyUpload(request, options.upload)) {
    return std::nullopt;
  }
  options.method = request.GetMethod().ToString();
  CefRequest::HeaderMap headers;
  request.GetHeaderMap(headers);
  for (const auto& [name, value] : headers) {
    const auto key = name.ToString();
    const auto text = value.ToString();
    if (!net::HttpUtil::IsValidHeaderName(key) ||
        !net::HttpUtil::IsValidHeaderValue(text) ||
        !net::HttpUtil::IsSafeHeader(key, text) ||
        options.headers.HasHeader(key)) {
      return std::nullopt;
    }
    options.headers.SetHeader(key, text);
  }
  return options;
}

void DeliverData(const CefRefPtr<AlloyAppRequestClient>& client,
                 std::string_view bytes) {
  client->OnData(bytes.data(), bytes.size());
}

void DeliverCompletion(const CefRefPtr<AlloyAppRequestClient>& client,
                       alloy::AppRequest::Result result) {
  auto error = static_cast<cef_errorcode_t>(result.net_error);
  CefRefPtr<CefResponseImpl> response;
  if (result.headers) {
    response = new CefResponseImpl;
    response->SetResponseHeaders(*result.headers);
    response->SetURL(result.final_url.spec());
    response->SetError(error);
    response->SetReadOnly(true);
  }
  client->OnComplete(error, response);
}

}  // namespace

CefRefPtr<AlloyAppRequest> AlloyCreateAppRequest(
    CefRefPtr<CefRequestContext> context,
    alloy_app_request_purpose_t purpose,
    CefRefPtr<CefRequest> request,
    CefRefPtr<AlloyAppRequestClient> client) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  const auto native_purpose = ToNativePurpose(purpose);
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !context ||
      !request || !client || !native_purpose ||
      *native_purpose == alloy::AlloyAppRequestPurpose::kAppDownload) {
    return nullptr;
  }
  auto options = SnapshotRequest(*request);
  auto* native = ResolveRequestContext(*context);
  if (!native || !options) {
    return nullptr;
  }
  auto data = base::BindRepeating(&DeliverData, client);
  auto completion = base::BindOnce(&DeliverCompletion, std::move(client));
  auto operation = alloy::StartAppRequest(
      *native, *native_purpose, std::move(*options), std::move(data),
      std::move(completion));
  return operation ? new alloy::AlloyAppRequestImpl(std::move(operation))
                   : nullptr;
}

bool AlloyStartAppDownload(CefRefPtr<CefBrowserHost> browser,
                           alloy_app_request_purpose_t purpose,
                           const CefString& url,
                           const CefString& suggested_name) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !browser ||
      purpose != ALLOY_APP_REQUEST_PURPOSE_APP_DOWNLOAD) {
    return false;
  }
  auto* host = static_cast<CefBrowserHostBase*>(browser.get());
  auto* contents = host->GetWebContents();
  if (!contents || !IsAdmitted(*contents->GetBrowserContext())) {
    return false;
  }
  return alloy::StartAppDownload(
      *contents, alloy::AlloyAppRequestPurpose::kAppDownload,
      GURL(url.ToString()), suggested_name.ToString16(), {});
}
