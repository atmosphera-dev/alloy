// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_network_context.h"

#include <utility>

#include "base/check.h"
#include "base/no_destructor.h"
#include "base/process/alloy_guest_runtime.h"
#include "brave/alloy/app_network/app_download.h"
#include "components/keyed_service/content/browser_context_keyed_service_shutdown_notifier_factory.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/download_manager.h"
#include "content/public/browser/download_request_utils.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/browser/web_contents.h"
#include "net/base/alloy_app_network_policy.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"

namespace alloy {
namespace {

class AppRequestShutdownNotifierFactory final
    : public BrowserContextKeyedServiceShutdownNotifierFactory {
 public:
  AppRequestShutdownNotifierFactory()
      : BrowserContextKeyedServiceShutdownNotifierFactory(
            "AlloyAppRequestShutdown") {}
};

AppRequestShutdownNotifierFactory* g_request_shutdown_notifier_factory =
    nullptr;

KeyedServiceShutdownNotifier* RequestShutdownNotifier(
    content::BrowserContext& context) {
  CHECK(g_request_shutdown_notifier_factory);
  return g_request_shutdown_notifier_factory->Get(&context);
}

}  // namespace

void EnsureAppRequestShutdownNotifierFactoryBuilt() {
  static base::NoDestructor<AppRequestShutdownNotifierFactory> factory;
  g_request_shutdown_notifier_factory = factory.get();
}

std::unique_ptr<AppRequest> StartAppRequest(
    content::BrowserContext& context,
    AlloyAppRequestPurpose purpose,
    AppRequest::Options options,
    AppRequest::DataCallback data,
    AppRequest::Completion done) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  if (alloy_guest_is_runtime() || context.ShutdownStarted())
    return nullptr;
  auto* shutdown = RequestShutdownNotifier(context);
  if (!shutdown)
    return nullptr;
  auto factory = context.GetDefaultStoragePartition()
                     ->GetURLLoaderFactoryForBrowserProcess();
  return AppRequest::Start(std::move(factory), *shutdown, purpose,
                           std::move(options), std::move(data), std::move(done));
}

bool StartAppDownload(
    content::WebContents& web_contents,
    AlloyAppRequestPurpose purpose,
    const GURL& url,
    const std::u16string& suggested_name,
    download::DownloadUrlParameters::OnStartedCallback started) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  auto* context = web_contents.GetBrowserContext();
  if (alloy_guest_is_runtime() || web_contents.IsBeingDestroyed() ||
      context->ShutdownStarted() ||
      purpose != AlloyAppRequestPurpose::kAppDownload ||
      !net::IsAlloyAppHttpUrl(url)) {
    return false;
  }
  auto params = content::DownloadRequestUtils::CreateDownloadForWebContentsMainFrame(
      &web_contents, url, *AlloyAppTrafficAnnotation(purpose));
  if (!ConfigureAppDownload(*params, suggested_name))
    return false;
  params->set_callback(std::move(started));
  context->GetDownloadManager()->DownloadUrl(std::move(params));
  return true;
}

}  // namespace alloy
