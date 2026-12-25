// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_SITE_RECORDS_RECORD_FORMAT_V1_TEST_UTIL_H_
#define BRAVE_ALLOY_SITE_RECORDS_RECORD_FORMAT_V1_TEST_UTIL_H_

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/record_sqlite_vfs.h"
#include "sql/database.h"
#include "sql/statement.h"
#include "sql/test/test_helpers.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

// One known profile of format v1. testdata/record_profile_v1.bin was written
// with WriteProfileV1() by the release that sealed one file per object. Every
// later version has to read it, and that release has to read what WriteProfileV1()
// writes today.
namespace alloy::site_records::format_v1 {

constexpr int64_t kVisit = 1234567890;
constexpr std::string_view kBootstrap = "public-bootstrap-v1";
constexpr std::string_view kMetadata = "metadata-v1";
constexpr std::string_view kPreferences = "{\"value\":\"preferences-v1\"}";
constexpr std::string_view kSmall = "small-file-v1";
constexpr size_t kSparseLength = 1 << 20;
constexpr size_t kSparseOffset = 700000;

inline SecretKey ProfileKey() {
  ObjectId bytes;
  bytes.fill(0x5b);
  return SecretKey(bytes);
}

inline std::string LargeContents() {
  std::string text;
  while (text.size() < 9000) {
    text += "large-file-v1 " + std::to_string(text.size()) + ";";
  }
  return text;
}

inline void Resolve(RecordFileSystem& files, std::string_view principal,
                    bool create, RecordInfo* out) {
  const GURL url(principal);
  ASSERT_EQ(FileStatus::kOk, files.ResolveRecord(url, url::Origin::Create(url),
                                                 create, out));
}

inline void WriteFile(RecordFileSystem& files, const RecordCapability& cap,
                      StorePurpose purpose, std::string_view name,
                      std::string_view bytes, uint64_t offset = 0,
                      uint64_t length = 0) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk,
            files.OpenFile(cap, purpose, name, RecordOpen::kCreate, &file));
  if (length) {
    ASSERT_EQ(FileStatus::kOk, file->SetLength(length));
  }
  ASSERT_EQ(FileStatus::kOk, file->Write(offset, base::as_byte_span(bytes)));
  ASSERT_EQ(FileStatus::kOk, file->Close());
}

inline void ExpectFile(RecordFileSystem& files, const RecordCapability& cap,
                       StorePurpose purpose, std::string_view name,
                       std::string_view expected) {
  SCOPED_TRACE(name);
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk,
            files.OpenFile(cap, purpose, name, RecordOpen::kOpen, &file));
  std::vector<uint8_t> bytes(expected.size() + 1);
  size_t read = 0;
  ASSERT_EQ(FileStatus::kOk, file->Read(0, bytes, &read));
  EXPECT_EQ(expected, std::string(bytes.begin(), bytes.begin() + read));
  ASSERT_EQ(FileStatus::kOk, file->Close());
}

inline void WriteProfileV1(const base::FilePath& path) {
  std::shared_ptr<RecordFileSystem> files;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path, ProfileKey(),
      {kBootstrap.begin(), kBootstrap.end()}, &files));
  RecordInfo alpha, beta, gone;
  Resolve(*files, "https://www.alpha.example/", true, &alpha);
  Resolve(*files, "https://beta.example/", true, &beta);
  Resolve(*files, "https://gone.example/", true, &gone);
  ASSERT_EQ(FileStatus::kOk,
            files->SetRecordMetadata(alpha.id, base::as_byte_span(kMetadata)));
  ASSERT_EQ(FileStatus::kOk, files->RecordVisit(alpha.id, kVisit));

  constexpr auto kData = StorePurpose::kIndexedDb;
  const auto data = files->Capability(alpha.id, kData);
  ASSERT_EQ(FileStatus::kOk,
            files->CreateDirectory(data, kData, "db/empty", true));
  WriteFile(*files, data, kData, "db/large", LargeContents());
  WriteFile(*files, data, kData, "db/draft", kSmall);
  ASSERT_EQ(FileStatus::kOk, files->Rename(data, kData, "db/draft", "db/small"));
  WriteFile(*files, data, kData, "db/sparse", kSmall, kSparseOffset, kSparseLength);
  WriteFile(*files, data, kData, "removed", kSmall);
  ASSERT_EQ(FileStatus::kOk, files->Remove(data, kData, "removed"));

  constexpr auto kSql = StorePurpose::kCookies;
  {
    std::unique_ptr<RecordSqliteVfs> vfs;
    ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(
        files, files->Capability(beta.id, kSql), kSql, &vfs));
    sql::Database db(vfs->Options(sql::DatabaseOptions()), sql::test::kTestTag);
    ASSERT_TRUE(db.Open(base::FilePath("/database")));
    ASSERT_TRUE(db.Execute("CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)"));
    ASSERT_TRUE(db.Execute("INSERT INTO t(v) VALUES('row-v1'),('second-row-v1')"));
    db.Close();
  }
  const SettingsReplacement settings[] = {
      {files->Capability(beta.id, StorePurpose::kSiteSettings),
       StorePurpose::kSiteSettings, "preferences", base::as_byte_span(kPreferences)},
      {files->ProfileCapability(StorePurpose::kProfileSettings),
       StorePurpose::kProfileSettings, "preferences", base::as_byte_span(kPreferences)}};
  ASSERT_EQ(FileStatus::kOk, files->ReplaceSettings(settings));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files->DeleteRecord(gone.id, {}, &deletion));
  ASSERT_EQ(RecordDeletion::kDeleted, deletion);
  ASSERT_EQ(FileStatus::kOk, files->Lock());
}

