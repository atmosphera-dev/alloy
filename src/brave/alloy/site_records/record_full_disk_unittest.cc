// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/task/sequenced_task_runner.h"
#include "base/test/task_environment.h"
#include "brave/alloy/site_records/record_cache_files.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/record_leveldb_env.h"
#include "brave/alloy/site_records/record_sqlite_vfs.h"
#include "sql/database.h"
#include "sql/statement.h"
#include "sql/test/test_helpers.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/leveldatabase/src/include/leveldb/env.h"
#include "third_party/sqlite/sqlite3.h"
#include "url/gurl.h"

// A full disk is an answer to the store that writes, not the end of the
// profile: nothing changes, reading works, and a site can go to make room.
namespace alloy::site_records {
namespace {

constexpr auto kPurpose = StorePurpose::kIndexedDb;
constexpr uint64_t kReserve = 32 * 1024 * 1024;

SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x71);
  return SecretKey(bytes);
}

TEST(RecordDiskSpaceTest, StoresLeaveTheReserveAlone) {
  // Unknown is not full: such a write fails by itself if it has to.
  EXPECT_TRUE(HasRoomToWrite({}, 0, 1 << 20));
  EXPECT_FALSE(HasRoomToWrite({.bytes = 0}, 0, 1));
  EXPECT_FALSE(HasRoomToWrite({.bytes = kReserve}, 0, 1));
  EXPECT_TRUE(HasRoomToWrite({.bytes = kReserve + (1 << 20)}, 0, 1));
  // A page of content takes up to three objects of two blocks each.
  EXPECT_FALSE(HasRoomToWrite({.bytes = kReserve + (5 << 20)}, 0, 1 << 20));
  EXPECT_TRUE(HasRoomToWrite({.bytes = kReserve + (7 << 20)}, 0, 1 << 20));
  // What was accepted before and still waits needs its room too.
  EXPECT_FALSE(HasRoomToWrite({.bytes = kReserve + (7 << 20)}, 8 << 20, 1));
  EXPECT_TRUE(HasRoomToWrite({.bytes = kReserve + (17 << 20)}, 8 << 20, 1));
  // A name alone may go deeper, but not to the ground.
  EXPECT_TRUE(HasRoomToWrite({.bytes = kReserve}, 0, 0));
  EXPECT_FALSE(HasRoomToWrite({.bytes = kReserve / 2}, 0, 0));
  // Many small files can run out of inodes first.
  EXPECT_FALSE(HasRoomToWrite({.bytes = uint64_t{1} << 40, .files = 100}, 0, 1));
  EXPECT_TRUE(HasRoomToWrite({.bytes = uint64_t{1} << 40, .files = 1 << 20}, 0, 1));
  // The largest file the format allows cannot wrap the estimate.
  EXPECT_FALSE(HasRoomToWrite({.bytes = uint64_t{1} << 40}, 0,
                              EncryptedFileContents::kMaxLength));
}

class RecordFullDiskTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Create(path_, TestKey(), {}, &fs_));
    Resolve();
  }

  void Resolve() {
    const GURL url("https://full.example/");
    ASSERT_EQ(FileStatus::kOk, fs_->ResolveRecord(url, url::Origin::Create(url),
                                                  true, &record_));
    cap_ = fs_->Capability(record_.id, kPurpose);
  }

  void Reopen() {
    ASSERT_EQ(FileStatus::kOk, fs_->Lock());
    fs_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestKey(), &fs_));
    Resolve();
  }

  // A little less than the reserve is left.
  void Fill() {
    fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = kReserve - 1}; });
  }
  void Clear() { fs_->SetFreeSpaceForTesting({}); }

  std::string Read(const std::shared_ptr<RecordFile>& file) {
    std::vector<uint8_t> bytes(100);
    size_t read = 0;
    EXPECT_EQ(FileStatus::kOk, file->Read(0, bytes, &read));
    return std::string(bytes.begin(), bytes.begin() + read);
  }

  std::vector<std::string> Rows(sql::Database& db) {
    std::vector<std::string> rows;
    sql::Statement query(db.GetUniqueStatement("SELECT v FROM t ORDER BY v"));
    while (query.Step()) {
      rows.push_back(query.ColumnString(0));
    }
    EXPECT_TRUE(query.Succeeded());
    return rows;
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> fs_;
  RecordInfo record_;
  RecordCapability cap_;
};

