// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <algorithm>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/strings/cstring_view.h"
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

  std::string ReadAll(const std::shared_ptr<RecordFile>& file) {
    std::vector<uint8_t> bytes(200000);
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

TEST_F(RecordFullDiskTest, AnEmptyWriteNeedsNoRoom) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "file", RecordOpen::kCreate, &file));
  fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 0}; });
  EXPECT_EQ(FileStatus::kOk, file->Write(0, {}));
  EXPECT_EQ(FileStatus::kOk, file->AppendBuffered({}));
  EXPECT_EQ("", Read(file));
  Clear();
  // Also when content that was accepted before is still on its way.
  ASSERT_EQ(FileStatus::kOk, file->AppendBuffered(base::as_byte_span(std::string_view("tail"))));
  fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 0}; });
  EXPECT_EQ(FileStatus::kOk, file->AppendBuffered({}));
  EXPECT_EQ(FileStatus::kOk, file->Write(0, {}));
  EXPECT_EQ(FileStatus::kNoSpace, file->Write(0, base::as_byte_span(std::string_view("x"))));
  EXPECT_EQ("tail", Read(file));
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

// A store asks why a call failed. The answer is about that call, not about one that
// was refused before it.
TEST_F(RecordFullDiskTest, OnlyTheFailedCallTellsWhy) {
  std::unique_ptr<RecordSqliteVfs> vfs;
  ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
  sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
  ASSERT_TRUE(db.Open(base::FilePath("/db")));
  ASSERT_TRUE(db.Execute("PRAGMA synchronous=FULL"));
  ASSERT_TRUE(db.Execute("CREATE TABLE t(v TEXT)"));
  Fill();
  EXPECT_FALSE(db.Execute("INSERT INTO t VALUES('refused')"));
  EXPECT_EQ(FileStatus::kNoSpace, vfs->StatusOf(db.GetErrorCode()));
  Clear();
  EXPECT_EQ(FileStatus::kNoSpace, vfs->last_status());
  // The content is damaged, whatever the disk said before.
  EXPECT_EQ(FileStatus::kIntegrity, vfs->StatusOf(SQLITE_CORRUPT_VTAB));
  EXPECT_EQ(FileStatus::kIntegrity, vfs->StatusOf(SQLITE_NOTADB));
  // The files did what was asked.
  EXPECT_EQ(FileStatus::kOk, vfs->StatusOf(SQLITE_ERROR));
  EXPECT_EQ(FileStatus::kOk, vfs->StatusOf(SQLITE_IOERR_WRITE));
  EXPECT_EQ(FileStatus::kBusy, vfs->StatusOf(SQLITE_BUSY_SNAPSHOT));
  // A name that is not there is no fault, but it is an I/O error for SQLite.
  sqlite3* missing = nullptr;
  EXPECT_EQ(SQLITE_CANTOPEN, sqlite3_open_v2("/missing", &missing, SQLITE_OPEN_READONLY, vfs->name()));
  sqlite3_close(missing);
  EXPECT_EQ(FileStatus::kNotFound, vfs->StatusOf(SQLITE_CANTOPEN));
  Fill();
  EXPECT_FALSE(db.Execute("INSERT INTO t VALUES('refused')"));
  Clear();
  EXPECT_EQ(FileStatus::kNotFound, vfs->StatusOf(SQLITE_CANTOPEN));
  // Nothing can be said about the content of a locked record.
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_FALSE(db.Execute("INSERT INTO t VALUES('late')"));
  EXPECT_EQ(FileStatus::kDenied, vfs->StatusOf(db.GetErrorCode()));
  EXPECT_EQ(FileStatus::kDenied, vfs->StatusOf(SQLITE_ERROR));
  db.Close();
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

TEST_F(RecordFullDiskTest, RefusedAppendTakesNothing) {
  const std::string first(30000, 'a');
  const std::string more(40000, 'b');
  // Every object goes to the disk at once, so the append meets a full one, in
  // the first or in a later piece of what it adds.
  fs_->SetStagingLimitForTesting(1);
  bool finished = false;
  int refused = 0;
  for (int objects = 0; objects < 400 && !finished; objects += 9) {
    SCOPED_TRACE(objects);
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "log" + std::to_string(objects),
                                             RecordOpen::kCreate, &file));
    ASSERT_EQ(FileStatus::kOk, file->AppendBuffered(base::as_byte_span(first)));
    int written = 0;
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
      return fence == PublishFence::kObjectWritten && ++written > objects
                 ? FileStatus::kNoSpace : FileStatus::kOk;
    });
    const auto status = file->AppendBuffered(base::as_byte_span(more));
    fs_->SetFaultForTesting({});
    finished = status == FileStatus::kOk;
    RecordFileInfo info;
    ASSERT_EQ(FileStatus::kOk, file->GetInfo(&info));
    if (!finished) {
      ++refused;
      EXPECT_EQ(FileStatus::kNoSpace, status);
      EXPECT_TRUE(fs_->unlocked());
      EXPECT_EQ(first.size(), info.length);
      EXPECT_EQ(first, ReadAll(file));
      EXPECT_EQ(FileStatus::kOk, file->AppendBuffered(base::as_byte_span(more)));
    }
    EXPECT_EQ(first + more, ReadAll(file));
    EXPECT_EQ(FileStatus::kOk, file->Close());
  }
  EXPECT_TRUE(finished);
  EXPECT_GT(refused, 2);
}

