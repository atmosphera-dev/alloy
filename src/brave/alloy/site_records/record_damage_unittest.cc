// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <algorithm>
#include <cerrno>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

// Damage in the files of one site costs that site. Nobody else notices, nothing of
// it is written or removed, and the file that is put back brings the site back.
namespace alloy::site_records {
namespace {

constexpr auto kPurpose = StorePurpose::kIndexedDb;
constexpr char kA[] = "a.example";
constexpr char kB[] = "b.example";
using Files = std::map<base::FilePath, std::vector<uint8_t>>;

SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x51);
  return SecretKey(bytes);
}

enum class Way { kChanged, kCut, kRemoved };

class RecordDamageTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path_, TestKey(), {}, &fs_));
    Watch();
    for (const char* site : {kA, kB}) {
      Save(site, "data", Old(site));
      Save(site, "more", "more");
    }
  }

  static std::string Old(std::string_view site) {
    return std::string(3 * kRecordChunkSize, site.front());
  }

  void Watch() {
    told_.clear();
    failures_.clear();
    fs_->SetDamageObserver([this](const std::string& domain) { told_.push_back(domain); });
    fs_->SetFailureObserver([this](FileStatus status) { failures_.push_back(status); });
  }
  void Lock() {
    EXPECT_EQ(FileStatus::kOk, fs_->Lock());
    fs_.reset();
  }
  FileStatus Unlock() {
    const auto status = RecordFileSystem::Open(path_, TestKey(), &fs_);
    if (status == FileStatus::kOk) Watch();
    return status;
  }

  RecordInfo Info(const std::string& site, bool create = false) {
    const GURL url("https://" + site + "/");
    RecordInfo info;
    EXPECT_EQ(FileStatus::kOk, fs_->ResolveRecord(url, url::Origin::Create(url), create, &info)) << site;
    return info;
  }
  RecordCapability Cap(const std::string& site) { return fs_->Capability(Info(site, true).id, kPurpose); }

  std::shared_ptr<RecordFile> Open(const std::string& site, std::string_view name) {
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk, fs_->OpenFile(Cap(site), kPurpose, name, RecordOpen::kOpenOrCreate, &file));
    return file;
  }
  void Save(const std::string& site, std::string_view name, std::string_view text) {
    const auto file = Open(site, name);
    ASSERT_TRUE(file);
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(text)));
    ASSERT_EQ(FileStatus::kOk, file->Sync());
  }
  FileStatus Load(const std::string& site, std::string_view name, std::string* text) {
    std::shared_ptr<RecordFile> file;
    auto status = fs_->OpenFile(Cap(site), kPurpose, name, RecordOpen::kOpen, &file);
    if (status != FileStatus::kOk) return status;
    RecordFileInfo info;
    status = file->GetInfo(&info);
    std::vector<uint8_t> bytes(info.length);
    size_t read = 0;
    if (status == FileStatus::kOk) status = file->Read(0, bytes, &read);
    text->assign(bytes.begin(), bytes.begin() + read);
    return status;
  }
  void ExpectWhole(const std::string& site) {
    std::string text;
    EXPECT_EQ(FileStatus::kOk, Load(site, "data", &text));
    EXPECT_EQ(Old(site), text);
    EXPECT_EQ(FileStatus::kOk, Load(site, "more", &text));
    EXPECT_EQ("more", text);
    EXPECT_FALSE(Info(site).damaged);
  }
  // The site is listed as damaged, and every call for it says so.
  void ExpectLost(const std::string& site) {
    const auto info = Info(site);
    EXPECT_TRUE(info.damaged);
    EXPECT_EQ(site, info.domain);
    const auto cap = fs_->Capability(info.id, kPurpose);
    std::shared_ptr<RecordFile> file;
    RecordFileInfo stat;
    std::vector<RecordDirectoryEntry> entries;
    uint64_t bytes = 1;
    for (const auto mode : {RecordOpen::kOpen, RecordOpen::kOpenOrCreate, RecordOpen::kCreateOrTruncate})
      EXPECT_EQ(FileStatus::kIntegrity, fs_->OpenFile(cap, kPurpose, "data", mode, &file));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->Stat(cap, kPurpose, "data", &stat));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->Stat(cap, kPurpose, "", &stat));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->List(cap, kPurpose, "", &entries));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->Remove(cap, kPurpose, "data"));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->Rename(cap, kPurpose, "data", "other"));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->CreateDirectory(cap, kPurpose, "new"));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->CheckAccess(cap, kPurpose, StorageAccess::kReadRecordFiles));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->RecordVisit(info.id, 1));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->SetRecordMetadata(info.id, {}));
    EXPECT_EQ(FileStatus::kIntegrity, fs_->RecordSize(info.id, &bytes));
    EXPECT_FALSE(cap.active());
    EXPECT_TRUE(fs_->unlocked());
    EXPECT_EQ(FileStatus::kOk, fs_->failure());
    EXPECT_TRUE(failures_.empty());
    EXPECT_EQ(std::vector<std::string>{site}, told_);
  }

  base::FilePath DirectoryOf(const std::string& site) {
    return path_.AppendASCII(ObjectName(Info(site).directory));
  }
  static Files Content(const base::FilePath& directory) {
    Files files;
    base::FileEnumerator scan(directory, true, base::FileEnumerator::FILES);
    for (auto path = scan.Next(); !path.empty(); path = scan.Next())
      files.emplace(path, *base::ReadFileToBytes(path));
    return files;
  }
  static void Damage(const base::FilePath& path, Way way) {
    auto bytes = *base::ReadFileToBytes(path);
    if (way == Way::kRemoved) {
      ASSERT_TRUE(base::DeleteFile(path));
      return;
    }
    if (way == Way::kCut) bytes.resize(bytes.size() / 2);
    else bytes[bytes.size() / 2] ^= 1;
    ASSERT_TRUE(base::WriteFile(path, bytes));
  }
  static void DamageAll(const base::FilePath& directory) {
    for (const auto& [path, bytes] : Content(directory)) Damage(path, Way::kChanged);
  }
  static void PutBack(const Files& files) {
    for (const auto& [path, bytes] : files) ASSERT_TRUE(base::WriteFile(path, bytes));
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> fs_;
  std::vector<std::string> told_;
  std::vector<FileStatus> failures_;
};

