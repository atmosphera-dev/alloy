// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/command_line.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/multiprocess_test.h"
#include "brave/alloy/site_records/encrypted_profile.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "testing/multiprocess_func_list.h"
#include "url/gurl.h"

// A profile whose password is changed opens with exactly one of the two, whatever
// happens on the way.
namespace alloy::site_records {
namespace {

constexpr std::string_view kOld = "the-password-until-now";
constexpr std::string_view kNew = "the-password-from-now-on";
constexpr std::string_view kOther = "never-a-password-of-this-profile";
constexpr auto kPurpose = StorePurpose::kIndexedDb;
// The bootstrap follows 44 bytes of framing in the root.
constexpr size_t kFraming = 44;
constexpr size_t kBeforeSalt = 24;
constexpr size_t kBootstrap = 56 + 80;
constexpr int kInjectedCrash = 73;

using FileNames = std::set<std::string>;

bool Always() {
  return true;
}

PasswordKeySource Source(std::string_view password) {
  return PasswordKeySource(base::as_byte_span(password));
}

// Both passwords are wiped whatever comes of it.
PasswordChange Change(EncryptedProfile& profile, std::string_view from, std::string_view to,
                      base::FunctionRef<bool()> admitted = Always) {
  auto current = Source(from);
  auto next = Source(to);
  const auto result = profile.ChangePassword(current, next, admitted);
  EXPECT_TRUE(current.PasswordClearedForTesting());
  EXPECT_TRUE(next.PasswordClearedForTesting());
  return result;
}

FileStatus OpenData(RecordFileSystem& files, RecordOpen mode, std::shared_ptr<RecordFile>* out) {
  const GURL url("https://kept.example/");
  RecordInfo record;
  const auto status = files.ResolveRecord(url, url::Origin::Create(url),
                                          mode != RecordOpen::kOpen, &record);
  return status == FileStatus::kOk
             ? files.OpenFile(files.Capability(record.id, kPurpose), kPurpose, "database", mode, out)
             : status;
}

std::string ReadData(RecordFileSystem& files) {
  std::shared_ptr<RecordFile> file;
  EXPECT_EQ(FileStatus::kOk, OpenData(files, RecordOpen::kOpen, &file));
  if (!file) return {};
  std::vector<uint8_t> bytes(100);
  size_t size = 0;
  EXPECT_EQ(FileStatus::kOk, file->Read(0, bytes, &size));
  return std::string(bytes.begin(), bytes.begin() + size);
}

FileStatus Write(RecordFile& file, std::string_view text) {
  return file.Write(0, base::as_byte_span(text));
}

std::vector<uint8_t> BootstrapOnDisk(const base::FilePath& profile) {
  const auto root = base::ReadFileToBytes(profile.AppendASCII("root"));
  EXPECT_TRUE(root && root->size() > kFraming + kBootstrap);
  if (!root || root->size() <= kFraming + kBootstrap) return {};
  const auto bytes = base::span(*root).subspan(kFraming, kBootstrap);
  return std::vector<uint8_t>(bytes.begin(), bytes.end());
}

FileNames Files(const base::FilePath& profile) {
  FileNames names;
  base::FileEnumerator files(profile, true, base::FileEnumerator::FILES);
  for (auto path = files.Next(); !path.empty(); path = files.Next()) names.insert(path.value());
  return names;
}

// Whether a cold start with this password gets in. |data| is what it finds.
bool Opens(const base::FilePath& path, std::string_view password, std::string* data = nullptr) {
  std::unique_ptr<EncryptedProfile> profile;
  EXPECT_EQ(FileStatus::kOk, EncryptedProfile::Open(path, &profile));
  if (!profile) return false;
  auto source = Source(password);
  const auto status = profile->Unlock(source);
  EXPECT_TRUE(status == FileStatus::kOk || status == FileStatus::kIntegrity);
  if (status != FileStatus::kOk) return false;
  if (data) *data = ReadData(*profile->files());
  return true;
}

// Never none and never both.
void ExpectOnly(const base::FilePath& path, std::string_view password, std::string_view text) {
  std::string data;
  EXPECT_TRUE(Opens(path, password, &data)) << password;
  EXPECT_EQ(text, data);
  EXPECT_FALSE(Opens(path, password == kOld ? kNew : kOld));
}

class PasswordChangeTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    auto source = Source(kOld);
    std::unique_ptr<EncryptedProfile> profile;
    ASSERT_EQ(FileStatus::kOk, EncryptedProfile::Create(path_, source, &profile));
    profile_ = std::move(profile);
    ASSERT_EQ(FileStatus::kOk, OpenData(*profile_->files(), RecordOpen::kCreate, &file_));
    ASSERT_EQ(FileStatus::kOk, Write(*file_, "first"));
    ASSERT_EQ(FileStatus::kOk, file_->Sync());
  }