// Accepted means that the publication has its room, whatever else waits.
TEST_F(RecordFullDiskTest, WhatIsAcceptedFitsInWhatWasFree) {
  constexpr uint64_t kFree = 2 << 20;
  for (bool append : {true, false}) {
    SCOPED_TRACE(append);
    Clear();
    std::vector<std::shared_ptr<RecordFile>> files(100);
    for (size_t i = 0; i < files.size(); ++i) {
      ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose,
          std::to_string(append) + "-" + std::to_string(i), RecordOpen::kCreate, &files[i]));
    }
    fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = kReserve + kFree}; });
    const std::string bytes(append ? 30000 : 10, 'x');
    const auto add = [&](RecordFile& file) {
      return append ? file.AppendBuffered(base::as_byte_span(bytes))
                    : file.Write(0, base::as_byte_span(bytes));
    };
    size_t accepted = 0;
    auto status = FileStatus::kOk;
    while (accepted < files.size() &&
           (status = add(*files[accepted])) == FileStatus::kOk) {
      ++accepted;
    }
    EXPECT_EQ(FileStatus::kNoSpace, status);
    EXPECT_GT(accepted, 0u);
    uint64_t objects = 0;
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
      objects += fence == PublishFence::kObjectWritten;
      return FileStatus::kOk;
    });
    EXPECT_EQ(FileStatus::kOk, fs_->Sync());
    fs_->SetFaultForTesting({});
    EXPECT_LE(objects * 2 * kRecordChunkSize, kFree);
    // Published work needs no room any more.
    EXPECT_EQ(FileStatus::kOk, add(*files[0]));
  }
}

// The ways a store can keep its journal.
struct JournalMode {
  const char* name;
  bool wal = false;
  bool exclusive = false;
  bool no_sync = false;
  base::cstring_view pragma = "";
};
constexpr JournalMode kJournalModes[] = {
    {.name = "wal", .wal = true},
    {.name = "wal-exclusive", .wal = true, .exclusive = true},
    {.name = "truncate"},
    // The cookie store.
    {.name = "truncate-exclusive-nosync", .exclusive = true, .no_sync = true},
    {.name = "delete", .pragma = "PRAGMA journal_mode=DELETE"},
    {.name = "delete-exclusive", .exclusive = true, .pragma = "PRAGMA journal_mode=DELETE"},
    {.name = "persist", .pragma = "PRAGMA journal_mode=PERSIST"},
};

class RecordJournalModeTest : public RecordFullDiskTest,
                              public testing::WithParamInterface<JournalMode> {
 protected:
  // One database, on the VFS that has to outlive it.
  struct Store {
    std::unique_ptr<RecordSqliteVfs> vfs;
    std::unique_ptr<sql::Database> db;
  };
  Store Open(const std::string& name) {
    Store store;
    EXPECT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &store.vfs));
    const auto& mode = GetParam();
    store.db = std::make_unique<sql::Database>(
        store.vfs->Options(sql::DatabaseOptions().set_wal_mode(mode.wal)
            .set_exclusive_locking(mode.exclusive).set_no_sync(mode.no_sync)),
        sql::test::kTestTag);
    EXPECT_TRUE(store.db->Open(base::FilePath("/" + name)));
    if (!mode.pragma.empty()) EXPECT_TRUE(store.db->Execute(mode.pragma));
    // So small that pages reach the database in the middle of a transaction.
    EXPECT_TRUE(store.db->Execute("PRAGMA cache_size=2"));
    return store;
  }
  static bool Run(sql::Database& db, const std::string& sql) {
    return db.Execute(sql);
  }
  static std::vector<std::string> Fours(char fill) {
    return std::vector<std::string>(4, std::string(3500, fill));
  }
  void Fill4(sql::Database& db, char fill) {
    ASSERT_TRUE(db.Execute("CREATE TABLE t(v TEXT)"));
    ASSERT_TRUE(db.Execute("BEGIN"));
    for (const auto& row : Fours(fill)) {
      ASSERT_TRUE(Run(db, "INSERT INTO t VALUES('" + row + "')"));
    }
    ASSERT_TRUE(db.Execute("COMMIT"));
  }
};