TEST_F(RecordDamageTest, DamageFoundWhileOpenCostsOneSite) {
  for (const auto way : {Way::kChanged, Way::kCut, Way::kRemoved}) {
    const auto directory = DirectoryOf(kA);
    const auto whole = Content(directory);
    const auto open_file = Open(kA, "data");
    for (const auto& [path, bytes] : whole) Damage(path, way);
    const auto broken = Content(directory);
    std::string text;
    EXPECT_EQ(FileStatus::kIntegrity, Load(kA, "data", &text));
    ExpectLost(kA);
    // Also a handle from before.
    std::vector<uint8_t> output(10, 7);
    size_t read = 9;
    EXPECT_EQ(FileStatus::kIntegrity, open_file->Read(0, output, &read));
    EXPECT_EQ(0u, read);
    EXPECT_EQ(FileStatus::kIntegrity, open_file->Write(0, output));
    EXPECT_EQ(FileStatus::kIntegrity, open_file->Sync());
    EXPECT_TRUE(open_file->KeysClearedForTesting());
    EXPECT_EQ(FileStatus::kIntegrity, open_file->Close());
    ExpectWhole(kB);
    Save(kB, "later", "later");
    EXPECT_EQ(FileStatus::kOk, fs_->Sync());
    EXPECT_EQ(broken, Content(directory));
    Lock();
    EXPECT_EQ(broken, Content(directory));
    PutBack(whole);
    ASSERT_EQ(FileStatus::kOk, Unlock());
    ExpectWhole(kA);
    ExpectWhole(kB);
    EXPECT_EQ(FileStatus::kOk, Load(kB, "later", &text));
    EXPECT_TRUE(told_.empty());
  }
}

// A publication holds the changes of all sites. What cannot be written of one site
// does not hold up the others, and what the catalogue says about it stays the same.
TEST_F(RecordDamageTest, APublicationGoesOnWithoutTheDamagedSite) {
  const auto directory = DirectoryOf(kA);
  const auto a = Open(kA, "data"), b = Open(kB, "data");
  ASSERT_EQ(FileStatus::kOk, a->Write(0, base::as_byte_span(std::string_view("new"))));
  ASSERT_EQ(FileStatus::kOk, b->Write(0, base::as_byte_span(std::string_view("new"))));
  const auto whole = Content(directory);
  DamageAll(directory);
  const auto broken = Content(directory);
  EXPECT_EQ(FileStatus::kOk, b->Sync());
  ExpectLost(kA);
  EXPECT_EQ(FileStatus::kIntegrity, a->Sync());
  EXPECT_EQ(broken, Content(directory));
  Lock();
  PutBack(whole);
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  std::string text;
  EXPECT_EQ(FileStatus::kOk, Load(kB, "data", &text));
  EXPECT_EQ("new", text.substr(0, 3));
}