  void Close() {
    file_.reset();
    profile_.reset();
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<EncryptedProfile> profile_;
  std::shared_ptr<RecordFile> file_;
};

TEST_F(PasswordChangeTest, OnlyTheNewPasswordOpensAndTheProfileGoesOn) {
  const auto files = profile_->files();
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
  ASSERT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
  // The same files and handles go on, and what is written later keeps the password.
  EXPECT_EQ(files, profile_->files());
  EXPECT_EQ("waits", ReadData(*files));
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "after"));
  ASSERT_EQ(FileStatus::kOk, file_->Sync());
  ASSERT_EQ(FileStatus::kOk, profile_->Lock());
  EXPECT_TRUE(profile_->KeysClearedForTesting());
  auto old = Source(kOld);
  EXPECT_EQ(FileStatus::kIntegrity, profile_->Unlock(old));
  auto next = Source(kNew);
  ASSERT_EQ(FileStatus::kOk, profile_->Unlock(next));
  EXPECT_EQ("after", ReadData(*profile_->files()));
  Close();
  ExpectOnly(path_, kNew, "after");
}

TEST_F(PasswordChangeTest, WhatWaitedIsSavedWithTheChange) {
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
  ASSERT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  // What is on the disk now, without the publication that a lock makes.
  const auto copy = temp_.GetPath().AppendASCII("copy");
  ASSERT_TRUE(base::CopyDirectory(path_, copy, true));
  ExpectOnly(copy, kNew, "waits");
}

TEST_F(PasswordChangeTest, ARefusalChangesNothing) {
  const auto before = base::ReadFileToBytes(path_.AppendASCII("root"));
  const auto names = Files(path_);
  const auto refused = [&](PasswordChange expected, std::string_view from, std::string_view to) {
    SCOPED_TRACE(std::string(from) + " to " + std::string(to));
    EXPECT_EQ(expected, Change(*profile_, from, to));
    EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
    EXPECT_EQ(before, base::ReadFileToBytes(path_.AppendASCII("root")));
    EXPECT_EQ(names, Files(path_));
  };
  refused(PasswordChange::kWrong, kOther, kNew);
  refused(PasswordChange::kWrong, "", kNew);
  refused(PasswordChange::kFailed, kOld, "");
  refused(PasswordChange::kFailed, kOther, "");
  refused(PasswordChange::kFailed, "", "");
  // The same one is no refusal.
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kOld));
  ASSERT_EQ(FileStatus::kOk, profile_->Lock());
  EXPECT_EQ(PasswordChange::kLocked, Change(*profile_, kOld, kNew));
  EXPECT_EQ(PasswordChange::kLocked, Change(*profile_, kOther, ""));
  Close();
  ExpectOnly(path_, kOld, "first");
}

class OtherSource : public KeySource {
 public:
  KeySourceKind kind() const override { return KeySourceKind::kExternal; }
  FileStatus Derive(const KeySourceParameters& parameters, SecretKey* key) override {
    *key = SecretKey(parameters.salt);
    return FileStatus::kOk;
  }
};

TEST_F(PasswordChangeTest, AProfileWithoutAPasswordGetsNone) {
  OtherSource source;
  std::unique_ptr<EncryptedProfile> profile;
  ASSERT_EQ(FileStatus::kOk,
            EncryptedProfile::Create(temp_.GetPath().AppendASCII("other"), source, &profile));
  EXPECT_EQ(PasswordChange::kFailed, Change(*profile, kOld, kNew));
  EXPECT_EQ(PasswordChange::kFailed, Change(*profile, "", kNew));
  ASSERT_EQ(FileStatus::kOk, profile->Lock());
  EXPECT_EQ(FileStatus::kOk, profile->Unlock(source));
}

