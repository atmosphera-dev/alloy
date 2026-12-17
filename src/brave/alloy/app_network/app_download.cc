// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/app_network/app_download.h"

#include "components/download/public/common/download_url_parameters.h"
#include "net/base/alloy_app_network_policy.h"
#include "net/base/alloy_traffic_class.h"

namespace alloy {

bool ConfigureAppDownload(download::DownloadUrlParameters& params,
                          const std::u16string& suggested_name) {
  const int annotation = params.GetNetworkTrafficAnnotation().unique_id_hash_code;
  if (!net::IsAlloyAppDownloadOwner(annotation) ||
      !net::IsAlloyAppHttpUrl(params.url())) {
    return false;
  }
  params.set_alloy_download_owner(annotation);
  params.set_content_initiated(false);
  params.set_skip_service_worker_interception(true);
  params.set_suggested_name(suggested_name);
  return true;
}

}  // namespace alloy
