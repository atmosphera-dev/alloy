// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_file_system.h"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "base/command_line.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/test/multiprocess_test.h"
#include "base/time/time.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "testing/multiprocess_func_list.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {

constexpr int kInjectedCrash = 73;
constexpr auto kPurpose = StorePurpose::kIndexedDb;
constexpr size_t kPayloadSize = 9000;
// Small enough that the write itself has to put objects on disk early.
constexpr size_t kSmallStagingLimit = 4 * 4112;
// Sites that change in one publication.
constexpr int kManyRecords = 3;
// That has so many points to crash at, each with real flushes, that one test for all
// of them took most of the time a test may take.
constexpr int kParts = 4;
// More than any change has.
constexpr int kNoCrash = 1 << 20;

// Every part goes through the whole change, from its beginning to its end.
bool IsPointOfPart(int point, int part, int parts) {
  return point % parts == part;
}

GURL CrashSite(int index) {
  return GURL("https://crash" + (index ? std::to_string(index) : std::string()) + ".example/");
}

SecretKey CrashTestKey() {
  ObjectId bytes;
  bytes.fill(0x69);
  return SecretKey(bytes);
}

int ParseNumber(std::string_view text) {
  int value = -1;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  return result.ec == std::errc() && result.ptr == text.data() + text.size()
             ? value : -1;
}

}  // namespace

MULTIPROCESS_TEST_MAIN(AlloyRecordCrashChild) {
  const auto* command = base::CommandLine::ForCurrentProcess();
  const auto path = command->GetSwitchValuePath("record-profile");
  const auto receipt = command->GetSwitchValuePath("record-fault-receipt");
  const int target = ParseNumber(command->GetSwitchValueASCII("record-fault"));
  const bool deleting = command->HasSwitch("record-delete");
  const bool early = command->HasSwitch("record-early-writes");
  const int sites = command->HasSwitch("record-many") ? kManyRecords : 1;
  if (target < 1) {
    return 1;
  }
  std::shared_ptr<RecordFileSystem> fs;
  if (RecordFileSystem::Open(path, CrashTestKey(), &fs) != FileStatus::kOk) {
    return 2;
  }
  const GURL principal("https://crash.example/");
  RecordInfo record;
  if (fs->ResolveRecord(principal, url::Origin::Create(principal), false,
                          &record) != FileStatus::kOk) {
    return 3;
  }
  std::shared_ptr<RecordFile> file;
  if (fs->OpenFile(fs->Capability(record.id, kPurpose), kPurpose, "database",
                      RecordOpen::kOpen, &file) != FileStatus::kOk) {
    return 4;
  }
  // The other sites have changed too when the first one is published.
  std::vector<std::shared_ptr<RecordFile>> others;
  for (int i = 1; i < sites; ++i) {
    RecordInfo other;
    std::shared_ptr<RecordFile> changed;
    const std::string payload(kPayloadSize, 'N');
    if (fs->ResolveRecord(CrashSite(i), url::Origin::Create(CrashSite(i)), false,
                          &other) != FileStatus::kOk ||
        fs->OpenFile(fs->Capability(other.id, kPurpose), kPurpose, "database",
                     RecordOpen::kOpen, &changed) != FileStatus::kOk ||
        changed->Write(0, base::as_byte_span(payload)) != FileStatus::kOk) {
      return 7;
    }
    others.push_back(std::move(changed));
  }
  if (early) {
    fs->SetStagingLimitForTesting(kSmallStagingLimit);
  }
  int count = 0;
  std::vector<std::string> passed;
  fs->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    passed.push_back(std::to_string(static_cast<int>(fence)));
    if (++count == target) {
      if (!base::WriteFile(receipt, std::to_string(static_cast<int>(fence)))) {
        _exit(5);
      }
      // Deliberately skip every destructor, close, Lock and graceful recovery.
      _exit(kInjectedCrash);
    }
    return FileStatus::kOk;
  });
  FileStatus status;
  if (deleting) {
    RecordDeletion result;
    // Objects that wait for a commit must not outlive their record either.
    const std::string payload(kPayloadSize, 'N');
    status = file->Write(0, base::as_byte_span(payload));
    if (status == FileStatus::kOk) {
      status = fs->DeleteRecord(record.id, {}, &result);
    }
  } else {
    const std::string payload(kPayloadSize, 'N');
    status = file->Write(0, base::as_byte_span(payload));
    if (status == FileStatus::kOk) {
      status = file->Sync();
    }
  }
  if (target == kNoCrash && !base::WriteFile(receipt, base::JoinString(passed, " "))) {
    _exit(5);
  }
  // The non-faulted final iteration crashes AFTER the operation acknowledged
  // success, proving its result survives without a later close/Lock flush.
  _exit(status == FileStatus::kOk ? 0 : 6);
}

