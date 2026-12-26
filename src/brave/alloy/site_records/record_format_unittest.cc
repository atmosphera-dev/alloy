// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <map>
#include <string>

#include "base/base_paths.h"
#include "base/containers/span_reader.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/path_service.h"
#include "brave/alloy/site_records/record_format_v1_test_util.h"

namespace alloy::site_records {
namespace {

class RecordFormatTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
  }

  // The stored profile is one file: a sequence of 32-bit big-endian name
  // length, name, 32-bit content length, content. Unpacked with the private
  // modes the engine requires, which a source checkout does not keep.
  void Unpack() {
    base::FilePath source;
    ASSERT_TRUE(base::PathService::Get(base::DIR_SRC_TEST_DATA_ROOT, &source));
    const auto packed = base::ReadFileToBytes(source.AppendASCII(
        "brave/alloy/site_records/testdata/record_profile_v1.bin"));
    ASSERT_TRUE(packed);
    ASSERT_TRUE(CreatePrivateDirectory(path_));
    base::SpanReader<const uint8_t> reader(*packed);
    while (reader.remaining()) {
      uint32_t size;
      ASSERT_TRUE(reader.ReadU32BigEndian(size));
      const auto name = reader.Read(size);
      ASSERT_TRUE(name && reader.ReadU32BigEndian(size));
      const auto bytes = reader.Read(size);
      ASSERT_TRUE(bytes);
      const auto path = path_.AppendASCII(std::string(name->begin(), name->end()));
      ASSERT_TRUE(CreatePrivateDirectory(path.DirName()));
      ASSERT_TRUE(base::WriteFile(path, *bytes));
    }
  }

  static bool CreatePrivateDirectory(const base::FilePath& path) {
    return base::CreateDirectory(path) && base::SetPosixFilePermissions(path, 0700);
  }

  std::map<base::FilePath, std::vector<uint8_t>> Files() {
    std::map<base::FilePath, std::vector<uint8_t>> files;
    base::FileEnumerator scan(path_, true, base::FileEnumerator::FILES);
    for (auto path = scan.Next(); !path.empty(); path = scan.Next()) {
      files.emplace(path, *base::ReadFileToBytes(path));
    }
    return files;
  }

  std::shared_ptr<RecordFileSystem> Open() {
    std::shared_ptr<RecordFileSystem> files;
    EXPECT_EQ(FileStatus::kOk,
              RecordFileSystem::Open(path_, format_v1::ProfileKey(), &files));
    return files;
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
};

TEST_F(RecordFormatTest, StoredProfileOpensUnchanged) {
  ASSERT_NO_FATAL_FAILURE(Unpack());
  auto before = Files();
  auto files = Open();
  ASSERT_TRUE(files);
  format_v1::ExpectProfileV1(files);
  ASSERT_EQ(FileStatus::kOk, files->Lock());
  auto after = Files();
  // Every lock publishes a fresh root; no other object may change for a read.
  const auto root = path_.AppendASCII("root");
  ASSERT_TRUE(before.erase(root) && after.erase(root));
  EXPECT_EQ(before, after);
}

TEST_F(RecordFormatTest, StoredProfileCanBeChanged) {
  ASSERT_NO_FATAL_FAILURE(Unpack());
  auto files = Open();
  ASSERT_TRUE(files);
  RecordInfo alpha;
  format_v1::Resolve(*files, "https://alpha.example/", false, &alpha);
  constexpr auto kPurpose = StorePurpose::kIndexedDb;
  const auto cap = files->Capability(alpha.id, kPurpose);
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, files->OpenFile(cap, kPurpose, "db/large",
                                             RecordOpen::kOpen, &file));
  const std::string changed(5000, 'n');
  ASSERT_EQ(FileStatus::kOk, file->Write(3000, base::as_byte_span(changed)));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  ASSERT_EQ(FileStatus::kOk, files->Lock());
  files = Open();
  ASSERT_TRUE(files);
  auto expected = format_v1::LargeContents();
  expected.replace(3000, changed.size(), changed);
  format_v1::ExpectFile(*files, files->Capability(alpha.id, kPurpose), kPurpose,
                        "db/large", expected);
}

TEST_F(RecordFormatTest, NewProfilesUseTheSameLayout) {
  ASSERT_NO_FATAL_FAILURE(Unpack());
  auto stored = Files();
  ASSERT_TRUE(base::DeletePathRecursively(path_));
  format_v1::WriteProfileV1(path_);
  if (HasFatalFailure()) {
    return;
  }
  auto written = Files();
  // Names and content are random; what a version 1 reader relies on is not.
  EXPECT_EQ(stored.size(), written.size());
  const auto root = path_.AppendASCII("root");
  EXPECT_EQ(stored[root].size(), written[root].size());
  EXPECT_TRUE(std::ranges::equal(base::span(stored[root]).first<8>(),
                                 base::span(written[root]).first<8>()));
  written.erase(root);
  for (const auto& [path, bytes] : written) {
    EXPECT_EQ(64u, path.BaseName().value().size());
    EXPECT_EQ(kRecordChunkSize + 16, bytes.size());
  }
  auto files = Open();
  ASSERT_TRUE(files);
  format_v1::ExpectProfileV1(files);
}

}  // namespace
}  // namespace alloy::site_records