inline void ExpectProfileV1(const std::shared_ptr<RecordFileSystem>& files) {
  EXPECT_EQ(std::vector<uint8_t>(kBootstrap.begin(), kBootstrap.end()),
            files->bootstrap());
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files->ListRecords(&records));
  EXPECT_EQ(2u, records.size());
  RecordInfo alpha, beta;
  Resolve(*files, "http://alpha.example/", false, &alpha);
  Resolve(*files, "https://beta.example/", false, &beta);
  EXPECT_EQ("alpha.example", alpha.domain);
  EXPECT_EQ(kVisit, alpha.last_visit_us);
  EXPECT_EQ(kMetadata, std::string(alpha.metadata.begin(), alpha.metadata.end()));

  constexpr auto kData = StorePurpose::kIndexedDb;
  const auto data = files->Capability(alpha.id, kData);
  std::vector<RecordDirectoryEntry> entries;
  ASSERT_EQ(FileStatus::kOk, files->List(data, kData, "db", &entries));
  EXPECT_EQ(4u, entries.size());
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, files->Stat(data, kData, "db/empty", &info));
  EXPECT_TRUE(info.directory);
  EXPECT_EQ(FileStatus::kNotFound, files->Stat(data, kData, "removed", &info));
  ExpectFile(*files, data, kData, "db/large", LargeContents());
  ExpectFile(*files, data, kData, "db/small", kSmall);
  std::string sparse(kSparseLength, '\0');
  sparse.replace(kSparseOffset, kSmall.size(), kSmall);
  ExpectFile(*files, data, kData, "db/sparse", sparse);

  constexpr auto kSql = StorePurpose::kCookies;
  std::unique_ptr<RecordSqliteVfs> vfs;
  ASSERT_EQ(FileStatus::kOk, RecordSqliteVfs::Create(
      files, files->Capability(beta.id, kSql), kSql, &vfs));
  {
    sql::Database db(vfs->Options(sql::DatabaseOptions()), sql::test::kTestTag);
    ASSERT_TRUE(db.Open(base::FilePath("/database")));
    sql::Statement rows(db.GetUniqueStatement("SELECT v FROM t ORDER BY id"));
    ASSERT_TRUE(rows.Step());
    EXPECT_EQ("row-v1", rows.ColumnString(0));
    ASSERT_TRUE(rows.Step());
    EXPECT_EQ("second-row-v1", rows.ColumnString(0));
    EXPECT_FALSE(rows.Step());
  }
  ExpectFile(*files, files->Capability(beta.id, StorePurpose::kSiteSettings),
             StorePurpose::kSiteSettings, "preferences", kPreferences);
  ExpectFile(*files, files->ProfileCapability(StorePurpose::kProfileSettings),
             StorePurpose::kProfileSettings, "preferences", kPreferences);
}

}  // namespace alloy::site_records::format_v1

#endif  // BRAVE_ALLOY_SITE_RECORDS_RECORD_FORMAT_V1_TEST_UTIL_H_