TEST_F(PasswordChangeTest, EachChangeHasANewSaltAndTheParametersOfANewProfile) {
  const auto created = BootstrapOnDisk(path_);
  ASSERT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kOld));
  const auto same = BootstrapOnDisk(path_);
  ASSERT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  const auto changed = BootstrapOnDisk(path_);
  const auto part = [](const std::vector<uint8_t>& bootstrap, size_t from, size_t size) {
    const auto bytes = base::span(bootstrap).subspan(from, size);
    return std::vector<uint8_t>(bytes.begin(), bytes.end());
  };
  for (const auto& later : {same, changed}) {
    // Format, source and the cost of Argon2.
    EXPECT_EQ(part(created, 0, kBeforeSalt), part(later, 0, kBeforeSalt));
    EXPECT_NE(part(created, kBeforeSalt, 32), part(later, kBeforeSalt, 32));
    EXPECT_NE(part(created, 56, 80), part(later, 56, 80));
  }
  EXPECT_NE(part(same, kBeforeSalt, 32), part(changed, kBeforeSalt, 32));
}

TEST_F(PasswordChangeTest, TheOldBootstrapIsInNoFileAfterwards) {
  const auto old = BootstrapOnDisk(path_);
  const auto holding = [&](size_t from, size_t size) {
    FileNames names;
    for (const auto& name : Files(path_)) {
      const auto bytes = base::ReadFileToBytes(base::FilePath(name));
      if (!bytes || !std::ranges::search(*bytes, base::span(old).subspan(from, size)).empty())
        names.insert(name);
    }
    return names;
  };
  const FileNames root{path_.AppendASCII("root").value()};
  ASSERT_EQ(root, holding(kBeforeSalt, 32));
  ASSERT_EQ(root, holding(56, 80));
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
  ASSERT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  EXPECT_EQ(FileNames(), holding(kBeforeSalt, 32));
  EXPECT_EQ(FileNames(), holding(56, 80));
}

TEST_F(PasswordChangeTest, ASecondChangeMeanwhileIsRefused) {
  int asked = 0;
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew, [&] {
    if (++asked == 2) {
      EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kOld, kOther));
    }
    return true;
  }));
  EXPECT_EQ(3, asked);
  // And not one after it.
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kNew, kOld));
  EXPECT_EQ(PasswordChange::kWrong, Change(*profile_, kNew, kOld));
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  Close();
  ExpectOnly(path_, kNew, "first");
}

// The first question comes before the first derivation, the second one before the
// second, and the last one right before the write.
class LockDuringChangeTest : public PasswordChangeTest,
                             public testing::WithParamInterface<int> {};
INSTANTIATE_TEST_SUITE_P(Questions, LockDuringChangeTest, testing::Values(1, 2));

// Lock() returns while the call is still under way, so no derivation holds it up.
TEST_P(LockDuringChangeTest, ALockBetweenTheDerivationsWinsAtOnce) {
  const auto bootstrap = BootstrapOnDisk(path_);
  int asked = 0;
  EXPECT_EQ(PasswordChange::kLocked, Change(*profile_, kOld, kNew, [&] {
    if (!asked) EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
    if (++asked == GetParam()) {
      EXPECT_EQ(FileStatus::kOk, profile_->Lock());
      EXPECT_EQ(ProfileState::kLocked, profile_->state());
      EXPECT_TRUE(profile_->KeysClearedForTesting());
    }
    return true;
  }));
  EXPECT_EQ(ProfileState::kLocked, profile_->state());
  EXPECT_TRUE(profile_->KeysClearedForTesting());
  EXPECT_EQ(bootstrap, BootstrapOnDisk(path_));
  Close();
  ExpectOnly(path_, kOld, "first");
}

