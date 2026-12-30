// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/downloads/download_answers.h"

#include <memory>

#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "components/download/public/common/download_destination_observer.h"
#include "components/download/public/common/download_file.h"
#include "components/download/public/common/download_interrupt_reasons.h"
#include "components/download/public/common/download_save_info.h"
#include "components/download/public/common/input_stream.h"
#include "components/download/public/common/mock_download_item.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::downloads {
namespace {

using testing::ReturnRef;
using testing::Return;

class DownloadAnswersTest : public testing::Test {
 protected:
  DownloadAnswersTest() {
    ON_CALL(item_, GetTargetFilePath()).WillByDefault(ReturnRef(target_));
    ON_CALL(item_, GetFullPath()).WillByDefault(ReturnRef(file_));
    LastReason(download::DOWNLOAD_INTERRUPT_REASON_NONE);
    State(download::DownloadItem::IN_PROGRESS);
  }
  void LastReason(download::DownloadInterruptReason reason) {
    ON_CALL(item_, GetLastReason()).WillByDefault(Return(reason));
  }
  void State(download::DownloadItem::DownloadState state) {
    ON_CALL(item_, GetState()).WillByDefault(Return(state));
  }

  base::FilePath target_;
  base::FilePath file_;
  testing::NiceMock<download::MockDownloadItem> item_;
};

TEST_F(DownloadAnswersTest, ANewDownloadHasNoAcceptedTarget) {
  EXPECT_FALSE(AcceptedTarget(item_));
}

TEST_F(DownloadAnswersTest, AResumedDownloadKeepsItsTargetAndItsPart) {
  target_ = base::FilePath("/kept/name");
  file_ = base::FilePath("/kept/name (1)");
  LastReason(
      download::DOWNLOAD_INTERRUPT_REASON_SERVER_CONTENT_LENGTH_MISMATCH);
  const auto kept = AcceptedTarget(item_);
  ASSERT_TRUE(kept);
  EXPECT_EQ(target_, kept->target_path);
  EXPECT_EQ(file_, kept->intermediate_path);
  EXPECT_EQ(download::DOWNLOAD_INTERRUPT_REASON_NONE, kept->interrupt_reason);
}

TEST_F(DownloadAnswersTest, ARestartedDownloadBeginsAtItsTarget) {
  target_ = base::FilePath("/kept/name");
  LastReason(download::DOWNLOAD_INTERRUPT_REASON_SERVER_NO_RANGE);
  const auto kept = AcceptedTarget(item_);
  ASSERT_TRUE(kept);
  EXPECT_EQ(target_, kept->target_path);
  EXPECT_EQ(target_, kept->intermediate_path);
}

TEST_F(DownloadAnswersTest, AFailedPlaceIsAskedAgain) {
  target_ = base::FilePath("/full/name");
  file_ = target_;
  for (auto reason : {download::DOWNLOAD_INTERRUPT_REASON_FILE_FAILED,
                      download::DOWNLOAD_INTERRUPT_REASON_FILE_ACCESS_DENIED,
                      download::DOWNLOAD_INTERRUPT_REASON_FILE_NO_SPACE,
                      download::DOWNLOAD_INTERRUPT_REASON_FILE_NAME_TOO_LONG,
                      download::DOWNLOAD_INTERRUPT_REASON_FILE_TOO_LARGE}) {
    LastReason(reason);
    EXPECT_FALSE(AcceptedTarget(item_)) << reason;
  }
}

TEST_F(DownloadAnswersTest, OnlyADownloadWithoutAPlaceWaitsForOne) {
  download::DownloadSaveInfo info;
  EXPECT_FALSE(info.HasPlace());
  info.file_path = base::FilePath("/kept/name");
  EXPECT_TRUE(info.HasPlace());

  download::DownloadSaveInfo memory;
  memory.use_in_memory_file = true;
  EXPECT_TRUE(memory.HasPlace());

  download::DownloadSaveInfo app;
  app.app_destination_factory = base::BindOnce(
      [](std::unique_ptr<download::DownloadSaveInfo>,
         std::unique_ptr<download::InputStream>,
         base::WeakPtr<download::DownloadDestinationObserver>)
          -> download::DownloadFile* { return nullptr; });
  EXPECT_TRUE(app.HasPlace());
}

TEST_F(DownloadAnswersTest, APauseWishWaitsForThePlaceAndCountsOnce) {
  EXPECT_TRUE(WaitsForPlace(item_));
  EXPECT_FALSE(TakePauseWish(item_));
  SetPauseWish(item_, true);
  EXPECT_FALSE(TakePauseWish(item_));
  file_ = base::FilePath("/kept/name");
  EXPECT_FALSE(WaitsForPlace(item_));
  EXPECT_TRUE(TakePauseWish(item_));
  EXPECT_FALSE(TakePauseWish(item_));
}

TEST_F(DownloadAnswersTest, TheLastWishCounts) {
  SetPauseWish(item_, true);
  SetPauseWish(item_, false);
  file_ = base::FilePath("/kept/name");
  EXPECT_FALSE(TakePauseWish(item_));
}

TEST_F(DownloadAnswersTest, AResumeTakesBackAWishThatAFailedPlaceHasLeft) {
  ON_CALL(item_, CanResume()).WillByDefault(Return(true));
  SetPauseWish(item_, true);
  State(download::DownloadItem::INTERRUPTED);
  LastReason(download::DOWNLOAD_INTERRUPT_REASON_FILE_NO_SPACE);
  EXPECT_TRUE(ResumesNow(item_));
  State(download::DownloadItem::IN_PROGRESS);
  file_ = base::FilePath("/good/name");
  EXPECT_FALSE(TakePauseWish(item_));
}

TEST_F(DownloadAnswersTest, ThereIsNothingToResumeWithoutAPlace) {
  ON_CALL(item_, CanResume()).WillByDefault(Return(true));
  SetPauseWish(item_, true);
  EXPECT_FALSE(ResumesNow(item_));
  file_ = base::FilePath("/kept/name");
  EXPECT_FALSE(TakePauseWish(item_));
}

TEST_F(DownloadAnswersTest, AnEndedDownloadIsNotPaused) {
  SetPauseWish(item_, true);
  State(download::DownloadItem::CANCELLED);
  EXPECT_FALSE(WaitsForPlace(item_));
  EXPECT_FALSE(TakePauseWish(item_));
}

}  // namespace
}  // namespace alloy::downloads