// Ends right after a Sync() that another thread's publication answered.
MULTIPROCESS_TEST_MAIN(AlloyRecordSharedSyncChild) {
  const auto path =
      base::CommandLine::ForCurrentProcess()->GetSwitchValuePath("record-profile");
  std::shared_ptr<RecordFileSystem> fs;
  if (RecordFileSystem::Open(path, CrashTestKey(), &fs) != FileStatus::kOk) {
    return 2;
  }
  std::vector<std::shared_ptr<RecordFile>> files(2);
  const std::string payload(kPayloadSize, 'N');
  for (int i = 0; i < 2; ++i) {
    RecordInfo record;
    if (fs->ResolveRecord(CrashSite(i), url::Origin::Create(CrashSite(i)), false,
                          &record) != FileStatus::kOk ||
        fs->OpenFile(fs->Capability(record.id, kPurpose), kPurpose, "database",
                     RecordOpen::kOpen, &files[i]) != FileStatus::kOk ||
        files[i]->Write(0, base::as_byte_span(payload)) != FileStatus::kOk) {
      return 3;
    }
  }
  int publications = 0;
  std::thread covered;
  fs->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (!covered.joinable()) {
      covered = std::thread([&] {
        const auto status = files[1]->Sync();
        _exit(status != FileStatus::kOk ? 6 : publications == 1 ? 0 : 8);
      });
      while (fs->WaitingForTesting() == 0) {
        std::this_thread::yield();
      }
    }
    publications += fence == PublishFence::kRootRenamed;
    return FileStatus::kOk;
  });
  if (files[0]->Sync() != FileStatus::kOk) {
    _exit(5);
  }
  covered.join();
  return 9;
}

namespace {

class RecordFileCrashTest : public testing::Test {
 protected:
  static std::string ReadSite(RecordFileSystem& fs, int index) {
    RecordInfo record;
    EXPECT_EQ(FileStatus::kOk, fs.ResolveRecord(CrashSite(index),
        url::Origin::Create(CrashSite(index)), false, &record));
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk, fs.OpenFile(fs.Capability(record.id, kPurpose),
        kPurpose, "database", RecordOpen::kOpen, &file));
    std::vector<uint8_t> bytes(kPayloadSize + 1);
    size_t read = 0;
    EXPECT_EQ(FileStatus::kOk, file->Read(0, bytes, &read));
    return std::string(bytes.begin(), bytes.begin() + read);
  }