TEST_P(LockDuringChangeTest, AnotherUnlockDoesNotBringTheChangeBack) {
  const auto bootstrap = BootstrapOnDisk(path_);
  int asked = 0;
  EXPECT_EQ(PasswordChange::kLocked, Change(*profile_, kOld, kNew, [&] {
    if (++asked == GetParam()) {
      EXPECT_EQ(FileStatus::kOk, profile_->Lock());
      auto source = Source(kOld);
      EXPECT_EQ(FileStatus::kOk, profile_->Unlock(source));
    }
    return true;
  }));
  EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
  EXPECT_EQ(bootstrap, BootstrapOnDisk(path_));
  Close();
  ExpectOnly(path_, kOld, "first");
}

// A profile with views locks in steps, and says so before its files hear of it.
TEST_F(PasswordChangeTest, ALockThatIsOnItsWayWinsAtEveryQuestion) {
  const auto before = base::ReadFileToBytes(path_.AppendASCII("root"));
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
  for (int question = 1; question <= 3; ++question) {
    SCOPED_TRACE(question);
    int asked = 0;
    EXPECT_EQ(PasswordChange::kLocked,
              Change(*profile_, kOld, kNew, [&] { return ++asked < question; }));
    EXPECT_EQ(question, asked);
    EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
    EXPECT_EQ(before, base::ReadFileToBytes(path_.AppendASCII("root")));
  }
}

// It asked before the write began, and waits for the barrier that the change has.
TEST_F(PasswordChangeTest, ALockThatWaitsBeforeTheWriteWins) {
  const auto files = profile_->files();
  std::thread lock;
  int asked = 0;
  EXPECT_EQ(PasswordChange::kLocked, Change(*profile_, kOld, kNew, [&] {
    if (++asked == 3) {
      lock = std::thread([&] { EXPECT_EQ(FileStatus::kOk, profile_->Lock()); });
      while (!files->LockRequestedForTesting()) std::this_thread::yield();
    }
    return true;
  }));
  ASSERT_TRUE(lock.joinable());
  lock.join();
  EXPECT_EQ(ProfileState::kLocked, profile_->state());
  Close();
  ExpectOnly(path_, kOld, "first");
}

// Later than that it waits for the one short write and follows at once.
TEST_F(PasswordChangeTest, ALockDuringTheWriteFollowsIt) {
  // Without data that waits the fences are those of the one root. With it the first
  // ones belong to the ordinary publication before.
  for (const bool waits : {false, true}) {
    for (int at = 1; at <= 4; ++at) {
      SCOPED_TRACE(at);
      const auto from = at % 2 ? kOld : kNew, to = at % 2 ? kNew : kOld;
      if (waits) ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
      const auto files = profile_->files();
      std::thread lock;
      int passed = 0;
      files->SetFaultForTesting([&](PublishFence, const base::FilePath&) {
        EXPECT_NE(ProfileState::kError, profile_->state());
        if (++passed == at) {
          lock = std::thread([&] { EXPECT_EQ(FileStatus::kOk, profile_->Lock()); });
          while (!files->LockRequestedForTesting()) std::this_thread::yield();
        }
        return FileStatus::kOk;
      });
      EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, from, to));
      const bool locked = lock.joinable();
      if (locked) lock.join();
      files->SetFaultForTesting({});
      ASSERT_TRUE(locked);
      EXPECT_EQ(ProfileState::kLocked, profile_->state());
      EXPECT_TRUE(profile_->KeysClearedForTesting());
      auto refused = Source(from);
      EXPECT_EQ(FileStatus::kIntegrity, profile_->Unlock(refused));
      auto source = Source(to);
      ASSERT_EQ(FileStatus::kOk, profile_->Unlock(source));
      ASSERT_EQ(FileStatus::kOk, OpenData(*profile_->files(), RecordOpen::kOpen, &file_));
    }
  }
}

TEST_F(PasswordChangeTest, TheLastOwnerMayLetGoMeanwhile) {
  int asked = 0;
  auto caller = profile_;
  file_.reset();
  EXPECT_EQ(PasswordChange::kChanged, Change(*caller, kOld, kNew, [&] {
    if (++asked == 2) std::thread([&] { profile_.reset(); }).join();
    return true;
  }));
  // The call has the last one. Its end locks the profile.
  ASSERT_EQ(1, caller.use_count());
  caller.reset();
  ExpectOnly(path_, kNew, "first");
}