// Whoever asks for the publication hears that his own change is not in it.
TEST_F(RecordDamageTest, ASaveOfTheDamagedSiteIsNoSuccess) {
  const auto a = Open(kA, "data"), b = Open(kB, "data");
  ASSERT_EQ(FileStatus::kOk, a->Write(0, base::as_byte_span(std::string_view("new"))));
  ASSERT_EQ(FileStatus::kOk, b->Write(0, base::as_byte_span(std::string_view("new"))));
  const auto directory = DirectoryOf(kA);
  const auto whole = Content(directory);
  DamageAll(directory);
  EXPECT_EQ(FileStatus::kIntegrity, a->Sync());
  ExpectLost(kA);
  Lock();
  PutBack(whole);
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  std::string text;
  EXPECT_EQ(FileStatus::kOk, Load(kB, "data", &text));
  EXPECT_EQ("new", text.substr(0, 3));
}

TEST_F(RecordDamageTest, ABadSectorCostsItsSiteAndAShortageNone) {
  const auto directory = DirectoryOf(kA);
  int short_of = 3;
  fs_->SetReadFaultForTesting([&](const base::FilePath& path) {
    return path.DirName() == directory && short_of-- > 0 ? EMFILE : 0;
  });
  ExpectWhole(kA);
  EXPECT_LE(short_of, 0);
  fs_->SetReadFaultForTesting([&](const base::FilePath& path) {
    return path.DirName() == directory ? EIO : 0;
  });
  std::string text;
  EXPECT_EQ(FileStatus::kIntegrity, Load(kA, "data", &text));
  ExpectLost(kA);
  ExpectWhole(kB);
  fs_->SetReadFaultForTesting({});
}

TEST_F(RecordDamageTest, DamageOfTheProfilesOwnRecordClosesEverything) {
  const auto cap = fs_->ProfileCapability(StorePurpose::kProfileSettings);
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap, StorePurpose::kProfileSettings, "own",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("own"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  const auto a = DirectoryOf(kA), b = DirectoryOf(kB);
  fs_->SetReadFaultForTesting([&](const base::FilePath& path) {
    return path.DirName() == a || path.DirName() == b ? 0 : EIO;
  });
  std::vector<uint8_t> bytes(3);
  size_t read = 0;
  EXPECT_EQ(FileStatus::kIntegrity, file->Read(0, bytes, &read));
  EXPECT_EQ(std::vector<FileStatus>{FileStatus::kIntegrity}, failures_);
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
  EXPECT_TRUE(told_.empty());
}

// Nothing old, and nothing of another site, is ever taken for the current object.
TEST_F(RecordDamageTest, SwappedAndOldObjectsAreDamage) {
  const auto a = DirectoryOf(kA), b = DirectoryOf(kB);
  const auto first = Content(a);
  Save(kA, "data", std::string(3 * kRecordChunkSize, 'n'));
  const auto now = Content(a);
  const auto other = Content(b);
  for (const Files& source : {first, other}) {
    auto next = source.begin();
    for (const auto& [path, bytes] : now) {
      if (next == source.end()) next = source.begin();
      const auto replacement = next++;
      if (replacement->second == bytes) continue;
      ASSERT_TRUE(base::WriteFile(path, replacement->second));
    }
    std::string text;
    EXPECT_EQ(FileStatus::kIntegrity, Load(kA, "data", &text));
    ExpectLost(kA);
    ExpectWhole(kB);
    Lock();
    PutBack(now);
    ASSERT_EQ(FileStatus::kOk, Unlock());
    EXPECT_EQ(FileStatus::kOk, Load(kA, "data", &text));
    EXPECT_EQ(std::string(3 * kRecordChunkSize, 'n'), text);
  }
}

TEST_F(RecordDamageTest, ADamagedSiteCanBeDeletedAndStartsAgain) {
  const auto directory = DirectoryOf(kA);
  const auto old = Info(kA);
  DamageAll(directory);
  std::string text;
  EXPECT_EQ(FileStatus::kIntegrity, Load(kA, "data", &text));
  ExpectLost(kA);
  RecordDeletion deletion = RecordDeletion::kDeletedFilesPending;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(old.id, {}, &deletion));
  EXPECT_EQ(RecordDeletion::kDeleted, deletion);
  EXPECT_FALSE(base::PathExists(directory));
  Save(kA, "data", "again");
  EXPECT_NE(old.id, Info(kA).id);
  // A store of the old record that is late does no harm to the new one.
  fs_->ReportDamage(old.id);
  EXPECT_EQ(FileStatus::kOk, Load(kA, "data", &text));
  EXPECT_EQ("again", text);
  EXPECT_FALSE(Info(kA).damaged);
  ExpectWhole(kB);
}