  // Makes a profile, changes it in another process that dies at `point`, and looks at
  // what is there. `passed` gets the fence of the crash, or all of them for kNoCrash.
  static void CrashAt(int point, bool deleting, bool early, int sites,
                      bool* crashed, std::vector<PublishFence>* passed) {
    SCOPED_TRACE(point);
    base::ScopedTempDir temp;
    ASSERT_TRUE(temp.CreateUniqueTempDir());
    const auto path = temp.GetPath().AppendASCII("profile");
    const auto receipt = temp.GetPath().AppendASCII("fault-receipt");
    std::shared_ptr<RecordFileSystem> fs;
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Create(path, CrashTestKey(), {}, &fs));
    const GURL principal("https://crash.example/");
    RecordInfo record;
    ASSERT_EQ(FileStatus::kOk, fs->ResolveRecord(principal,
        url::Origin::Create(principal), true, &record));
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, fs->OpenFile(fs->Capability(record.id, kPurpose),
        kPurpose, "database", RecordOpen::kCreate, &file));
    const auto directory = path.AppendASCII(ObjectName(record.directory));
    const std::string old(kPayloadSize, 'O');
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(old)));
    ASSERT_EQ(FileStatus::kOk, file->Close());
    for (int i = 1; i < sites; ++i) {
      RecordInfo other;
      std::shared_ptr<RecordFile> written;
      ASSERT_EQ(FileStatus::kOk, fs->ResolveRecord(CrashSite(i),
          url::Origin::Create(CrashSite(i)), true, &other));
      ASSERT_EQ(FileStatus::kOk, fs->OpenFile(fs->Capability(other.id, kPurpose),
          kPurpose, "database", RecordOpen::kCreate, &written));
      ASSERT_EQ(FileStatus::kOk, written->Write(0, base::as_byte_span(old)));
      ASSERT_EQ(FileStatus::kOk, written->Close());
    }
    ASSERT_EQ(FileStatus::kOk, fs->Lock());
    fs.reset();

    auto command = base::GetMultiProcessTestChildBaseCommandLine();
    command.AppendSwitchPath("record-profile", path);
    command.AppendSwitchPath("record-fault-receipt", receipt);
    command.AppendSwitchASCII("record-fault", std::to_string(point));
    if (deleting) {
      command.AppendSwitch("record-delete");
    }
    if (early) {
      command.AppendSwitch("record-early-writes");
    }
    if (sites > 1) {
      command.AppendSwitch("record-many");
    }
    auto child = base::SpawnMultiProcessTestChild("AlloyRecordCrashChild",
                                                   command, {});
    ASSERT_TRUE(child.IsValid());
    int exit = -1;
    const bool stopped = base::WaitForMultiprocessTestChildExit(
        child, base::Seconds(30), &exit);
    if (!stopped) {
      base::TerminateMultiProcessTestChild(child, 99, true);
    }
    ASSERT_TRUE(stopped);
    ASSERT_TRUE(exit == 0 || exit == kInjectedCrash) << exit;
    *crashed = exit == kInjectedCrash;
    if (*crashed || point == kNoCrash) {
      std::string fences;
      ASSERT_TRUE(base::ReadFileToString(receipt, &fences));
      for (const auto fence : base::SplitStringPiece(
               fences, " ", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL)) {
        const auto number = ParseNumber(fence);
        ASSERT_GE(number, 0);
        ASSERT_LE(number, static_cast<int>(PublishFence::kRecordDirectorySynced));
        passed->push_back(static_cast<PublishFence>(number));
      }
    }

    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Open(path, CrashTestKey(), &fs));
    const auto found = fs->ResolveRecord(principal,
        url::Origin::Create(principal), false, &record);
    if (deleting && found == FileStatus::kNotFound) {
      std::vector<RecordInfo> records;
      ASSERT_EQ(FileStatus::kOk, fs->ListRecords(&records));
      EXPECT_TRUE(records.empty());
      EXPECT_FALSE(base::DirectoryExists(directory));
    } else {
      ASSERT_EQ(FileStatus::kOk, found);
      ASSERT_EQ(FileStatus::kOk, fs->OpenFile(fs->Capability(record.id, kPurpose),
          kPurpose, "database", RecordOpen::kOpen, &file));
      // Whatever the crash left is gone with the first open: one namespace
      // page, 3 data pages and 5 map pages.
      EXPECT_EQ(9u, CountFiles(directory));
      std::vector<uint8_t> bytes(kPayloadSize);
      size_t read = 0;
      ASSERT_EQ(FileStatus::kOk, file->Read(0, bytes, &read));
      ASSERT_EQ(kPayloadSize, read);
      const std::string actual(bytes.begin(), bytes.end());
      if (deleting) {
        EXPECT_EQ(old, actual);
      } else {
        EXPECT_TRUE(actual == old || actual == std::string(kPayloadSize, 'N'));
        if (exit == 0) {
          EXPECT_EQ(std::string(kPayloadSize, 'N'), actual);
        }
        // One publication: what the first site shows, all of them show.
        for (int i = 1; i < sites; ++i) {
          EXPECT_EQ(actual, ReadSite(*fs, i)) << i;
        }
      }
    }
    if (exit == 0 && deleting) {
      EXPECT_EQ(FileStatus::kNotFound, found);
    }
  }

  // Dies at each point of the change, or at those of one part, and once after it.
  void RunEveryFence(bool deleting, bool early, int sites = 1, int part = 0,
                     int parts = 1) {
    std::vector<PublishFence> covered;
    bool crashed = true;
    int crashes = 0;
    for (int point = 1; point <= 128 * sites && crashed; ++point) {
      if (IsPointOfPart(point, part, parts)) {
        ASSERT_NO_FATAL_FAILURE(CrashAt(point, deleting, early, sites, &crashed, &covered));
        crashes += crashed;
      }
    }
    EXPECT_FALSE(crashed);
    EXPECT_GT(crashes, 0);
    if (parts == 1) {
      ExpectEveryKind(covered, deleting, early);
    }
    RecordProperty("crashed_fence_occurrences", crashes);
  }

  static void ExpectEveryKind(const std::vector<PublishFence>& passed,
                              bool deleting, bool early) {
    const std::set<PublishFence> covered(passed.begin(), passed.end());
    for (auto fence : {PublishFence::kAllObjectsSynced,
                       PublishFence::kObjectsDirectorySynced,
                       PublishFence::kAllDirectoriesSynced,
                       PublishFence::kRootWritten, PublishFence::kRootSynced,
                       PublishFence::kRootRenamed,
                       PublishFence::kRootDirectorySynced,
                       PublishFence::kObsoleteObjectsUnlinked,
                       PublishFence::kObsoleteDirectorySynced}) {
      EXPECT_TRUE(covered.contains(fence)) << static_cast<int>(fence);
    }
    EXPECT_EQ(early, covered.contains(PublishFence::kEarlyObjectsWritten));
    if (!deleting) {
      EXPECT_TRUE(covered.contains(PublishFence::kObjectWritten));
      EXPECT_TRUE(covered.contains(PublishFence::kObjectBatchWritten));
      EXPECT_TRUE(covered.contains(PublishFence::kObjectSynced));
    } else {
      EXPECT_TRUE(covered.contains(PublishFence::kRecordDirectoryUnlinked));
      EXPECT_TRUE(covered.contains(PublishFence::kRecordDirectorySynced));
    }
    RecordProperty("covered_fence_types", static_cast<int>(covered.size()));
  }

  static size_t CountFiles(const base::FilePath& directory) {
    base::FileEnumerator files(directory, false, base::FileEnumerator::FILES);
    size_t count = 0;
    while (!files.Next().empty()) {
      ++count;
    }
    return count;
  }
};