TEST_F(PasswordChangeTest, WritesGoOnAndNothingIsLost) {
  std::atomic<bool> stop{false};
  std::atomic<int> written{0};
  std::thread writer([&] {
    for (int i = 1; !stop; ++i) {
      const auto text = "write " + base::NumberToString(i);
      if (Write(*file_, text) != FileStatus::kOk || file_->Sync() != FileStatus::kOk) break;
      written = i;
    }
  });
  std::vector<int> seen;
  for (int i = 0; i < 4; ++i) {
    int asked = 0;
    EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, i % 2 ? kNew : kOld, i % 2 ? kOld : kNew, [&] {
      // The writer gets on while the change is on its way, at the latest now.
      if (++asked == 2) {
        for (const int before = written; written == before;) std::this_thread::yield();
      }
      EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
      return true;
    }));
    seen.push_back(written);
  }
  stop = true;
  writer.join();
  EXPECT_TRUE(std::ranges::is_sorted(seen));
  EXPECT_GT(seen.back(), seen.front());
  const auto last = "write " + base::NumberToString(written);
  Close();
  ExpectOnly(path_, kOld, last);
}

class PasswordChangeFaultTest : public PasswordChangeTest {
 protected:
  // Fails the |at|th time that a fence of |kind| is passed.
  void FailAt(PublishFence kind, int at = 1) {
    profile_->files()->SetFaultForTesting([=, left = at](PublishFence fence,
                                                         const base::FilePath&) mutable {
      return fence == kind && --left == 0 ? FileStatus::kIo : FileStatus::kOk;
    });
  }
};

TEST_F(PasswordChangeFaultTest, AnErrorBeforeTheRenameLeavesAnOpenProfile) {
  for (const bool waits : {false, true}) {
    for (const auto fence : {PublishFence::kRootWritten, PublishFence::kRootSynced}) {
      SCOPED_TRACE(static_cast<int>(fence));
      const auto text = waits ? "waits" : "first";
      if (waits) ASSERT_EQ(FileStatus::kOk, Write(*file_, text));
      const auto bootstrap = BootstrapOnDisk(path_);
      // The first root, if there are two, saves what waited.
      FailAt(fence, waits ? 2 : 1);
      const auto names = Files(path_);
      EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kOld, kNew));
      EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
      EXPECT_EQ(bootstrap, BootstrapOnDisk(path_));
      if (!waits) EXPECT_EQ(names, Files(path_));
      for (const auto& name : Files(path_)) {
        // No unfinished root, which would lie beside the finished one.
        if (base::FilePath(name).DirName() == path_) {
          EXPECT_EQ("root", base::FilePath(name).BaseName().value());
        }
      }
      profile_->files()->SetFaultForTesting({});
      // It writes on, with the old password.
      EXPECT_EQ(text, ReadData(*profile_->files()));
      ASSERT_EQ(FileStatus::kOk, Write(*file_, text));
      ASSERT_EQ(FileStatus::kOk, file_->Sync());
      EXPECT_EQ(bootstrap, BootstrapOnDisk(path_));
    }
  }
  // And the change is possible afterwards.
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  Close();
  ExpectOnly(path_, kNew, "waits");
}

TEST_F(PasswordChangeFaultTest, AFolderThatTakesNoFileLeavesAnOpenProfile) {
  ASSERT_TRUE(base::SetPosixFilePermissions(path_, 0500));
  EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kOld, kNew));
  ASSERT_TRUE(base::SetPosixFilePermissions(path_, 0700));
  EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
  Close();
  ExpectOnly(path_, kOld, "first");
}