INSTANTIATE_TEST_SUITE_P(, RecordJournalModeTest, testing::ValuesIn(kJournalModes),
                         [](const auto& info) {
                           std::string name(info.param.name);
                           std::erase(name, '-');
                           return name;
                         });

// The disk fills up at any point of a transaction and stays full.
TEST_P(RecordJournalModeTest, StaysReadableWhileTheDiskStaysFull) {
  bool finished = false;
  int refused = 0;
  for (int writes = 0; writes < 200 && !finished; ++writes) {
    SCOPED_TRACE(writes);
    const auto name = "db" + std::to_string(writes);
    bool accepted = true;
    int asked = 0;
    const auto full = [&] {
      return DiskSpace{.bytes = ++asked > writes ? kReserve - 1 : uint64_t{1} << 40};
    };
    std::vector<std::string> rows;
    {
      auto store = Open(name);
      ASSERT_NO_FATAL_FAILURE(Fill4(*store.db, 'o'));
      fs_->SetFreeSpaceForTesting(full);
      const std::string update = "UPDATE t SET v='" + std::string(3500, 'n') + "'";
      for (const auto& step : {std::string("BEGIN"), update + " WHERE rowid<3",
                               std::string("SAVEPOINT s"), update, std::string("COMMIT")}) {
        accepted = Run(*store.db, step);
        if (!accepted) {
          EXPECT_EQ(SQLITE_FULL, store.db->GetErrorCode()) << store.db->GetErrorMessage();
          std::ignore = store.db->Execute("ROLLBACK");
          break;
        }
      }
      finished = accepted && asked <= writes;
      EXPECT_TRUE(fs_->unlocked());
      rows = Rows(*store.db);
      // SQLite pads its log after the commit frame. If only that is refused, it
      // may report a full disk for a transaction that is complete.
      EXPECT_TRUE(rows == Fours('n') || (!accepted && rows == Fours('o')));
      refused += !accepted;
    }
    ASSERT_EQ(FileStatus::kOk, fs_->Lock());
    fs_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestKey(), &fs_));
    Resolve();
    Fill();
    {
      auto store = Open(name);
      const auto reopened = Rows(*store.db);
      EXPECT_TRUE(reopened == rows || (!accepted && reopened == Fours('n')));
      EXPECT_EQ("ok", sql::test::IntegrityCheck(*store.db));
      EXPECT_FALSE(store.db->Execute("INSERT INTO t VALUES('refused')"));
      EXPECT_EQ(reopened, Rows(*store.db));
      Clear();
      EXPECT_TRUE(store.db->Execute("INSERT INTO t VALUES('later')"));
      EXPECT_EQ(5u, Rows(*store.db).size());
    }
    EXPECT_TRUE(fs_->unlocked());
  }
  EXPECT_TRUE(finished);
  EXPECT_GT(refused, 5);
}

