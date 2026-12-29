// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
// What an app has answered, or may not be asked again, about one download.
#ifndef BRAVE_ALLOY_DOWNLOADS_DOWNLOAD_ANSWERS_H_
#define BRAVE_ALLOY_DOWNLOADS_DOWNLOAD_ANSWERS_H_

#include <optional>

#include "components/download/public/common/download_target_info.h"

namespace download {
class DownloadItem;
}

namespace alloy::downloads {

// The place that the app accepted before a download was interrupted, for a
// download that goes on. Nothing if there is no such place or if the download
// failed because of it: then the app has to be asked.
std::optional<download::DownloadTargetInfo> AcceptedTarget(
    const download::DownloadItem& item);

}  // namespace alloy::downloads

#endif  // BRAVE_ALLOY_DOWNLOADS_DOWNLOAD_ANSWERS_H_