TEST_F(PasswordChangeFaultTest, AnErrorAfterTheRenameIsUncertain) {
  for (const auto fence : {PublishFence::kRootRenamed, PublishFence::kRootDirectorySynced}) {
    for (const bool waits : {false, true}) {
      SCOPED_TRACE(static_cast<int>(fence));
      if (waits) ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
      FailAt(fence, waits ? 2 : 1);
      EXPECT_EQ(PasswordChange::kUncertain, Change(*profile_, kOld, kNew));
      EXPECT_EQ(ProfileState::kError, profile_->state());
      EXPECT_EQ(FileStatus::kCommitUncertain, profile_->files()->failure());
      // Nothing is written any more, so the new one stays in place.
      EXPECT_NE(FileStatus::kOk, Write(*file_, "late"));
      EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kNew, kOther));
      EXPECT_EQ(FileStatus::kCommitUncertain, profile_->Lock());
      EXPECT_EQ(ProfileState::kLocked, profile_->state());
      EXPECT_TRUE(profile_->KeysClearedForTesting());
      auto old = Source(kOld);
      EXPECT_EQ(FileStatus::kIntegrity, profile_->Unlock(old));
      auto next = Source(kNew);
      ASSERT_EQ(FileStatus::kOk, profile_->Unlock(next));
      EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kNew, kOld));
      ASSERT_EQ(FileStatus::kOk, OpenData(*profile_->files(), RecordOpen::kOpen, &file_));
      if (waits) EXPECT_EQ("waits", ReadData(*profile_->files()));
    }
  }
}

// A file server can do that.
TEST_F(PasswordChangeFaultTest, ARenameThatAnswersWithAnErrorIsUncertain) {
  profile_->files()->SetFaultForTesting([&](PublishFence fence, const base::FilePath& file) {
    if (fence != PublishFence::kRootSynced) return FileStatus::kOk;
    EXPECT_TRUE(base::ReplaceFile(file, path_.AppendASCII("root"), nullptr));
    return FileStatus::kIo;
  });
  EXPECT_EQ(PasswordChange::kUncertain, Change(*profile_, kOld, kNew));
  EXPECT_EQ(ProfileState::kError, profile_->state());
  Close();
  ExpectOnly(path_, kNew, "first");
}

// Either root that this can leave has the old bootstrap, so nothing is uncertain.
TEST_F(PasswordChangeFaultTest, DataThatCannotBeSavedClosesTheProfileWithTheOldPassword) {
  for (const auto fence : {PublishFence::kObjectWritten, PublishFence::kRootWritten,
                           PublishFence::kRootRenamed, PublishFence::kObsoleteDirectorySynced}) {
    SCOPED_TRACE(static_cast<int>(fence));
    ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
    const auto bootstrap = BootstrapOnDisk(path_);
    FailAt(fence);
    EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kOld, kNew));
    EXPECT_EQ(ProfileState::kError, profile_->state());
    EXPECT_EQ(bootstrap, BootstrapOnDisk(path_));
    EXPECT_NE(FileStatus::kOk, profile_->Lock());
    auto next = Source(kNew);
    EXPECT_EQ(FileStatus::kIntegrity, profile_->Unlock(next));
    auto old = Source(kOld);
    ASSERT_EQ(FileStatus::kOk, profile_->Unlock(old));
    ASSERT_EQ(FileStatus::kOk, OpenData(*profile_->files(), RecordOpen::kOpen, &file_));
  }
}

TEST_F(PasswordChangeFaultTest, AFullDiskIsRefusedBeforeAnythingIsWritten) {
  ASSERT_EQ(FileStatus::kOk, Write(*file_, "waits"));
  const auto names = Files(path_);
  const auto before = base::ReadFileToBytes(path_.AppendASCII("root"));
  int fences = 0;
  profile_->files()->SetFaultForTesting([&](PublishFence, const base::FilePath&) {
    ++fences;
    return FileStatus::kOk;
  });
  for (const auto space : {DiskSpace{.bytes = 4096}, DiskSpace{.files = 1}}) {
    profile_->files()->SetFreeSpaceForTesting([space] { return space; });
    EXPECT_EQ(PasswordChange::kFailed, Change(*profile_, kOld, kNew));
    EXPECT_EQ(ProfileState::kUnlocked, profile_->state());
  }
  EXPECT_EQ(0, fences);
  EXPECT_EQ(names, Files(path_));
  EXPECT_EQ(before, base::ReadFileToBytes(path_.AppendASCII("root")));
  // Stores stop long before that, and leave enough for this.
  profile_->files()->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1 << 20}; });
  EXPECT_EQ(PasswordChange::kChanged, Change(*profile_, kOld, kNew));
  Close();
  ExpectOnly(path_, kNew, "waits");
}