TEST_F(RecordDamageTest, DeletingAnotherSiteWorksBesideADamagedOne) {
  const auto directory = DirectoryOf(kA);
  const auto whole = Content(directory);
  DamageAll(directory);
  const auto broken = Content(directory);
  std::string text;
  EXPECT_EQ(FileStatus::kIntegrity, Load(kA, "data", &text));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(Info(kB).id, {}, &deletion));
  EXPECT_EQ(broken, Content(directory));
  EXPECT_TRUE(fs_->unlocked());
  Lock();
  PutBack(whole);
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
  EXPECT_EQ(1u, records.size());
}

// Every object of the site, in every way. Unlocking works, the site is damaged from
// the start or once its files are read, the other one is whole, nothing of the
// damaged one is touched, and with the file put back it is whole again.
TEST_F(RecordDamageTest, NoObjectOfASiteKeepsTheProfileFromOpening) {
  const auto directory = DirectoryOf(kA);
  Lock();
  const auto whole = Content(directory);
  size_t at_unlock = 0, at_read = 0;
  for (const auto& [path, bytes] : whole) {
    for (const auto way : {Way::kChanged, Way::kCut, Way::kRemoved}) {
      Damage(path, way);
      const auto broken = Content(directory);
      ASSERT_EQ(FileStatus::kOk, Unlock()) << path;
      const bool known = Info(kA).damaged;
      ++(known ? at_unlock : at_read);
      if (!known) {
        // Two files, so that one of them can still be read.
        std::string data, more;
        const auto first = Load(kA, "data", &data), second = Load(kA, "more", &more);
        EXPECT_TRUE(first == FileStatus::kIntegrity || second == FileStatus::kIntegrity) << path;
        if (first == FileStatus::kOk) {
          EXPECT_EQ(Old(kA), data);
        }
      }
      ExpectLost(kA);
      ExpectWhole(kB);
      Save(kB, "more", "more");
      EXPECT_EQ(broken, Content(directory)) << path;
      Lock();
      EXPECT_EQ(broken, Content(directory)) << path;
      ASSERT_TRUE(base::WriteFile(path, bytes));
    }
  }
  EXPECT_GT(at_unlock, 0u);
  EXPECT_GT(at_read, at_unlock);
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
}

TEST_F(RecordDamageTest, AMissingDirectoryIsDamageAndNotAnEmptySite) {
  const auto directory = DirectoryOf(kA), other = DirectoryOf(kB);
  const auto old = Info(kA);
  Lock();
  const auto beside = temp_.GetPath().AppendASCII("beside");
  ASSERT_TRUE(base::Move(directory, beside));
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectLost(kA);
  EXPECT_FALSE(base::PathExists(directory));
  EXPECT_TRUE(base::PathExists(other));
  ExpectWhole(kB);
  Save(kB, "later", "later");
  Lock();
  ASSERT_TRUE(base::Move(beside, directory));
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  Lock();
  ASSERT_TRUE(base::DeletePathRecursively(directory));
  ASSERT_EQ(FileStatus::kOk, Unlock());
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kOk, fs_->DeleteRecord(old.id, {}, &deletion));
  Save(kA, "data", Old(kA));
  Save(kA, "more", "more");
  ExpectWhole(kA);
}

