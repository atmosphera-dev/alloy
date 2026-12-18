// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_APP_NETWORK_APP_DOWNLOAD_H_
#define BRAVE_ALLOY_APP_NETWORK_APP_DOWNLOAD_H_

#include <string>

namespace download {
class DownloadUrlParameters;
}

namespace alloy {

// Applies app ownership only to new downloads already bearing the reviewed
// APP_DOWNLOAD annotation. Frame association is kept for the CEF download
// handler, but no page service worker can intercept an app-owned download.
bool ConfigureAppDownload(download::DownloadUrlParameters& params,
                          const std::u16string& suggested_name);

}  // namespace alloy
#endif  // BRAVE_ALLOY_APP_NETWORK_APP_DOWNLOAD_H_