TEST(RoomToPublishTest, CountsWhatWaitsAndBothRoots) {
  EXPECT_TRUE(HasRoomToPublishTwice({}, 1 << 20));
  EXPECT_FALSE(HasRoomToPublishTwice({.bytes = 0}, 0));
  EXPECT_FALSE(HasRoomToPublishTwice({.bytes = 2 * 4200}, 0));
  EXPECT_TRUE(HasRoomToPublishTwice({.bytes = 1 << 20}, 0));
  EXPECT_FALSE(HasRoomToPublishTwice({.bytes = 1 << 20}, 1 << 20));
  EXPECT_TRUE(HasRoomToPublishTwice({.bytes = 3 << 20}, 1 << 20));
  EXPECT_FALSE(HasRoomToPublishTwice({.bytes = 1 << 20, .files = 3}, 0));
}

SecretKey KeyOf(uint8_t byte) {
  ObjectId bytes;
  bytes.fill(byte);
  return SecretKey(bytes);
}

TEST(SameKeyTest, ComparesEveryByte) {
  EXPECT_TRUE(SameKey(KeyOf(7), KeyOf(7)));
  for (size_t i = 0; i < 32; ++i) {
    ObjectId bytes;
    bytes.fill(7);
    base::span(bytes)[i] ^= 1;
    EXPECT_FALSE(SameKey(SecretKey(bytes), KeyOf(7))) << i;
  }
}

class BootstrapTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path_, KeyOf(1), {1}, &files_));
  }
  FileStatus Replace(std::vector<uint8_t> next) {
    return files_->ReplaceBootstrap(Always, [&](const SecretKey& key, std::vector<uint8_t>* out) {
      EXPECT_TRUE(SameKey(key, KeyOf(1)));
      *out = std::move(next);
      return FileStatus::kOk;
    });
  }
  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> files_;
};

// An envelope that opens could still be that of another profile.
TEST_F(BootstrapTest, OnlyTheKeyOfTheseFilesIsRight) {
  bool matches = false;
  const auto check = [&](uint8_t key, FileStatus opened) {
    return files_->CheckBootstrapKey([&](base::span<const uint8_t> bootstrap, SecretKey* out) {
      EXPECT_TRUE(std::ranges::equal(std::vector<uint8_t>{1}, bootstrap));
      *out = KeyOf(key);
      return opened;
    }, &matches);
  };
  EXPECT_EQ(FileStatus::kOk, check(1, FileStatus::kOk));
  EXPECT_TRUE(matches);
  EXPECT_EQ(FileStatus::kOk, check(2, FileStatus::kOk));
  EXPECT_FALSE(matches);
  EXPECT_EQ(FileStatus::kOk, check(1, FileStatus::kIntegrity));
  EXPECT_FALSE(matches);
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  matches = true;
  EXPECT_EQ(FileStatus::kDenied, check(0, FileStatus::kOk));
  EXPECT_FALSE(matches);
}

TEST_F(BootstrapTest, NothingGrowsWithManyChanges) {
  const auto names = Files(path_);
  const auto size = base::ComputeDirectorySize(path_);
  for (int i = 0; i < 300; ++i) {
    ASSERT_EQ(FileStatus::kOk, Replace({static_cast<uint8_t>(i)})) << i;
  }
  EXPECT_EQ(names, Files(path_));
  EXPECT_EQ(size, base::ComputeDirectorySize(path_));
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, KeyOf(1), &files_));
  EXPECT_EQ(std::vector<uint8_t>{static_cast<uint8_t>(299)}, files_->bootstrap());
}

TEST_F(BootstrapTest, ABootstrapThatCannotBeMadeChangesNothing) {
  const auto before = base::ReadFileToBytes(path_.AppendASCII("root"));
  EXPECT_EQ(FileStatus::kInvalid,
            files_->ReplaceBootstrap(Always, [](const SecretKey&, std::vector<uint8_t>*) {
              return FileStatus::kInvalid;
            }));
  EXPECT_EQ(FileStatus::kInvalid, Replace(std::vector<uint8_t>(5000)));
  EXPECT_TRUE(files_->unlocked());
  EXPECT_EQ(before, base::ReadFileToBytes(path_.AppendASCII("root")));
  EXPECT_EQ(std::vector<uint8_t>{1}, files_->bootstrap());
}

}  // namespace