// Something else in the place of its directory concerns that site only. Nothing is done to
// what is there before the user deletes the site, and then it is gone for good: a link is
// not followed, and the next unlock finds nothing that belongs to nobody.
TEST_F(RecordDamageTest, SomethingElseInThePlaceOfADirectoryIsDamageOfItsSite) {
  const auto directory = DirectoryOf(kA), beside = temp_.GetPath().AppendASCII("beside");
  const auto target = temp_.GetPath().AppendASCII("target");
  ASSERT_TRUE(base::CreateDirectory(target));
  ASSERT_TRUE(base::WriteFile(target.AppendASCII("kept"), "kept"));
  enum Kind { kFile, kLink, kLinkToItself, kOthersMayRead, kNobodyMayRead };
  for (const auto kind : {kFile, kLink, kLinkToItself, kOthersMayRead, kNobodyMayRead}) {
    SCOPED_TRACE(kind);
    const auto put = [&] {
      if (kind >= kOthersMayRead) {
        ASSERT_TRUE(base::SetPosixFilePermissions(directory, kind == kOthersMayRead ? 0755 : 0));
        return;
      }
      ASSERT_TRUE(base::Move(directory, beside));
      if (kind == kFile) ASSERT_TRUE(base::WriteFile(directory, "a file"));
      else ASSERT_TRUE(base::CreateSymbolicLink(kind == kLink ? target : beside, directory));
    };
    const auto put_back = [&] {
      if (kind >= kOthersMayRead) {
        ASSERT_TRUE(base::SetPosixFilePermissions(directory, 0700));
        return;
      }
      ASSERT_TRUE(base::DeleteFile(directory));
      ASSERT_TRUE(base::Move(beside, directory));
    };
    Lock();
    put();
    for (int i = 0; i < 2; ++i) {
      ASSERT_EQ(FileStatus::kOk, Unlock());
      ExpectLost(kA);
      ExpectWhole(kB);
      Lock();
    }
    put_back();
    ASSERT_EQ(FileStatus::kOk, Unlock());
    ExpectWhole(kA);
    // Deleted while it is like that, once with a new record at once and once without.
    for (const bool at_once : {true, false}) {
      Lock();
      put();
      ASSERT_EQ(FileStatus::kOk, Unlock());
      ExpectLost(kA);
      RecordDeletion deletion;
      EXPECT_EQ(FileStatus::kOk, fs_->DeleteRecord(Info(kA).id, {}, &deletion));
      EXPECT_EQ(RecordDeletion::kDeleted, deletion);
      EXPECT_FALSE(base::PathExists(directory));
      EXPECT_FALSE(base::IsLink(directory));
      if (!at_once) {
        Lock();
        ASSERT_EQ(FileStatus::kOk, Unlock());
      }
      Save(kA, "data", Old(kA));
      Save(kA, "more", "more");
      ExpectWhole(kA);
      ExpectWhole(kB);
      std::string kept;
      EXPECT_TRUE(base::ReadFileToString(target.AppendASCII("kept"), &kept));
      EXPECT_EQ("kept", kept);
      base::DeletePathRecursively(beside);
    }
  }
}

// The place of the catalogue belongs to the profile, and so does a name that no site has.
TEST_F(RecordDamageTest, AStrangerInTheRootStillRefusesTheProfile) {
  ObjectId id;
  ASSERT_EQ(FileStatus::kOk, RandomId(&id));
  const auto stranger = path_.AppendASCII(ObjectName(id)), named = path_.AppendASCII("stranger");
  Lock();
  ASSERT_TRUE(base::CreateSymbolicLink(temp_.GetPath(), stranger));
  EXPECT_EQ(FileStatus::kIntegrity, Unlock());
  EXPECT_TRUE(base::IsLink(stranger));
  ASSERT_TRUE(base::DeleteFile(stranger));
  ASSERT_TRUE(base::WriteFile(named, "a file"));
  EXPECT_EQ(FileStatus::kIntegrity, Unlock());
  ASSERT_TRUE(base::DeleteFile(named));
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  ExpectWhole(kB);
}