TEST_F(RecordFileCrashTest, ActualProcessCrashAtEveryWritePublishFence) {
  RunEveryFence(false, false);
}

TEST_F(RecordFileCrashTest, ActualProcessCrashAtEveryFenceWithEarlyWrites) {
  RunEveryFence(false, true);
}

TEST_F(RecordFileCrashTest, SyncAnsweredByAnotherPublicationSurvivesACrash) {
  base::ScopedTempDir temp;
  ASSERT_TRUE(temp.CreateUniqueTempDir());
  const auto path = temp.GetPath().AppendASCII("profile");
  std::shared_ptr<RecordFileSystem> fs;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path, CrashTestKey(), {}, &fs));
  for (int i = 0; i < 2; ++i) {
    RecordInfo record;
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, fs->ResolveRecord(CrashSite(i),
        url::Origin::Create(CrashSite(i)), true, &record));
    ASSERT_EQ(FileStatus::kOk, fs->OpenFile(fs->Capability(record.id, kPurpose),
        kPurpose, "database", RecordOpen::kCreate, &file));
  }
  ASSERT_EQ(FileStatus::kOk, fs->Lock());
  fs.reset();
  auto command = base::GetMultiProcessTestChildBaseCommandLine();
  command.AppendSwitchPath("record-profile", path);
  auto child = base::SpawnMultiProcessTestChild("AlloyRecordSharedSyncChild", command, {});
  ASSERT_TRUE(child.IsValid());
  int exit = -1;
  const bool stopped =
      base::WaitForMultiprocessTestChildExit(child, base::Seconds(30), &exit);
  if (!stopped) {
    base::TerminateMultiProcessTestChild(child, 99, true);
  }
  ASSERT_TRUE(stopped);
  EXPECT_EQ(0, exit);
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path, CrashTestKey(), &fs));
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(std::string(kPayloadSize, 'N'), ReadSite(*fs, i)) << i;
  }
}

class SeveralSitesCrashTest : public RecordFileCrashTest,
                              public testing::WithParamInterface<int> {};
INSTANTIATE_TEST_SUITE_P(Parts, SeveralSitesCrashTest, testing::Range(0, kParts));

TEST_P(SeveralSitesCrashTest, ActualProcessCrashWhileTheyArePublished) {
  RunEveryFence(false, false, kManyRecords, GetParam(), kParts);
}

TEST_F(RecordFileCrashTest, ThePartsOfSeveralSitesHaveEveryPointOnce) {
  bool crashed = true;
  std::vector<PublishFence> points;
  ASSERT_NO_FATAL_FAILURE(CrashAt(kNoCrash, false, false, kManyRecords, &crashed, &points));
  EXPECT_FALSE(crashed);
  ExpectEveryKind(points, false, false);
  std::vector<int> taken(kParts);
  for (int point = 1; point <= static_cast<int>(points.size()); ++point) {
    int parts = 0;
    for (int part = 0; part < kParts; ++part) {
      const bool takes = IsPointOfPart(point, part, kParts);
      parts += takes;
      taken[part] += takes;
    }
    EXPECT_EQ(1, parts) << point;
  }
  // And about as many each.
  const auto [least, most] = std::ranges::minmax(taken);
  EXPECT_GT(least, 0);
  EXPECT_LE(most - least, 1);
}

TEST_F(RecordFileCrashTest, ActualProcessCrashAtEveryDeletionPublishFence) {
  RunEveryFence(true, false);
}

TEST_F(RecordFileCrashTest, ActualProcessCrashAtEveryDeletionFenceWithEarlyWrites) {
  RunEveryFence(true, true);
}

}  // namespace
}  // namespace alloy::site_records