// Changes the password with data that waits, saves something else right after it, and
// dies at one fence on the way.
MULTIPROCESS_TEST_MAIN(AlloyPasswordCrashChild) {
  const auto* command = base::CommandLine::ForCurrentProcess();
  const auto path = command->GetSwitchValuePath("password-profile");
  const auto receipt = command->GetSwitchValuePath("password-receipt");
  int target = 0;
  if (!base::StringToInt(command->GetSwitchValueASCII("password-fault"), &target)) return 1;
  std::unique_ptr<EncryptedProfile> profile;
  auto source = Source(kOld);
  std::shared_ptr<RecordFile> file;
  if (EncryptedProfile::Open(path, &profile) != FileStatus::kOk ||
      profile->Unlock(source) != FileStatus::kOk ||
      OpenData(*profile->files(), RecordOpen::kOpen, &file) != FileStatus::kOk ||
      Write(*file, "waits") != FileStatus::kOk) {
    return 2;
  }
  int passed = 0;
  std::string renamed;
  profile->files()->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    // One letter for each root in its place: of the data, of the change, of the rest.
    if (fence == PublishFence::kRootRenamed) renamed += 'r';
    if (++passed == target) {
      _exit(base::WriteFile(receipt, renamed) ? kInjectedCrash : 3);
    }
    return FileStatus::kOk;
  });
  auto current = Source(kOld);
  auto next = Source(kNew);
  if (profile->ChangePassword(current, next, Always) != PasswordChange::kChanged) _exit(4);
  if (Write(*file, "after") != FileStatus::kOk || file->Sync() != FileStatus::kOk) _exit(5);
  // No destructor, so nothing is saved that was not before.
  _exit(base::WriteFile(receipt, renamed) ? 0 : 3);
}

namespace {

constexpr int kCrashParts = 8;

class PasswordCrashTest : public PasswordChangeTest, public testing::WithParamInterface<int> {};
INSTANTIATE_TEST_SUITE_P(Parts, PasswordCrashTest, testing::Range(0, kCrashParts));

TEST_P(PasswordCrashTest, ExactlyOnePasswordOpensAfterACrashAtAnyFence) {
  Close();
  std::set<std::string> seen;
  bool crashed = true;
  for (int point = 1 + GetParam(); crashed; point += kCrashParts) {
    SCOPED_TRACE(point);
    ASSERT_LT(point, 300);
    const auto path = temp_.GetPath().AppendASCII("at" + base::NumberToString(point));
    const auto receipt = path.AddExtensionASCII("receipt");
    ASSERT_TRUE(base::CopyDirectory(path_, path, true));
    auto command = base::GetMultiProcessTestChildBaseCommandLine();
    command.AppendSwitchPath("password-profile", path);
    command.AppendSwitchPath("password-receipt", receipt);
    command.AppendSwitchASCII("password-fault", base::NumberToString(point));
    auto child = base::SpawnMultiProcessTestChild("AlloyPasswordCrashChild", command, {});
    ASSERT_TRUE(child.IsValid());
    int exit = -1;
    const bool stopped = base::WaitForMultiprocessTestChildExit(child, base::Seconds(30), &exit);
    if (!stopped) base::TerminateMultiProcessTestChild(child, 99, true);
    ASSERT_TRUE(stopped);
    ASSERT_TRUE(exit == 0 || exit == kInjectedCrash) << exit;
    crashed = exit == kInjectedCrash;
    std::string renamed;
    ASSERT_TRUE(base::ReadFileToString(receipt, &renamed));
    seen.insert(renamed);
    // The root in place decides, and nothing else.
    constexpr const char* kData[] = {"first", "waits", "waits", "after"};
    ASSERT_LT(renamed.size(), std::size(kData));
    ASSERT_NO_FATAL_FAILURE(ExpectOnly(path, renamed.size() < 2 ? kOld : kNew,
                                       base::span(kData)[renamed.size()]));
    if (!crashed) EXPECT_EQ("rrr", renamed);
    ASSERT_TRUE(base::DeletePathRecursively(path));
  }
  // Every part comes by all four states of the disk, unless the one of the change,
  // which has few fences, falls between two of its points.
  EXPECT_GE(seen.size(), 3u);
}

}  // namespace
}  // namespace alloy::site_records
