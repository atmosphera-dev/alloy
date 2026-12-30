// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/downloads/download_answers.h"

#include <memory>

#include "base/supports_user_data.h"
#include "components/download/public/common/download_interrupt_reasons.h"
#include "components/download/public/common/download_item.h"

namespace alloy::downloads {
namespace {

const int kPauseWish = 0;

bool FailedBecauseOfItsPlace(download::DownloadInterruptReason reason) {
  switch (reason) {
    case download::DOWNLOAD_INTERRUPT_REASON_FILE_FAILED:
    case download::DOWNLOAD_INTERRUPT_REASON_FILE_ACCESS_DENIED:
    case download::DOWNLOAD_INTERRUPT_REASON_FILE_NO_SPACE:
    case download::DOWNLOAD_INTERRUPT_REASON_FILE_NAME_TOO_LONG:
    case download::DOWNLOAD_INTERRUPT_REASON_FILE_TOO_LARGE:
      return true;
    default:
      return false;
  }
}

}  // namespace

std::optional<download::DownloadTargetInfo> AcceptedTarget(
    const download::DownloadItem& item) {
  if (item.GetTargetFilePath().empty() ||
      FailedBecauseOfItsPlace(item.GetLastReason())) {
    return std::nullopt;
  }
  download::DownloadTargetInfo target;
  target.target_path = item.GetTargetFilePath();
  // The part that is there already, or a new start at the same place.
  target.intermediate_path = item.GetFullPath().empty()
                                 ? item.GetTargetFilePath()
                                 : item.GetFullPath();
  return target;
}

bool WaitsForPlace(const download::DownloadItem& item) {
  return item.GetState() == download::DownloadItem::IN_PROGRESS &&
         item.GetFullPath().empty();
}

void SetPauseWish(download::DownloadItem& item, bool pause) {
  if (pause) {
    item.SetUserData(&kPauseWish, std::make_unique<base::SupportsUserData::Data>());
  } else {
    item.RemoveUserData(&kPauseWish);
  }
}

bool TakePauseWish(download::DownloadItem& item) {
  if (!item.GetUserData(&kPauseWish) || item.GetFullPath().empty() ||
      item.GetState() != download::DownloadItem::IN_PROGRESS) {
    return false;
  }
  SetPauseWish(item, false);
  return true;
}

bool ResumesNow(download::DownloadItem& item) {
  SetPauseWish(item, false);
  return !WaitsForPlace(item) && item.CanResume();
}

}  // namespace alloy::downloads
