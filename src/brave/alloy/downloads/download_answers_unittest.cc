// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/downloads/download_answers.h"

#include "base/files/file_path.h"
#include "components/download/public/common/download_interrupt_reasons.h"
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
  }
  void LastReason(download::DownloadInterruptReason reason) {
    ON_CALL(item_, GetLastReason()).WillByDefault(Return(reason));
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

}  // namespace
}  // namespace alloy::downloads