TEST_F(RecordFullDiskTest, RefusedWriteChangesNothingAndDeletionWorks) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "file",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("old"))));
  ASSERT_EQ(FileStatus::kOk, file->AppendBuffered(base::as_byte_span(std::string_view("-tail"))));
  Fill();
  const auto more = base::as_byte_span(std::string_view("new"));
  EXPECT_EQ(FileStatus::kNoSpace, file->Write(0, more));
  EXPECT_EQ(FileStatus::kNoSpace, file->AppendBuffered(more));
  EXPECT_TRUE(fs_->unlocked());
  // What was accepted before is still accepted, and can be published.
  EXPECT_EQ("old-tail", Read(file));
  EXPECT_EQ(FileStatus::kOk, file->Sync());

  // Everything that keeps the profile usable or makes room goes on.
  const std::string text = "settings";
  const SettingsReplacement settings{
      fs_->Capability(record_.id, StorePurpose::kSiteSettings),
      StorePurpose::kSiteSettings, "preferences", base::as_byte_span(text)};
  EXPECT_EQ(FileStatus::kOk, fs_->ReplaceSettings(base::span_from_ref(settings)));
  EXPECT_EQ(FileStatus::kOk, fs_->RecordVisit(record_.id, 1234));
  EXPECT_EQ(FileStatus::kOk, fs_->Rename(cap_, kPurpose, "file", "renamed"));
  EXPECT_EQ(FileStatus::kOk, file->SetLength(3));
  EXPECT_EQ(FileStatus::kOk, file->Close());
  std::shared_ptr<RecordFile> empty;
  EXPECT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "empty",
                                           RecordOpen::kCreate, &empty));
  EXPECT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "empty"));
  Reopen();
  Fill();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "renamed",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ("old", Read(file));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(record_.id, {}, &deletion));
  EXPECT_EQ(RecordDeletion::kDeleted, deletion);
  EXPECT_TRUE(fs_->unlocked());
  EXPECT_EQ(FileStatus::kOk, fs_->Lock());
}

TEST_F(RecordFullDiskTest, AcceptedWorkKeepsItsRoomUntilItIsPublished) {
  const auto page = base::as_byte_span(std::string_view("page"));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "file",
                                           RecordOpen::kCreate, &file));
  fs_->SetFreeSpaceForTesting([] {
    return DiskSpace{.bytes = kReserve + (2 << 20)};
  });
  // Sparse, so that each write is one small step.
  FileStatus status = FileStatus::kOk;
  uint64_t accepted = 0;
  while (accepted < 1000 && status == FileStatus::kOk) {
    status = file->Write(accepted * kRecordChunkSize, page);
    accepted += status == FileStatus::kOk;
  }
  // The disk still says what it said before, but this much is promised away.
  EXPECT_EQ(FileStatus::kNoSpace, status);
  EXPECT_GT(accepted, 10u);
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_EQ(FileStatus::kOk, file->Write(accepted * kRecordChunkSize, page));
}

TEST_F(RecordFullDiskTest, NamesStopBeforeTheReserveIsGone) {
  ASSERT_EQ(FileStatus::kOk, fs_->CreateDirectory(cap_, kPurpose, "a/b", true));
  fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = kReserve / 2}; });
  std::shared_ptr<RecordFile> file;
  EXPECT_EQ(FileStatus::kNoSpace, fs_->OpenFile(cap_, kPurpose, "file",
                                                RecordOpen::kCreate, &file));
  EXPECT_EQ(FileStatus::kNoSpace, fs_->CreateDirectory(cap_, kPurpose, "a/c"));
  // Opening a store asks for its directory every time; that one is there.
  EXPECT_EQ(FileStatus::kOk, fs_->CreateDirectory(cap_, kPurpose, "a/b", true));
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, "file", &info));
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, "a/c", &info));
  EXPECT_TRUE(fs_->unlocked());
}

TEST_F(RecordFullDiskTest, SqliteReportsFullAndGoesOnWhenThereIsRoom) {
  for (bool wal : {true, false}) {
    SCOPED_TRACE(wal);
    const base::FilePath name(wal ? "/wal" : "/rollback");
    {
      std::unique_ptr<RecordSqliteVfs> vfs;
      ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
      sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(wal)),
                       sql::test::kTestTag);
      ASSERT_TRUE(db.Open(name));
      ASSERT_TRUE(db.Execute("PRAGMA synchronous=FULL"));
      ASSERT_TRUE(db.Execute("CREATE TABLE t(v TEXT)"));
      ASSERT_TRUE(db.Execute("INSERT INTO t VALUES('before')"));
      Fill();
      EXPECT_FALSE(db.Execute("INSERT INTO t VALUES('refused')"));
      EXPECT_EQ(SQLITE_FULL, db.GetErrorCode());
      EXPECT_TRUE(fs_->unlocked());
      EXPECT_EQ(std::vector<std::string>{"before"}, Rows(db));
      Clear();
      EXPECT_TRUE(db.Execute("INSERT INTO t VALUES('later')"));
      EXPECT_EQ((std::vector<std::string>{"before", "later"}), Rows(db));
    }
    Reopen();
    // A database opens and reads while the disk is full.
    Fill();
    std::unique_ptr<RecordSqliteVfs> vfs;
    ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
    sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(wal)),
                     sql::test::kTestTag);
    ASSERT_TRUE(db.Open(name));
    EXPECT_EQ((std::vector<std::string>{"before", "later"}), Rows(db));
    db.Close();
    Clear();
  }
  EXPECT_TRUE(fs_->unlocked());
}