// Going back to a savepoint can be refused half way. SQLite then undoes the
// whole transaction: the mix never becomes the content of the database, also
// when there is room again.
TEST_P(RecordJournalModeTest, RefusedSavepointUndoesTheWholeTransaction) {
  bool finished = false;
  int refused = 0;
  for (int writes = 0; writes < 100 && !finished; ++writes) {
    for (const std::string& end : {std::string("COMMIT"), std::string("ROLLBACK"),
                                   std::string("RELEASE s")}) {
      SCOPED_TRACE(testing::Message() << writes << " " << end);
      const auto name = "db" + std::to_string(writes) + end.substr(0, 2);
      auto store = Open(name);
      auto& db = *store.db;
      ASSERT_NO_FATAL_FAILURE(Fill4(db, 'o'));
      std::vector<std::string> at_savepoint = Fours('o');
      at_savepoint[0] = at_savepoint[1] = std::string(3500, 'm');
      std::ranges::sort(at_savepoint);
      ASSERT_TRUE(db.Execute("BEGIN"));
      ASSERT_TRUE(Run(db, "UPDATE t SET v='" + std::string(3500, 'm') + "' WHERE rowid<3"));
      ASSERT_TRUE(db.Execute("SAVEPOINT s"));
      ASSERT_TRUE(Run(db, "UPDATE t SET v='" + std::string(3500, 'n') + "'"));
      ASSERT_TRUE(Run(db, "INSERT INTO t VALUES('" + std::string(9000, 'n') + "')"));
      int asked = 0;
      fs_->SetFreeSpaceForTesting([&] {
        return DiskSpace{.bytes = ++asked > writes ? kReserve - 1 : uint64_t{1} << 40};
      });
      const bool undone = db.Execute("ROLLBACK TO s");
      if (!undone) {
        ++refused;
        EXPECT_EQ(SQLITE_FULL, db.GetErrorCode());
        EXPECT_EQ(Fours('o'), Rows(db));
      }
      finished = undone && asked <= writes;
      Clear();
      const bool ended = db.Execute(end);
      if (end == "RELEASE s") std::ignore = db.Execute("COMMIT");
      std::ignore = db.Execute("ROLLBACK");
      const auto rows = Rows(db);
      EXPECT_EQ(undone && end != "ROLLBACK" ? at_savepoint : Fours('o'), rows);
      EXPECT_EQ(undone, ended);
      EXPECT_EQ("ok", sql::test::IntegrityCheck(db));
      EXPECT_TRUE(db.Execute("INSERT INTO t VALUES('later')"));
      EXPECT_EQ(5u, Rows(db).size());
    }
  }
  EXPECT_TRUE(finished);
  // A log is not written back, so nothing asks for room there.
  EXPECT_EQ(GetParam().wal, refused == 0);
}

// The process ends in the middle of a transaction, and the disk is full when
// the database is opened again.
TEST_P(RecordJournalModeTest, UnfinishedTransactionIsUndoneOnAFullDisk) {
  const auto copies = temp_.GetPath().AppendASCII("copies");
  ASSERT_TRUE(base::CreateDirectory(copies));
  int count = 0;
  {
    auto store = Open("db");
    ASSERT_NO_FATAL_FAILURE(Fill4(*store.db, 'o'));
    std::shared_ptr<RecordFile> other;
    ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "other",
                                             RecordOpen::kCreate, &other));
    // What a process that ends right after this publication leaves behind.
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
      if (fence == PublishFence::kRootDirectorySynced) {
        EXPECT_TRUE(base::CopyDirectory(
            path_, copies.AppendASCII(std::to_string(count++)), true));
      }
      return FileStatus::kOk;
    });
    ASSERT_TRUE(store.db->Execute("BEGIN"));
    ASSERT_TRUE(Run(*store.db, "UPDATE t SET v='" + std::string(3500, 'n') + "'"));
    // Another store of the site publishes everything that was accepted.
    ASSERT_EQ(FileStatus::kOk, other->Write(0, base::as_byte_span(std::string_view("x"))));
    ASSERT_EQ(FileStatus::kOk, other->Sync());
    ASSERT_TRUE(store.db->Execute("COMMIT"));
    fs_->SetFaultForTesting({});
  }
  fs_.reset();
  EXPECT_GT(count, 0);
  int undone = 0;
  for (int i = 0; i < count; ++i) {
    SCOPED_TRACE(i);
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(
        copies.AppendASCII(std::to_string(i)), TestKey(), &fs_));
    Resolve();
    Fill();
    {
      auto store = Open("db");
      const auto rows = Rows(*store.db);
      EXPECT_TRUE(rows == Fours('o') || rows == Fours('n'));
      undone += rows == Fours('o');
      EXPECT_EQ("ok", sql::test::IntegrityCheck(*store.db));
    }
    EXPECT_TRUE(fs_->unlocked());
    ASSERT_EQ(FileStatus::kOk, fs_->Lock());
    fs_.reset();
  }
  EXPECT_GT(undone, 0);
}

// Undoing a transaction takes room of its own, so nobody else may have it.
TEST_P(RecordJournalModeTest, TheRoomToUndoIsHeldUntilTheTransactionEnds) {
  auto store = Open("db");
  ASSERT_TRUE(store.db->Execute("CREATE TABLE t(v BLOB)"));
  ASSERT_TRUE(store.db->Execute("BEGIN"));
  for (int i = 0; i < 60; ++i) {
    ASSERT_TRUE(store.db->Execute("INSERT INTO t VALUES(zeroblob(3500))"));
  }
  ASSERT_TRUE(store.db->Execute("COMMIT"));
  std::shared_ptr<RecordFile> other;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "other",
                                           RecordOpen::kCreate, &other));
  const auto write = [&] {
    Clear();
    // Published, so that nothing else waits.
    EXPECT_EQ(FileStatus::kOk, fs_->Sync());
    fs_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = kReserve + (1 << 20)}; });
    const auto status = other->Write(0, base::as_byte_span(std::string_view("x")));
    Clear();
    return status;
  };
  EXPECT_EQ(FileStatus::kOk, write());
  ASSERT_TRUE(store.db->Execute("BEGIN"));
  ASSERT_TRUE(store.db->Execute("UPDATE t SET v=randomblob(3500)"));
  // A log is only ever added to; there is nothing to put back.
  EXPECT_EQ(GetParam().wal ? FileStatus::kOk : FileStatus::kNoSpace, write());
  ASSERT_TRUE(store.db->Execute("COMMIT"));
  EXPECT_EQ(FileStatus::kOk, write());
}

