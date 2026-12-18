// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_APP_NETWORK_APP_NETWORK_CONTEXT_H_
#define BRAVE_ALLOY_APP_NETWORK_APP_NETWORK_CONTEXT_H_

#include "brave/alloy/app_network/app_request.h"
#include "components/download/public/common/download_url_parameters.h"

namespace content {
class BrowserContext;
class WebContents;
}  // namespace content

namespace alloy {

// Call during browser startup, before keyed-service factory registration closes.
void EnsureAppRequestShutdownNotifierFactoryBuilt();

// UI-sequence entry points for a regular Alloy browser. If the profile or
// browser is unavailable, no operation is queued and callbacks are not invoked.
std::unique_ptr<AppRequest> StartAppRequest(
    content::BrowserContext& context,
    AlloyAppRequestPurpose purpose,
    AppRequest::Options options,
    AppRequest::DataCallback data,
    AppRequest::Completion done);

bool StartAppDownload(
    content::WebContents& web_contents,
    AlloyAppRequestPurpose purpose,
    const GURL& url,
    const std::u16string& suggested_name,
    download::DownloadUrlParameters::OnStartedCallback started);

}  // namespace alloy
#endif  // BRAVE_ALLOY_APP_NETWORK_APP_NETWORK_CONTEXT_H_