// The disk fills up at any point inside one transaction.
TEST_F(RecordFullDiskTest, SqliteKeepsWholeTransactionsWhereverTheDiskFills) {
  for (bool wal : {true, false}) {
    bool finished = false;
    int kept = 0;
    for (int writes = 0; writes < 60 && !finished; ++writes) {
      SCOPED_TRACE(testing::Message() << wal << " " << writes);
      const base::FilePath name("/db-" + std::to_string(wal) + "-" +
                                std::to_string(writes));
      const std::string old(6000, 'o');
      const std::string fresh(6000, 'f');
      bool accepted = false;
      {
        std::unique_ptr<RecordSqliteVfs> vfs;
        ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
        sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(wal)),
                         sql::test::kTestTag);
        ASSERT_TRUE(db.Open(name));
        ASSERT_TRUE(db.Execute("PRAGMA synchronous=FULL"));
        ASSERT_TRUE(db.Execute("CREATE TABLE t(v TEXT)"));
        ASSERT_TRUE(db.Execute("INSERT INTO t VALUES('" + old + "')"));
        int asked = 0;
        fs_->SetFreeSpaceForTesting([&] {
          return DiskSpace{.bytes = ++asked > writes ? 0 : uint64_t{1} << 40};
        });
        accepted = db.Execute("UPDATE t SET v='" + fresh + "'");
        finished = accepted && asked <= writes;
        EXPECT_TRUE(accepted || db.GetErrorCode() == SQLITE_FULL)
            << db.GetErrorMessage();
        EXPECT_TRUE(fs_->unlocked());
        db.Close();
        Clear();
      }
      std::unique_ptr<RecordSqliteVfs> vfs;
      ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
      sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(wal)),
                       sql::test::kTestTag);
      ASSERT_TRUE(db.Open(name));
      // Accepted is there. Refused is all or nothing: SQLite pads its log after
      // the commit frame, and when only the padding is refused, the next open
      // finds a complete transaction, as it would after a crash.
      const auto rows = Rows(db);
      ASSERT_EQ(1u, rows.size());
      EXPECT_TRUE(rows[0] == fresh || (!accepted && rows[0] == old));
      kept += !accepted && rows[0] == old;
      EXPECT_EQ("ok", sql::test::IntegrityCheck(db));
    }
    EXPECT_TRUE(finished);
    EXPECT_GT(kept, 0);
  }
}

TEST_F(RecordFullDiskTest, LevelDbAndCacheReportItToo) {
  std::unique_ptr<RecordLevelDbEnv> env;
  ASSERT_EQ(FileStatus::kOk, RecordLevelDbEnv::Create(fs_, cap_, kPurpose, &env));
  leveldb::WritableFile* raw = nullptr;
  ASSERT_TRUE(env->NewWritableFile("log", &raw).ok());
  std::unique_ptr<leveldb::WritableFile> log(raw);
  base::test::TaskEnvironment tasks;
  scoped_refptr<RecordCacheFileOperationsFactory> factory;
  ASSERT_EQ(FileStatus::kOk, RecordCacheFileOperationsFactory::Create(
      fs_, cap_, kPurpose, &factory));
  auto operations = factory->Create(base::SequencedTaskRunner::GetCurrentDefault());
  auto entry = operations->OpenFile(base::FilePath("/entry"),
      base::File::FLAG_CREATE | base::File::FLAG_WRITE | base::File::FLAG_READ);
  ASSERT_TRUE(entry->IsValid());
  Fill();
  EXPECT_TRUE(log->Append("refused").IsIOError());
  EXPECT_FALSE(entry->WriteAndCheck(0, base::as_byte_span(std::string_view("refused"))));
  EXPECT_EQ(base::File::FILE_ERROR_NO_SPACE, entry->error_details());
  EXPECT_TRUE(fs_->unlocked());
  Clear();
  EXPECT_TRUE(log->Append("accepted").ok());
  EXPECT_TRUE(log->Sync().ok());
  EXPECT_TRUE(log->Close().ok());
}

}  // namespace
}  // namespace alloy::site_records