// A log that cannot move into its database is still read from.
TEST_F(RecordFullDiskTest, RefusedCheckpointKeepsTheLog) {
  for (bool reopen : {false, true}) {
    std::unique_ptr<RecordSqliteVfs> vfs;
    ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
    sql::Database db(vfs->Options(sql::DatabaseOptions().set_wal_mode(true)),
                     sql::test::kTestTag);
    if (reopen) Fill();
    ASSERT_TRUE(db.Open(base::FilePath("/db")));
    if (!reopen) {
      ASSERT_TRUE(db.Execute("CREATE TABLE t(v TEXT)"));
      ASSERT_TRUE(db.Execute("INSERT INTO t VALUES('one')"));
      Fill();
    }
    EXPECT_FALSE(db.CheckpointDatabase(true));
    EXPECT_EQ(std::vector<std::string>{"one"}, Rows(db));
    db.Close();
    vfs.reset();
    if (!reopen) Reopen();
  }
  EXPECT_TRUE(fs_->unlocked());
}

// SQLite creates an empty log to read a database that was closed cleanly. That
// is the one thing reading needs room for.
TEST_F(RecordFullDiskTest, ReadingAClosedWalDatabaseNeedsHalfTheReserve) {
  for (uint64_t free : {uint64_t{1} << 40, kReserve / 2, kReserve - 1}) {
    SCOPED_TRACE(free);
    fs_->SetFreeSpaceForTesting([free] { return DiskSpace{.bytes = free}; });
    std::unique_ptr<RecordSqliteVfs> vfs;
    ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
    sqlite3* db = nullptr;
    ASSERT_EQ(SQLITE_OK, sqlite3_open_v2("/db", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                                         vfs->name()));
    if (free > kReserve) {
      EXPECT_EQ(SQLITE_OK, sqlite3_exec(db, "PRAGMA journal_mode=WAL; CREATE TABLE t(v)",
                                        nullptr, nullptr, nullptr));
    }
    EXPECT_EQ(free == kReserve / 2 ? SQLITE_FULL : SQLITE_OK,
              sqlite3_exec(db, "SELECT * FROM t", nullptr, nullptr, nullptr));
    EXPECT_EQ(SQLITE_OK, sqlite3_close(db));
    EXPECT_TRUE(fs_->unlocked());
  }
}

// Without a journal in the record nothing could undo a transaction that the
// disk or the end of the process cuts short.
TEST_F(RecordFullDiskTest, SqliteCannotGiveUpItsJournal) {
  std::unique_ptr<RecordSqliteVfs> vfs;
  ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(fs_, cap_, kPurpose, &vfs));
  sqlite3* db = nullptr;
  ASSERT_EQ(SQLITE_OK, sqlite3_open_v2("/db", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                                       vfs->name()));
  for (const char* sql : {"PRAGMA journal_mode=MEMORY", "PRAGMA journal_mode=off",
                          "PRAGMA main.Journal_Mode('Memory')", "PRAGMA journal_mode=MEM",
                          "PRAGMA journal_mode=m", "PRAGMA journal_mode=OF"}) {
    EXPECT_NE(SQLITE_OK, sqlite3_exec(db, sql, nullptr, nullptr, nullptr)) << sql;
  }
  for (const char* sql : {"PRAGMA journal_mode", "PRAGMA journal_mode=PERSIST",
                          "PRAGMA journal_mode=trunc", "PRAGMA journal_mode=''",
                          "PRAGMA journal_mode=offline", "PRAGMA journal_mode=WAL",
                          "CREATE TABLE t(v)"}) {
    EXPECT_EQ(SQLITE_OK, sqlite3_exec(db, sql, nullptr, nullptr, nullptr)) << sql;
  }
  EXPECT_EQ(SQLITE_OK, sqlite3_close(db));
}

}  // namespace
}  // namespace alloy::site_records