// The unlock removes what belongs to no site. A damaged site is still one.
TEST_F(RecordDamageTest, CleanupNeverTakesADamagedSiteForLeftovers) {
  const auto directory = DirectoryOf(kA);
  ObjectId id;
  ASSERT_EQ(FileStatus::kOk, RandomId(&id));
  const auto orphan = path_.AppendASCII(ObjectName(id));
  Lock();
  DamageAll(directory);
  const auto broken = Content(directory);
  ASSERT_TRUE(base::CreateDirectory(orphan));
  ASSERT_TRUE(base::SetPosixFilePermissions(orphan, 0700));
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(FileStatus::kOk, Unlock());
    ExpectLost(kA);
    EXPECT_FALSE(base::PathExists(orphan));
    // Nor does a visit start a new record in its place.
    EXPECT_TRUE(Info(kA, true).damaged);
    Lock();
    EXPECT_EQ(broken, Content(directory));
  }
}

TEST_F(RecordDamageTest, TheBackgroundCleanupGoesOnWithTheNextSite) {
  const auto directory = DirectoryOf(kA), other = DirectoryOf(kB);
  ObjectId id;
  ASSERT_EQ(FileStatus::kOk, RandomId(&id));
  const auto leftover = other.AppendASCII(ObjectName(id));
  Lock();
  ASSERT_TRUE(base::WriteFile(leftover, "left"));
  size_t found = 0;
  const auto whole = Content(directory);
  for (const auto& [path, bytes] : whole) {
    Damage(path, Way::kChanged);
    ASSERT_EQ(FileStatus::kOk, Unlock());
    if (!Info(kA).damaged) {
      LeftoverRound round;
      while (round.more) fs_->CollectLeftovers(&round);
      EXPECT_TRUE(round.failed.empty());
      if (Info(kA).damaged) {
        ++found;
        ExpectLost(kA);
      }
      EXPECT_FALSE(base::PathExists(leftover));
    }
    ExpectWhole(kB);
    Lock();
    ASSERT_TRUE(base::WriteFile(path, bytes));
    ASSERT_TRUE(base::WriteFile(leftover, "left"));
  }
  EXPECT_GT(found, 0u);
}

// A clock that was wrong must not keep a site for ever, also when it is damaged.
TEST_F(RecordDamageTest, ATimeInTheFutureCountsAsNowAndIsNotWritten) {
  ASSERT_EQ(FileStatus::kOk, fs_->RecordVisit(Info(kA).id, 2'000'000));
  ASSERT_EQ(FileStatus::kOk, fs_->RecordVisit(Info(kB).id, 2'000'000));
  fs_->ReportDamage(Info(kA).id);
  EXPECT_EQ(FileStatus::kOk, fs_->ClampFutureRecordTimes(1'000'000));
  EXPECT_EQ(1'000'000, Info(kA).last_visit_us);
  EXPECT_EQ(1'000'000, Info(kB).last_visit_us);
  Lock();
  ASSERT_EQ(FileStatus::kOk, Unlock());
  EXPECT_EQ(2'000'000, Info(kA).last_visit_us);
  EXPECT_EQ(1'000'000, Info(kB).last_visit_us);
}

// A file that is not ours cannot be removed. That is no reason to refuse the profile,
// neither when its site is deleted nor when it is opened next, nor to refuse the site.
TEST_F(RecordDamageTest, AStrangeFileInADeletedSiteStaysAndHarmsNobody) {
  const auto directory = DirectoryOf(kA);
  const auto strange = directory.AppendASCII("not ours");
  ASSERT_TRUE(base::WriteFile(strange, "mine"));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(Info(kA).id, {}, &deletion));
  EXPECT_EQ(RecordDeletion::kDeletedFilesPending, deletion);
  EXPECT_TRUE(fs_->unlocked());
  Lock();
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kB);
  Save(kA, "data", Old(kA));
  Save(kA, "more", "more");
  ExpectWhole(kA);
  Lock();
  ASSERT_EQ(FileStatus::kOk, Unlock());
  ExpectWhole(kA);
  size_t kept = 0;
  for (const auto& [path, bytes] : Content(path_)) kept += path.BaseName() == strange.BaseName();
  EXPECT_EQ(1u, kept);
}

// Content that no object can show: the store reads it and finds nonsense.
TEST_F(RecordDamageTest, AStoreCanReportWhatOnlyItSees) {
  fs_->ReportDamage(Info(kA).id);
  fs_->ReportDamage(Info(kA).id);
  ExpectLost(kA);
  ExpectWhole(kB);
  // An owner that comes later hears of it as well.
  Watch();
  EXPECT_EQ(std::vector<std::string>{kA}, told_);
}

}  // namespace
}  // namespace alloy::site_records
