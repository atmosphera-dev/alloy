// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_file_system.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include "base/command_line.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/multiprocess_test.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "testing/multiprocess_func_list.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {

constexpr auto kPurpose = StorePurpose::kIndexedDb;

SecretKey TestProfileKey() {
  ObjectId bytes;
  bytes.fill(0x37);
  return SecretKey(bytes);
}

class RecordFileSystemTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Create(path_, TestProfileKey(), {}, &fs_));
    Resolve("https://en.wikipedia.org/", true, &record_);
    cap_ = fs_->Capability(record_.id, kPurpose);
  }

  void Resolve(std::string_view principal, bool create, RecordInfo* out) {
    const GURL url(principal);
    ASSERT_EQ(FileStatus::kOk,
              fs_->ResolveRecord(url, url::Origin::Create(url), create, out));
  }

  void Reopen() {
    ASSERT_EQ(FileStatus::kOk, fs_->Lock());
    ASSERT_TRUE(fs_->KeysClearedForTesting());
    fs_.reset();
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
    Resolve("http://ru.wikipedia.org/", false, &record_);
    cap_ = fs_->Capability(record_.id, kPurpose);
  }

  std::string Read(const std::shared_ptr<RecordFile>& file, size_t length,
                     uint64_t offset = 0) {
    std::vector<uint8_t> bytes(length);
    size_t read = 0;
    EXPECT_EQ(FileStatus::kOk, file->Read(offset, bytes, &read));
    return std::string(bytes.begin(), bytes.begin() + read);
  }

  std::map<base::FilePath, std::vector<uint8_t>> PhysicalFiles() {
    std::map<base::FilePath, std::vector<uint8_t>> files;
    base::FileEnumerator scan(path_, true, base::FileEnumerator::FILES);
    for (auto path = scan.Next(); !path.empty(); path = scan.Next()) {
      auto bytes = base::ReadFileToBytes(path);
      EXPECT_TRUE(bytes);
      if (bytes) {
        files.emplace(path, std::move(*bytes));
      }
    }
    return files;
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> fs_;
  RecordInfo record_;
  RecordCapability cap_;
};

class ProfileCreationTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
  }
  // Another process makes the profile and ends at |step|, as if it were killed
  // there. Its exit code tells whether there was such a step.
  int CreateUntil(int step) {
    auto command = base::GetMultiProcessTestChildBaseCommandLine();
    command.AppendSwitchPath("profile-path", path_);
    command.AppendSwitchASCII("last-step", base::NumberToString(step));
    auto child = base::SpawnMultiProcessTestChild("AlloyProfileCreationChild",
                                                  command, {});
    int exit = -1;
    EXPECT_TRUE(base::WaitForMultiprocessTestChildExit(child, base::Seconds(60),
                                                       &exit));
    return exit;
  }
  std::set<std::string> Names() const {
    std::set<std::string> names;
    base::FileEnumerator(temp_.GetPath(), false,
                         base::FileEnumerator::FILES |
                             base::FileEnumerator::DIRECTORIES)
        .ForEach([&](const base::FilePath& path) {
          names.insert(path.BaseName().value());
        });
    return names;
  }
  // Every file with its content, and every directory.
  static std::map<std::string, std::string> Tree(const base::FilePath& root) {
    std::map<std::string, std::string> tree;
    base::FileEnumerator(root, true,
                         base::FileEnumerator::FILES |
                             base::FileEnumerator::DIRECTORIES)
        .ForEach([&](const base::FilePath& path) {
          auto& text = tree[path.value()];
          if (!base::DirectoryExists(path)) {
            EXPECT_TRUE(base::ReadFileToString(path, &text));
          }
        });
    return tree;
  }
  base::ScopedTempDir temp_;
  base::FilePath path_;
};

TEST_F(ProfileCreationTest, AKillAtAnyStepLeavesThePlaceFreeOrAWholeProfile) {
  // Which outcomes there were: some kills come before the profile is whole, some
  // after.
  bool free = false;
  bool whole = false;
  bool killed_whole = false;
  for (int step = 1;; ++step) {
    SCOPED_TRACE(step);
    ASSERT_LT(step, 1000);
    const int exit = CreateUntil(step);
    ASSERT_TRUE(exit == 0 || exit == 9) << exit;
    std::shared_ptr<RecordFileSystem> files;
    auto status = RecordFileSystem::Open(path_, TestProfileKey(), &files);
    if (status == FileStatus::kNotFound) {
      // Never away again once it was there.
      EXPECT_FALSE(whole);
      free = true;
      status = RecordFileSystem::Create(path_, TestProfileKey(), {}, &files);
    } else {
      whole = true;
      killed_whole |= exit != 0;
    }
    ASSERT_EQ(FileStatus::kOk, status);
    EXPECT_EQ(std::set<std::string>{"profile"}, Names());
    // It is a profile like any other: it takes a record and opens again.
    RecordInfo record;
    const GURL url("https://example.com/");
    ASSERT_EQ(FileStatus::kOk, files->ResolveRecord(
        url, url::Origin::Create(url), true, &record));
    ASSERT_EQ(FileStatus::kOk, files->Lock());
    files.reset();
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Open(path_, TestProfileKey(), &files));
    ASSERT_EQ(FileStatus::kOk, files->Lock());
    files.reset();
    ASSERT_TRUE(base::DeletePathRecursively(path_));
    if (exit == 0) {
      RecordProperty("steps", step - 1);
      EXPECT_TRUE(free);
      EXPECT_TRUE(killed_whole);
      return;
    }
  }
}

TEST_F(ProfileCreationTest, WhatIsNoProfileStays) {
  std::shared_ptr<RecordFileSystem> files;
  // Something else in the place, and something else beside it.
  ASSERT_TRUE(base::WriteFile(path_, "mine"));
  EXPECT_EQ(FileStatus::kExists,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ASSERT_TRUE(base::DeleteFile(path_));
  const auto beside = ObjectDirectory::UnfinishedPlace(path_);
  ASSERT_TRUE(base::CreateDirectoryAndGetError(beside, nullptr));
  ASSERT_TRUE(base::SetPosixFilePermissions(beside, 0700));
  ASSERT_TRUE(base::WriteFile(beside.AppendASCII("letter.txt"), "mine"));
  EXPECT_EQ(FileStatus::kIntegrity,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  std::string text;
  EXPECT_TRUE(base::ReadFileToString(beside.AppendASCII("letter.txt"), &text));
  EXPECT_EQ("mine", text);
  ASSERT_TRUE(base::DeleteFile(beside.AppendASCII("letter.txt")));
  ASSERT_TRUE(base::CreateSymbolicLink(path_, beside.AppendASCII("root")));
  EXPECT_EQ(FileStatus::kIntegrity,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  EXPECT_TRUE(base::IsLink(beside.AppendASCII("root")));
  EXPECT_FALSE(base::PathExists(path_));
}

TEST_F(ProfileCreationTest, ACreationNeverTouchesACompletedProfile) {
  std::shared_ptr<RecordFileSystem> files;
  const auto whole = [&](const base::FilePath& path) {
    std::shared_ptr<RecordFileSystem> opened;
    return RecordFileSystem::Open(path, TestProfileKey(), &opened) ==
               FileStatus::kOk &&
           opened->Lock() == FileStatus::kOk;
  };
  // The names of unfinished ones are nobody else's.
  const auto unfinished = ObjectDirectory::UnfinishedPlace(path_);
  EXPECT_EQ(FileStatus::kInvalid,
            RecordFileSystem::Create(unfinished, TestProfileKey(), {}, &files));
  EXPECT_TRUE(Names().empty());
  // Another process completes the same profile while this one waits for the lock.
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ASSERT_EQ(FileStatus::kOk, files->Lock());
  files.reset();
  ASSERT_TRUE(base::Move(path_, unfinished));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [from = unfinished, to = path_](PublishFence fence, const base::FilePath&) {
        if (fence == PublishFence::kUnfinishedLocked && !base::PathExists(to)) {
          EXPECT_TRUE(base::Move(from, to));
        }
        return FileStatus::kOk;
      });
  EXPECT_EQ(FileStatus::kExists,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
  EXPECT_TRUE(whole(path_));
  EXPECT_EQ(std::set<std::string>{"profile"}, Names());
}

TEST_F(ProfileCreationTest, ADirectoryPutInThePlaceOfTheNewOneIsLeftAlone) {
  std::shared_ptr<RecordFileSystem> files;
  const auto mine = temp_.GetPath().AppendASCII("mine");
  ASSERT_TRUE(base::CreateDirectoryAndGetError(mine, nullptr));
  ASSERT_TRUE(base::SetPosixFilePermissions(mine, 0700));
  ASSERT_TRUE(base::WriteFile(mine.AppendASCII("letter.txt"), "mine"));
  const auto unfinished = ObjectDirectory::UnfinishedPlace(path_);
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [&](PublishFence fence, const base::FilePath& path) {
        if (fence == PublishFence::kDirectoryMade && path == unfinished) {
          EXPECT_TRUE(base::DeleteFile(unfinished));
          EXPECT_TRUE(base::Move(mine, unfinished));
        }
        return FileStatus::kOk;
      });
  EXPECT_EQ(FileStatus::kDenied,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
  EXPECT_FALSE(files);
  EXPECT_FALSE(base::PathExists(path_));
  EXPECT_FALSE(base::PathExists(unfinished.AppendASCII("root")));
  // The next creation does not take it for what an earlier one left either.
  EXPECT_EQ(FileStatus::kIntegrity,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  std::string text;
  EXPECT_TRUE(
      base::ReadFileToString(unfinished.AppendASCII("letter.txt"), &text));
  EXPECT_EQ("mine", text);
}

// Names like those of a profile, so that only the rest tells it is none.
TEST_F(ProfileCreationTest, NothingGoesFromADirectoryThatIsNotFromACreation) {
  const auto unfinished = ObjectDirectory::UnfinishedPlace(path_);
  const auto name = [](char digit) { return std::string(64, digit); };
  const auto make = [](const base::FilePath& path) {
    ASSERT_TRUE(base::CreateDirectoryAndGetError(path, nullptr));
    ASSERT_TRUE(base::SetPosixFilePermissions(path, 0700));
  };
  const auto refuse = [&](const char* what, auto fill) {
    SCOPED_TRACE(what);
    make(unfinished);
    // What a creation leaves would go, and must stay beside the rest.
    make(unfinished.AppendASCII(name('1')));
    ASSERT_TRUE(base::WriteFile(
        unfinished.AppendASCII(name('1')).AppendASCII(name('2')), "object"));
    fill();
    const auto before = Tree(unfinished);
    std::shared_ptr<RecordFileSystem> files;
    EXPECT_EQ(FileStatus::kIntegrity,
              RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
    EXPECT_EQ(before, Tree(unfinished));
    EXPECT_FALSE(base::PathExists(path_));
    ASSERT_TRUE(base::DeletePathRecursively(unfinished));
  };
  refuse("a file with the name of an envelope", [&] {
    ASSERT_TRUE(base::WriteFile(unfinished.AppendASCII(name('a')), "mine"));
  });
  refuse("a file called root", [&] {
    ASSERT_TRUE(base::WriteFile(unfinished.AppendASCII("root"), "mine"));
  });
  refuse("a large file with the name of an object", [&] {
    ASSERT_TRUE(base::WriteFile(
        unfinished.AppendASCII(name('1')).AppendASCII(name('3')),
        std::string(5000, 'm')));
  });
  refuse("another name in a directory", [&] {
    ASSERT_TRUE(base::WriteFile(
        unfinished.AppendASCII(name('1')).AppendASCII("letter.txt"), "mine"));
  });
  refuse("a profile with a site", [&] {
    make(unfinished.AppendASCII(name('4')));
    make(unfinished.AppendASCII(name('5')));
  });
  // The same without a stranger is what a creation leaves, also after a loss of power.
  make(unfinished);
  make(unfinished.AppendASCII(name('1')));
  ASSERT_TRUE(base::WriteFile(
      unfinished.AppendASCII(name('1')).AppendASCII(name('2')), "torn"));
  ASSERT_TRUE(base::WriteFile(unfinished.AppendASCII(name('a')),
                              std::string(4200, '\0')));
  ASSERT_TRUE(base::WriteFile(unfinished.AppendASCII(name('b')), ""));
  ASSERT_TRUE(base::WriteFile(unfinished.AppendASCII(name('c')), "ALLO"));
  std::shared_ptr<RecordFileSystem> files;
  EXPECT_EQ(FileStatus::kOk,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  EXPECT_EQ(std::set<std::string>{"profile"}, Names());
  EXPECT_EQ(FileStatus::kOk, files->Lock());
}

TEST_F(ProfileCreationTest, OnlyTheDirectoryThatWasMadeIsPublished) {
  std::shared_ptr<RecordFileSystem> files;
  const auto made = temp_.GetPath().AppendASCII("made");
  const auto unfinished = ObjectDirectory::UnfinishedPlace(path_);
  for (const bool other : {true, false}) {
    SCOPED_TRACE(other);
    ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
        [&](PublishFence fence, const base::FilePath&) {
          if (fence == PublishFence::kProfileComplete) {
            EXPECT_TRUE(base::Move(unfinished, made));
            if (other) {
              EXPECT_TRUE(base::CreateDirectoryAndGetError(unfinished, nullptr));
              EXPECT_TRUE(base::SetPosixFilePermissions(unfinished, 0700));
            }
          }
          return FileStatus::kOk;
        });
    EXPECT_EQ(FileStatus::kDenied,
              RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
    ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
    EXPECT_FALSE(files);
    EXPECT_FALSE(base::PathExists(path_));
    EXPECT_EQ(other, base::DirectoryExists(unfinished));
    EXPECT_TRUE(base::PathExists(made.AppendASCII("root")));
    ASSERT_TRUE(base::DeletePathRecursively(made));
    ASSERT_TRUE(base::DeletePathRecursively(unfinished));
  }
}

TEST_F(ProfileCreationTest, AProfileIsPublishedInTheParentItWasMadeIn) {
  std::shared_ptr<RecordFileSystem> files;
  const auto parent = temp_.GetPath().AppendASCII("parent");
  const auto moved = temp_.GetPath().AppendASCII("moved");
  ASSERT_TRUE(base::CreateDirectoryAndGetError(parent, nullptr));
  const auto place = parent.AppendASCII("profile");
  const auto unfinished = ObjectDirectory::UnfinishedPlace(place);
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [&](PublishFence fence, const base::FilePath&) {
        if (fence == PublishFence::kDirectoryMade) {
          EXPECT_TRUE(base::Move(parent, moved));
          EXPECT_TRUE(base::CreateDirectoryAndGetError(parent, nullptr));
          EXPECT_TRUE(base::CreateDirectoryAndGetError(unfinished, nullptr));
        }
        return FileStatus::kOk;
      });
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Create(place, TestProfileKey(), {}, &files));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
  EXPECT_FALSE(base::PathExists(place));
  EXPECT_TRUE(base::IsDirectoryEmpty(unfinished));
  ASSERT_EQ(FileStatus::kOk, files->Lock());
  files.reset();
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Open(moved.AppendASCII("profile"),
                                   TestProfileKey(), &files));
  EXPECT_EQ(FileStatus::kOk, files->Lock());
}

TEST_F(ProfileCreationTest, ALongNameIsAPlaceLikeAnyOther) {
  std::shared_ptr<RecordFileSystem> files;
  const auto path = temp_.GetPath().AppendASCII(std::string(255, 'p'));
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Create(path, TestProfileKey(), {}, &files));
  EXPECT_EQ(std::set<std::string>{path.BaseName().value()}, Names());
  EXPECT_EQ(FileStatus::kOk, files->Lock());
}

TEST_F(ProfileCreationTest, AFailureAfterTheMoveIsUncertainAndTheProfileOpens) {
  std::shared_ptr<RecordFileSystem> files;
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [](PublishFence fence, const base::FilePath&) {
        return fence == PublishFence::kProfileMoved ? FileStatus::kIo
                                                    : FileStatus::kOk;
      });
  EXPECT_EQ(FileStatus::kCommitUncertain,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
  ASSERT_FALSE(files);
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Open(path_, TestProfileKey(), &files));
  EXPECT_EQ(FileStatus::kOk, files->Lock());
}

TEST_F(ProfileCreationTest, AFailedCreationLeavesNothing) {
  std::shared_ptr<RecordFileSystem> files;
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [](PublishFence fence, const base::FilePath&) {
        return fence == PublishFence::kProfileComplete ? FileStatus::kIo
                                                       : FileStatus::kOk;
      });
  EXPECT_EQ(FileStatus::kIo,
            RecordFileSystem::Create(path_, TestProfileKey(), {}, &files));
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting({});
  EXPECT_TRUE(Names().empty());
}

TEST_F(RecordFileSystemTest, WholeCatalogueFenceRefusesEverySiteMutationUntilEmptyRetirement) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "value", RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("old"))));
  const GURL beta("https://beta.test/");
  RecordInfo sibling;
  ASSERT_EQ(FileStatus::kOk, fs_->ResolveRecord(beta, url::Origin::Create(beta), true, &sibling));
  const auto settings = fs_->Capability(sibling.id, StorePurpose::kSiteSettings);
  base::UnguessableToken fence, nested;
  ASSERT_EQ(FileStatus::kOk, fs_->BeginSiteDeletion(&fence));
  EXPECT_EQ(FileStatus::kBusy, fs_->BeginSiteDeletion(&nested));
  EXPECT_EQ("old", Read(file, 3));
  EXPECT_EQ(FileStatus::kBusy, file->Write(0, base::as_byte_span(std::string_view("new"))));
  EXPECT_EQ(FileStatus::kBusy, file->AppendBuffered(base::as_byte_span(std::string_view("new"))));
  EXPECT_EQ(FileStatus::kBusy, file->SetLength(0));
  EXPECT_EQ(FileStatus::kBusy, file->Sync());
  EXPECT_EQ(FileStatus::kBusy, fs_->CreateDirectory(cap_, kPurpose, "blocked"));
  EXPECT_EQ(FileStatus::kBusy, fs_->Rename(cap_, kPurpose, "value", "renamed"));
  EXPECT_EQ(FileStatus::kBusy, fs_->Remove(cap_, kPurpose, "value"));
  EXPECT_EQ(FileStatus::kBusy, fs_->SetRecordMetadata(record_.id, {}));
  EXPECT_EQ(FileStatus::kBusy, fs_->RecordVisit(record_.id, 1234));
  EXPECT_EQ(FileStatus::kBusy, fs_->ClampFutureRecordTimes(1234));
  RecordInfo refused;
  const GURL fresh("https://fresh.test/");
  EXPECT_EQ(FileStatus::kBusy, fs_->ResolveRecord(fresh, url::Origin::Create(fresh), true, &refused));
  const std::string replacement = "retained-settings";
  const SettingsReplacement write{settings, StorePurpose::kSiteSettings, "prefs", base::as_byte_span(replacement)};
  EXPECT_EQ(FileStatus::kBusy, fs_->ReplaceSettings(base::span_from_ref(write)));
  const auto private_cap = fs_->ProfileCapability(StorePurpose::kProfileSettings);
  std::shared_ptr<RecordFile> private_file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(private_cap, StorePurpose::kProfileSettings,
      "profile-value", RecordOpen::kCreate, &private_file));
  ASSERT_EQ(FileStatus::kOk, private_file->Write(0, base::as_byte_span(replacement)));
  ASSERT_EQ(FileStatus::kOk, private_file->Close());
  base::UnguessableToken first, second;
  ASSERT_EQ(FileStatus::kOk, fs_->RetireRecordWithSettings(record_.id, base::span_from_ref(write), &first));
  EXPECT_FALSE(cap_.active());
  ASSERT_EQ(FileStatus::kOk, fs_->RetireRecordWithSettings(sibling.id, {}, &second));
  EXPECT_EQ(FileStatus::kBusy, fs_->EndSiteDeletion(fence));
  RecordDeletion deleted;
  ASSERT_EQ(FileStatus::kOk, fs_->FinishRecordDeletion(first, &deleted));
  ASSERT_EQ(FileStatus::kOk, fs_->FinishRecordDeletion(second, &deleted));
  ASSERT_EQ(FileStatus::kOk, fs_->EndSiteDeletion(fence));
  ASSERT_EQ(FileStatus::kOk, fs_->ResolveRecord(fresh, url::Origin::Create(fresh), true, &refused));
  EXPECT_NE(record_.generation, refused.generation);
  EXPECT_EQ(FileStatus::kDenied, fs_->EndSiteDeletion(fence));
}

TEST_F(RecordFileSystemTest, TheMainThreadsQuestionsNeverWaitForTheDisk) {
  // The publication stands still until every question has its answer. One that
  // queued behind it would never get there, so the publication gives up.
  std::mutex mutex;
  std::condition_variable changed;
  bool publishing = false;
  bool written = false;
  bool answered = false;
  bool in_time = false;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootSynced) {
      std::unique_lock lock(mutex);
      publishing = true;
      changed.notify_all();
      in_time = changed.wait_for(lock, std::chrono::seconds(20),
                                 [&] { return answered; });
    }
    return FileStatus::kOk;
  });
  RecordInfo other;
  std::thread writer([&] {
    Resolve("https://example.com/", true, &other);
    std::lock_guard lock(mutex);
    written = true;
    changed.notify_all();
  });
  {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return publishing || written; });
    // Without a publication there is nothing to wait behind.
    EXPECT_TRUE(publishing);
  }
  EXPECT_TRUE(fs_->unlocked());
  EXPECT_EQ(FileStatus::kOk, fs_->failure());
  EXPECT_TRUE(fs_->ProfileCapability(StorePurpose::kProfileSettings).active());
  EXPECT_FALSE(fs_->ProfileCapability(StorePurpose::kIndexedDb).active());
  EXPECT_FALSE(fs_->profile_id().is_empty());
  fs_->SetFailureObserver([](FileStatus) {});
  {
    std::lock_guard lock(mutex);
    answered = true;
  }
  changed.notify_all();
  writer.join();
  fs_->SetFaultForTesting({});
  EXPECT_TRUE(in_time);

  // What they answer changes with the files.
  const auto profile = fs_->ProfileCapability(StorePurpose::kProfileSettings);
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_FALSE(profile.active());
  EXPECT_FALSE(fs_->ProfileCapability(StorePurpose::kProfileSettings).active());
}

TEST_F(RecordFileSystemTest, RecordSizeIsTheLengthOfItsFiles) {
  const auto size = [&](base::UnguessableToken id) {
    uint64_t bytes = 1;
    EXPECT_EQ(FileStatus::kOk, fs_->RecordSize(id, &bytes));
    return bytes;
  };
  EXPECT_EQ(0u, size(record_.id));
  ASSERT_EQ(FileStatus::kOk, fs_->CreateDirectory(cap_, kPurpose, "folder"));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "folder/value", RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string(5000, 'x'))));
  EXPECT_EQ(5000u, size(record_.id));
  ASSERT_EQ(FileStatus::kOk, file->AppendBuffered(base::as_byte_span(std::string_view("tail"))));
  EXPECT_EQ(5004u, size(record_.id));
  RecordInfo other;
  Resolve("https://beta.test/", true, &other);
  EXPECT_EQ(0u, size(other.id));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  file.reset();
  Reopen();
  EXPECT_EQ(5004u, size(record_.id));
  uint64_t bytes = 1;
  EXPECT_EQ(FileStatus::kNotFound, fs_->RecordSize(base::UnguessableToken::Create(), &bytes));
  EXPECT_EQ(0u, bytes);
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_EQ(FileStatus::kDenied, fs_->RecordSize(record_.id, &bytes));
}

TEST_F(RecordFileSystemTest, NativeNamespaceAndDurableCloseRoundTrip) {
  ASSERT_EQ(FileStatus::kOk,
            fs_->CreateDirectory(cap_, kPurpose, "db/journals", true));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk,
            fs_->OpenFile(cap_, kPurpose, "db/native-secret.sqlite",
                            RecordOpen::kCreate, &file));
  const std::string marker = "encrypted-native-file-marker-321";
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(marker)));
  RecordFileInfo before;
  ASSERT_EQ(FileStatus::kOk, file->GetInfo(&before));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  EXPECT_TRUE(file->KeysClearedForTesting());
  Reopen();
  ASSERT_EQ(FileStatus::kOk,
            fs_->OpenFile(cap_, kPurpose, "db/native-secret.sqlite",
                            RecordOpen::kOpen, &file));
  EXPECT_EQ(marker, Read(file, 100));
  RecordFileInfo after;
  ASSERT_EQ(FileStatus::kOk, file->GetInfo(&after));
  EXPECT_EQ(before.identity, after.identity);
  EXPECT_EQ(before.modified_us, after.modified_us);
  EXPECT_EQ(marker.size(), after.length);
  std::vector<RecordDirectoryEntry> entries;
  ASSERT_EQ(FileStatus::kOk, fs_->List(cap_, kPurpose, "db", &entries));
  ASSERT_EQ(2u, entries.size());
  EXPECT_EQ(FileStatus::kNotEmpty, fs_->Remove(cap_, kPurpose, "db"));
  EXPECT_EQ(FileStatus::kInvalid,
            fs_->OpenFile(cap_, kPurpose, "../native.sqlite", RecordOpen::kOpen,
                            &file));
}

TEST_F(RecordFileSystemTest, FailedPublicationCannotReplayNativeNamespaceMutations) {
  constexpr std::string_view marker = "acknowledged-before-publication-failure";
  std::shared_ptr<RecordFile> original;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "original", RecordOpen::kCreate, &original));
  ASSERT_EQ(FileStatus::kOk, original->Write(0, base::as_byte_span(marker)));
  ASSERT_EQ(FileStatus::kOk, original->Close());
  original.reset();
  for (int operation = 0; operation < 7; ++operation) {
    SCOPED_TRACE(operation);
    std::shared_ptr<RecordFile> pending;
    if (operation == 6) {
      ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "original", RecordOpen::kOpen, &pending));
      ASSERT_EQ(FileStatus::kOk, pending->Write(0, base::as_byte_span(std::string_view("unacknowledged"))));
    }
    fs_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
      return fence == PublishFence::kRootWritten ? FileStatus::kIo : FileStatus::kOk;
    });
    FileStatus status = FileStatus::kInvalid;
    switch (operation) {
      case 0: status = fs_->Remove(cap_, kPurpose, "original"); break;
      case 1: status = fs_->Rename(cap_, kPurpose, "original", "moved"); break;
      case 2: status = fs_->CreateDirectory(cap_, kPurpose, "new-directory"); break;
      case 3: status = fs_->OpenFile(cap_, kPurpose, "new-file", RecordOpen::kCreate, &pending); break;
      case 4: status = fs_->OpenFile(cap_, kPurpose, "original", RecordOpen::kCreateOrTruncate, &pending); break;
      case 5: status = fs_->SetRecordMetadata(record_.id, base::as_byte_span(std::string_view("rejected"))); break;
      case 6: status = pending->Sync(); break;
    }
    EXPECT_EQ(FileStatus::kIo, status);
    EXPECT_FALSE(fs_->unlocked());
    EXPECT_TRUE(fs_->KeysClearedForTesting());
    fs_->SetFaultForTesting({});
    EXPECT_EQ(FileStatus::kIo, fs_->Sync());
    if (pending) EXPECT_EQ(FileStatus::kIo, pending->Close());
    pending.reset();
    EXPECT_EQ(FileStatus::kIo, fs_->Lock());
    fs_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
    Resolve("https://wikipedia.org/", false, &record_);
    cap_ = fs_->Capability(record_.id, kPurpose);
    EXPECT_TRUE(record_.metadata.empty());
    ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "original", RecordOpen::kOpen, &original));
    EXPECT_EQ(marker, Read(original, 100));
    ASSERT_EQ(FileStatus::kOk, original->Close());
    original.reset();
    for (const auto* name : {"moved", "new-directory", "new-file"}) {
      RecordFileInfo info;
      EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, name, &info));
    }
  }
}

TEST_F(RecordFileSystemTest, RenameReplaceUnlinkPreserveOpenIdentity) {
  std::shared_ptr<RecordFile> old;
  std::shared_ptr<RecordFile> fresh;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "CURRENT",
                                           RecordOpen::kCreate, &old));
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "CURRENT.tmp",
                                           RecordOpen::kCreate, &fresh));
  ASSERT_EQ(FileStatus::kOk,
            old->Write(0, base::as_byte_span(std::string_view("old"))));
  ASSERT_EQ(FileStatus::kOk,
            fresh->Write(0, base::as_byte_span(std::string_view("new"))));
  RecordFileInfo identity;
  ASSERT_EQ(FileStatus::kOk, fresh->GetInfo(&identity));
  ASSERT_EQ(FileStatus::kOk,
            fs_->Rename(cap_, kPurpose, "CURRENT.tmp", "CURRENT"));
  EXPECT_EQ("old", Read(old, 10));
  EXPECT_EQ("new", Read(fresh, 10));
  std::shared_ptr<RecordFile> named;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "CURRENT",
                                           RecordOpen::kOpen, &named));
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, named->GetInfo(&info));
  EXPECT_EQ(identity.identity, info.identity);
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "CURRENT"));
  ASSERT_EQ(FileStatus::kOk,
            fresh->Write(0, base::as_byte_span(std::string_view("detached"))));
  ASSERT_EQ(FileStatus::kOk, fresh->Close());
  EXPECT_EQ("detached", Read(named, 100));
  ASSERT_EQ(FileStatus::kOk, named->Close());
  EXPECT_TRUE(named->KeysClearedForTesting());
  Reopen();
  EXPECT_EQ(FileStatus::kNotFound,
            fs_->OpenFile(cap_, kPurpose, "CURRENT", RecordOpen::kOpen, &named));
  EXPECT_EQ(FileStatus::kNotFound,
            fs_->OpenFile(cap_, kPurpose, "CURRENT.tmp", RecordOpen::kOpen,
                            &named));
}

TEST_F(RecordFileSystemTest, DirectoryRenameKeepsChildrenAndRejectsCycles) {
  ASSERT_EQ(FileStatus::kOk,
            fs_->CreateDirectory(cap_, kPurpose, "a/b/c", true));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "a/b/c/value",
                                           RecordOpen::kCreate, &file));
  EXPECT_EQ(FileStatus::kInvalid,
            fs_->Rename(cap_, kPurpose, "a", "a/b/c/nested"));
  ASSERT_EQ(FileStatus::kOk, fs_->Rename(cap_, kPurpose, "a/b", "renamed"));
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("inside"))));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  Reopen();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "renamed/c/value",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ("inside", Read(file, 100));
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "renamed", true));
  EXPECT_EQ("inside", Read(file, 100));
  Reopen();
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, "renamed", &info));
}

TEST_F(RecordFileSystemTest, ConcurrentHandlesShareOneLogicalRevision) {
  std::shared_ptr<RecordFile> first;
  std::shared_ptr<RecordFile> second;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "shared",
                                           RecordOpen::kCreate, &first));
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "shared",
                                           RecordOpen::kOpen, &second));
  std::atomic<int> failures{0};
  auto write = [&](const std::shared_ptr<RecordFile>& file, size_t parity) {
    for (size_t i = parity; i < 20; i += 2) {
      const std::vector<uint8_t> bytes(4096, i + 1);
      if (file->Write(i * 4096, bytes) != FileStatus::kOk) {
        ++failures;
      }
    }
  };
  std::thread a(write, first, 0);
  std::thread b(write, second, 1);
  a.join();
  b.join();
  EXPECT_EQ(0, failures.load());
  ASSERT_EQ(FileStatus::kOk, second->Sync());
  Reopen();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "shared",
                                           RecordOpen::kOpen, &first));
  for (size_t i = 0; i < 20; ++i) {
    EXPECT_EQ(std::string(4096, i + 1), Read(first, 4096, i * 4096));
  }
}

TEST_F(RecordFileSystemTest, SharedReservedPendingExclusiveLocks) {
  std::shared_ptr<RecordFile> first;
  std::shared_ptr<RecordFile> second;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "LOCK",
                                           RecordOpen::kCreate, &first));
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "LOCK",
                                           RecordOpen::kOpen, &second));
  ASSERT_EQ(FileStatus::kOk, first->Lock(RecordFileLock::kShared));
  ASSERT_EQ(FileStatus::kOk, second->Lock(RecordFileLock::kShared));
  ASSERT_EQ(FileStatus::kOk, first->Lock(RecordFileLock::kReserved));
  EXPECT_EQ(FileStatus::kBusy, second->Lock(RecordFileLock::kReserved));
  bool reserved = false;
  ASSERT_EQ(FileStatus::kOk, second->HasReservedLock(&reserved));
  EXPECT_TRUE(reserved);
  EXPECT_EQ(FileStatus::kBusy, first->Lock(RecordFileLock::kExclusive));
  ASSERT_EQ(FileStatus::kOk, second->Unlock());
  EXPECT_EQ(FileStatus::kBusy, second->Lock(RecordFileLock::kShared));
  ASSERT_EQ(FileStatus::kOk, first->Lock(RecordFileLock::kExclusive));
  ASSERT_EQ(FileStatus::kOk, first->Close());
  ASSERT_EQ(FileStatus::kOk, second->Lock(RecordFileLock::kExclusive));
}

TEST_F(RecordFileSystemTest, CataloguePrunedBeforeTeardownAndDataUnlink) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "secret",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("private"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  base::FilePath key_page;
  ASSERT_EQ(FileStatus::kOk,
            fs_->RecordKeyEnvelopePathForTesting(record_.id, &key_page));
  ASSERT_TRUE(base::PathExists(key_page));
  bool called = false;
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(record_.id, [&] {
    called = true;
    EXPECT_FALSE(cap_.active());
    EXPECT_TRUE(file->KeysClearedForTesting());
    EXPECT_FALSE(base::PathExists(key_page));
    // Only the profile-private catalogue leaf remains. It contains no wrapped
    // site key; retaining that live leaf is not retaining deleted-key history.
    base::FileEnumerator pages(key_page.DirName(), false,
                               base::FileEnumerator::FILES);
    size_t count_pages = 0;
    while (!pages.Next().empty()) {
      ++count_pages;
    }
    EXPECT_EQ(1u, count_pages);
    EXPECT_TRUE(base::DirectoryExists(record_path));
    std::vector<RecordInfo> records;
    EXPECT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
    EXPECT_TRUE(records.empty());
    size_t count;
    std::vector<uint8_t> bytes(10);
    EXPECT_EQ(FileStatus::kDenied, file->Read(0, bytes, &count));
    const GURL url("https://wikipedia.org/");
    RecordInfo replacement;
    EXPECT_EQ(FileStatus::kBusy,
              fs_->ResolveRecord(url, url::Origin::Create(url), true,
                                   &replacement));
  }, &deletion));
  EXPECT_TRUE(called);
  EXPECT_EQ(RecordDeletion::kDeleted, deletion);
  EXPECT_FALSE(base::DirectoryExists(record_path));
  const auto generation = record_.generation;
  Resolve("https://wikipedia.org/", true, &record_);
  EXPECT_NE(generation, record_.generation);
  const auto replacement_cap = fs_->Capability(record_.id, kPurpose);
  std::shared_ptr<RecordFile> replacement;
  EXPECT_EQ(FileStatus::kNotFound, fs_->OpenFile(replacement_cap, kPurpose,
      "secret", RecordOpen::kOpen, &replacement));
}

TEST_F(RecordFileSystemTest, DeleteDuringPendingWriteCannotResurrectGeneration) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "pending",
                                           RecordOpen::kCreate, &file));
  std::mutex mutex;
  std::condition_variable changed;
  bool pending = false;
  bool release = false;
  // Write each object as it is sealed, so the write itself is what waits.
  fs_->SetStagingLimitForTesting(0);
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    std::unique_lock lock(mutex);
    if (fence == PublishFence::kObjectWritten && !pending) {
      pending = true;
      changed.notify_all();
      changed.wait(lock, [&] { return release; });
    }
    return FileStatus::kOk;
  });
  std::atomic<int> write_result{-1};
  std::atomic<int> delete_result{-1};
  std::atomic<bool> deleting{false};
  std::thread writer([&] {
    write_result = static_cast<int>(file->Write(0,
        base::as_byte_span(std::string_view("pending-private-bytes"))));
  });
  {
    std::unique_lock lock(mutex);
    changed.wait(lock, [&] { return pending; });
  }
  std::thread deleter([&] {
    deleting = true;
    RecordDeletion result;
    delete_result = static_cast<int>(fs_->DeleteRecord(record_.id, {}, &result));
  });
  while (!deleting.load()) {
    std::this_thread::yield();
  }
  {
    std::lock_guard lock(mutex);
    release = true;
    changed.notify_all();
  }
  writer.join();
  deleter.join();
  fs_->SetFaultForTesting({});
  EXPECT_EQ(static_cast<int>(FileStatus::kOk), write_result.load());
  EXPECT_EQ(static_cast<int>(FileStatus::kOk), delete_result.load());
  EXPECT_EQ(FileStatus::kDenied,
            file->Write(0, base::as_byte_span(std::string_view("too-late"))));
  EXPECT_TRUE(file->KeysClearedForTesting());
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
}

TEST_F(RecordFileSystemTest, LockWipesRetainedHandlesAndRefusesAllOperations) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "live",
                                           RecordOpen::kCreate, &file));
  ASSERT_FALSE(file->KeysClearedForTesting());
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_TRUE(file->KeysClearedForTesting());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
  EXPECT_FALSE(cap_.active());
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_EQ(FileStatus::kDenied, file->SetLength(17));
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kDenied, fs_->Stat(cap_, kPurpose, "live", &info));
  std::vector<RecordInfo> records;
  EXPECT_EQ(FileStatus::kDenied, fs_->ListRecords(&records));
}

TEST_F(RecordFileSystemTest, PurposeAndProfileCapabilitiesCannotBeSubstituted) {
  std::shared_ptr<RecordFile> file;
  EXPECT_EQ(FileStatus::kDenied,
            fs_->OpenFile(cap_, StorePurpose::kCookies, "db",
                            RecordOpen::kCreate, &file));
  RecordCapabilityIssuer foreign(base::UnguessableToken::Create(), record_.id,
                                  record_.generation, StorageMode::kEncrypted);
  EXPECT_EQ(FileStatus::kDenied,
            fs_->OpenFile(foreign.Issue(kPurpose), kPurpose, "db",
                            RecordOpen::kCreate, &file));
  const auto cookie_cap = fs_->Capability(record_.id, StorePurpose::kCookies);
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cookie_cap, StorePurpose::kCookies,
      "db", RecordOpen::kCreate, &file));
  EXPECT_EQ(FileStatus::kNotFound,
            fs_->OpenFile(cap_, kPurpose, "db", RecordOpen::kOpen, &file));
}

TEST_F(RecordFileSystemTest, AllNamesMetadataAndDataRemainCiphertext) {
  const std::string name = "private-native-name.sqlite";
  const std::string marker = "PRIVATE_RECORD_DATA_7a9876589252";
  const std::string metadata = "PRIVATE_RECORD_METADATA_21e28ccfe";
  ASSERT_EQ(FileStatus::kOk,
            fs_->SetRecordMetadata(record_.id, base::as_byte_span(metadata)));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, name,
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(marker)));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_NE(ObjectName(Digest(base::as_byte_span(record_.domain))),
            ObjectName(record_.directory));
  for (const auto& [path, bytes] : PhysicalFiles()) {
    for (const auto& text : {name, marker, metadata, record_.domain}) {
      EXPECT_EQ(std::string::npos, path.value().find(text));
      const std::string body(bytes.begin(), bytes.end());
      EXPECT_EQ(std::string::npos, body.find(text));
    }
  }
  Reopen();
  EXPECT_EQ(metadata,
            std::string(record_.metadata.begin(), record_.metadata.end()));
}

TEST_F(RecordFileSystemTest, PartialRootReplayIsNotAnEmptyProfileFallback) {
  const auto old = base::ReadFileToBytes(path_.AppendASCII("root"));
  ASSERT_TRUE(old);
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "new-file",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  ASSERT_TRUE(base::WriteFile(path_.AppendASCII("root"), *old));
  EXPECT_EQ(FileStatus::kIntegrity,
            RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  EXPECT_FALSE(fs_);
}

TEST_F(RecordFileSystemTest, MissingCurrentRecordObjectsAreDamageAndNoEmptyRecord) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "missing",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("current"))));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  base::FileEnumerator objects(record_path, false, base::FileEnumerator::FILES);
  for (auto path = objects.Next(); !path.empty(); path = objects.Next()) {
    ASSERT_TRUE(base::DeleteFile(path));
  }
  ASSERT_EQ(FileStatus::kOk,
            RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  Resolve("https://en.wikipedia.org/", true, &record_);
  EXPECT_TRUE(record_.damaged);
  cap_ = fs_->Capability(record_.id, kPurpose);
  EXPECT_EQ(FileStatus::kIntegrity, fs_->OpenFile(cap_, kPurpose, "missing",
                                                  RecordOpen::kOpenOrCreate, &file));
}

TEST_F(RecordFileSystemTest, AfterRenameFailureQuarantinesUntilReopen) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "uncertain",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("committed"))));
  fs_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootRenamed ? FileStatus::kIo : FileStatus::kOk;
  });
  EXPECT_EQ(FileStatus::kCommitUncertain, file->Sync());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
  EXPECT_TRUE(file->KeysClearedForTesting());
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_EQ(FileStatus::kCommitUncertain, file->SetLength(0));
  fs_->SetFaultForTesting({});
  EXPECT_EQ(FileStatus::kCommitUncertain, fs_->Lock());
  fs_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  Resolve("https://wikipedia.org/", false, &record_);
  cap_ = fs_->Capability(record_.id, kPurpose);
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "uncertain",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ("committed", Read(file, 100));
}

TEST_F(RecordFileSystemTest, CowCollectionIsBoundedAndKeepsDetachedHandles) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "rewrite",
                                           RecordOpen::kCreate, &file));
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  const auto count_objects = [&] {
    size_t count = 0;
    base::FileEnumerator files(record_path, false, base::FileEnumerator::FILES);
    while (!files.Next().empty()) {
      ++count;
    }
    return count;
  };
  for (int iteration = 0; iteration < 20; ++iteration) {
    const std::string marker(100, 'a' + iteration);
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(marker)));
    ASSERT_EQ(FileStatus::kOk, file->Sync());
    EXPECT_EQ(3u, count_objects());
  }
  std::shared_ptr<RecordFile> detached;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "detached",
                                           RecordOpen::kCreate, &detached));
  const std::string marker = "detached-live-object";
  ASSERT_EQ(FileStatus::kOk, detached->Write(0, base::as_byte_span(marker)));
  ASSERT_EQ(FileStatus::kOk, detached->Sync());
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "detached"));
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  EXPECT_EQ(marker, Read(detached, 100));
  EXPECT_GT(count_objects(), 3u);
  ASSERT_EQ(FileStatus::kOk, detached->Close());
  EXPECT_TRUE(detached->KeysClearedForTesting());
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  EXPECT_EQ(3u, count_objects());
}

TEST_F(RecordFileSystemTest, DeletedFilesPendingAreRetriedAtUnlock) {
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "pending-delete",
                                           RecordOpen::kCreate, &file));
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    return fence == PublishFence::kObsoleteObjectsUnlinked && path == record_path
               ? FileStatus::kIo : FileStatus::kOk;
  });
  RecordDeletion deletion = RecordDeletion::kDeleted;
  bool called = false;
  ASSERT_EQ(FileStatus::kOk,
            fs_->DeleteRecord(record_.id, [&] { called = true; }, &deletion));
  EXPECT_TRUE(called);
  EXPECT_EQ(RecordDeletion::kDeletedFilesPending, deletion);
  EXPECT_TRUE(base::DirectoryExists(record_path));
  EXPECT_FALSE(cap_.active());
  fs_->SetFaultForTesting({});
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
  EXPECT_FALSE(base::DirectoryExists(record_path));
}

TEST_F(RecordFileSystemTest, KeyRetirementFailureCannotAcknowledgeDeletion) {
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "key-retirement",
                                           RecordOpen::kCreate, &file));
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    return fence == PublishFence::kObsoleteObjectsUnlinked && path != record_path
               ? FileStatus::kIo : FileStatus::kOk;
  });
  RecordDeletion deletion;
  bool called = false;
  EXPECT_EQ(FileStatus::kCommitUncertain,
            fs_->DeleteRecord(record_.id, [&] { called = true; }, &deletion));
  EXPECT_FALSE(called);
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
  EXPECT_TRUE(file->KeysClearedForTesting());
  EXPECT_TRUE(base::DirectoryExists(record_path));
  fs_->SetFaultForTesting({});
  EXPECT_EQ(FileStatus::kCommitUncertain, fs_->Lock());
  fs_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
  EXPECT_FALSE(base::DirectoryExists(record_path));
}

TEST_F(RecordFileSystemTest, CompleteSnapshotRestoreIsTheDocumentedBoundary) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "snapshot",
                                           RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("original"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  const auto snapshot = PhysicalFiles();
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("modified"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  for (const auto& [path, bytes] : snapshot) {
    ASSERT_TRUE(base::WriteFile(path, bytes));
  }
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
  Resolve("https://wikipedia.org/", false, &record_);
  cap_ = fs_->Capability(record_.id, kPurpose);
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "snapshot",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ("original", Read(file, 100));
}

TEST_F(RecordFileSystemTest, TornPhysicalWriteRetriesWithoutReusingItsObject) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "torn",
                                           RecordOpen::kCreate, &file));
  base::FilePath torn;
  // Write each object as it is sealed, so the fault hits this very write.
  fs_->SetStagingLimitForTesting(0);
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    if (fence == PublishFence::kObjectWritten && torn.empty()) {
      torn = path;
      base::File physical(path, base::File::FLAG_OPEN | base::File::FLAG_WRITE);
      EXPECT_TRUE(physical.SetLength(37));
      return FileStatus::kIo;
    }
    return FileStatus::kOk;
  });
  const std::string marker = "retried-authenticated-data";
  EXPECT_EQ(FileStatus::kIo, file->Write(0, base::as_byte_span(marker)));
  ASSERT_FALSE(torn.empty());
  fs_->SetFaultForTesting({});
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(marker)));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_FALSE(base::PathExists(torn));
  Reopen();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "torn",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ(marker, Read(file, 100));
}

TEST_F(RecordFileSystemTest, ReplayedDataCannotBeReadOrSilentlyRazed) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "replayed",
                                           RecordOpen::kCreate, &file));
  base::FilePath extent;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    if (fence == PublishFence::kObjectWritten && extent.empty()) {
      extent = path;
    }
    return FileStatus::kOk;
  });
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("old-value"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  const auto old = base::ReadFileToBytes(extent);
  ASSERT_TRUE(old);
  extent.clear();
  ASSERT_EQ(FileStatus::kOk,
            file->Write(0, base::as_byte_span(std::string_view("new-value"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  ASSERT_TRUE(base::WriteFile(extent, *old));
  std::vector<uint8_t> bytes(100, 0xff);
  size_t read = 99;
  EXPECT_EQ(FileStatus::kIntegrity, file->Read(0, bytes, &read));
  EXPECT_EQ(0u, read);
  EXPECT_TRUE(std::ranges::all_of(bytes, [](auto byte) { return byte == 0; }));
  EXPECT_EQ(FileStatus::kIntegrity, file->SetLength(0));
  EXPECT_EQ(FileStatus::kIntegrity,
            file->Write(0, base::as_byte_span(std::string_view("overwrite"))));
  // Of this site only. The profile stays open.
  EXPECT_TRUE(file->KeysClearedForTesting());
  EXPECT_TRUE(fs_->unlocked());
  Resolve("http://ru.wikipedia.org/", false, &record_);
  EXPECT_TRUE(record_.damaged);
}

TEST_F(RecordFileSystemTest, TruncateExtendZeroTailSurvivesCatalogueReopen) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "length",
                                           RecordOpen::kCreate, &file));
  const std::string original(12000, 'S');
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(original)));
  ASSERT_EQ(FileStatus::kOk, file->SetLength(4017));
  ASSERT_EQ(FileStatus::kOk, file->SetLength(original.size()));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  Reopen();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "length",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ(std::string(4017, 'S') + std::string(original.size() - 4017, '\0'),
            Read(file, original.size()));
}

TEST_F(RecordFileSystemTest, RecordsPublicationCostWithoutAnAcceptanceBudget) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "publication-cost",
                                           RecordOpen::kCreate, &file));
  const auto record_path = path_.AppendASCII(ObjectName(record_.directory));
  size_t records = 1;
  for (size_t population : {1u, 8u, 32u}) {
    while (records < population) {
      RecordInfo other;
      Resolve("https://r" + std::to_string(records++) + ".example/", true,
              &other);
    }
    int64_t elapsed_us = 0;
    size_t catalogue_writes = 0;
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
      if (fence == PublishFence::kObjectWritten && path.DirName() != record_path) {
        ++catalogue_writes;
      }
      return FileStatus::kOk;
    });
    for (int sample = 0; sample < 5; ++sample) {
      ASSERT_EQ(FileStatus::kOk,
                file->Write(0, base::as_byte_span(std::string_view("x"))));
      const auto start = std::chrono::steady_clock::now();
      ASSERT_EQ(FileStatus::kOk, file->Sync());
      elapsed_us += std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - start).count();
    }
    fs_->SetFaultForTesting({});
    // Search-path copies are bounded by the format's 256 branch bits plus
    // the replaced leaf, independent of profile population. No speed threshold.
    EXPECT_LE(catalogue_writes, 5u * 257u);
    RecordProperty("mean_sync_" + std::to_string(population) + "_records_us",
                   std::to_string(elapsed_us / 5));
    RecordProperty("catalogue_pages_" + std::to_string(population) + "_records",
                   std::to_string(catalogue_writes));
  }
}

TEST_F(RecordFileSystemTest, ReplacingOutputHandleClosesOutsideCommitBarrier) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "first",
                                           RecordOpen::kCreate, &file));
  const std::string marker = "first-handle-close-must-publish";
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(marker)));
  // Assignment drops the sole old handle. Its destructor closes/commits through
  // the same coordinator, so it must execute after OpenFile releases the mutex.
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "second",
                                           RecordOpen::kCreate, &file));
  Reopen();
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "first",
                                           RecordOpen::kOpen, &file));
  EXPECT_EQ(marker, Read(file, 100));
}

TEST_F(RecordFileSystemTest, HeapSizedNamesResolveBeforeReplacingTheirInputs) {
  const std::string directory(60, 'd');
  const std::string filename(80, 'f');
  const std::string moved(90, 'm');
  ASSERT_EQ(FileStatus::kOk, fs_->CreateDirectory(cap_, kPurpose, directory));
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, directory + "/" + filename,
      RecordOpen::kCreate, &file));
  const std::string value = "long-name-data";
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(value)));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, fs_->Stat(cap_, kPurpose, directory + "/" + filename, &info));
  std::vector<RecordDirectoryEntry> entries;
  ASSERT_EQ(FileStatus::kOk, fs_->List(cap_, kPurpose, directory, &entries));
  ASSERT_EQ(1u, entries.size());
  EXPECT_EQ(filename, entries[0].name);
  ASSERT_EQ(FileStatus::kOk, fs_->Rename(cap_, kPurpose, directory + "/" + filename,
      directory + "/" + moved));
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, directory + "/" + moved));
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, directory));
  Reopen();
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, directory, &info));
}

TEST_F(RecordFileSystemTest, RemembersTheErrorThatClosedItAlsoAfterALock) {
  EXPECT_EQ(FileStatus::kOk, fs_->failure());
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "lost", RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("lost"))));
  fs_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  const auto failure = file->Sync();
  ASSERT_NE(FileStatus::kOk, failure); ASSERT_FALSE(fs_->unlocked());
  EXPECT_EQ(failure, fs_->failure());
  fs_->Lock();
  EXPECT_EQ(failure, fs_->failure());
}
TEST_F(RecordFileSystemTest, TellsItsOwnerOnceOfTheErrorThatClosedIt) {
  std::vector<FileStatus> told;
  const auto observer = [&](FileStatus status) { told.push_back(status); };
  fs_->SetFailureObserver(observer);
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "lost", RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("lost"))));
  EXPECT_TRUE(told.empty());
  fs_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  const auto failure = file->Sync();
  ASSERT_NE(FileStatus::kOk, failure);
  fs_->Sync();
  fs_->Lock();
  EXPECT_EQ(std::vector<FileStatus>{failure}, told);
  // An owner that comes later hears of it as well.
  fs_->SetFailureObserver(observer);
  EXPECT_EQ(std::vector<FileStatus>(2, failure), told);
}
// A deletion cannot tell what a failed publication left on disk, so its error is
// another one than that of the publication. Everybody hears the same one.
TEST_F(RecordFileSystemTest, GivesOneReasonForClosingToEverybody) {
  std::vector<FileStatus> told;
  fs_->SetFailureObserver([&](FileStatus status) { told.push_back(status); });
  fs_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootWritten ? FileStatus::kIo : FileStatus::kOk;
  });
  RecordDeletion deleted;
  const auto status = fs_->DeleteRecord(record_.id, [] {}, &deleted);
  EXPECT_EQ(FileStatus::kCommitUncertain, status);
  EXPECT_EQ(std::vector<FileStatus>{status}, told);
  EXPECT_EQ(status, fs_->failure());
  EXPECT_EQ(status, fs_->Lock());
}
// A process that has used up its descriptors knows nothing about the files.
TEST_F(RecordFileSystemTest, AShortageOfDescriptorsClosesNothing) {
  std::shared_ptr<RecordFile> file;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap_, kPurpose, "kept", RecordOpen::kCreate, &file));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string_view("kept"))));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  int reads = 0;
  fs_->SetReadFaultForTesting([&](const base::FilePath&) { return ++reads % 3 ? EMFILE : 0; });
  EXPECT_EQ("kept", Read(file, 4));
  EXPECT_EQ(FileStatus::kOk, file->Write(2, base::as_byte_span(std::string_view("ep"))));
  EXPECT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_GT(reads, 3);
  EXPECT_EQ(FileStatus::kOk, fs_->failure());
  // A lock does not wait. Whoever does hears that the files are being closed.
  fs_->SetReadFaultForTesting([&](const base::FilePath&) { return EMFILE; });
  std::vector<uint8_t> bytes(4);
  size_t read = 0;
  FileStatus answer = FileStatus::kOk;
  std::thread reader([&] { answer = file->Read(0, bytes, &read); });
  EXPECT_EQ(FileStatus::kOk, fs_->Lock());
  reader.join();
  EXPECT_EQ(FileStatus::kDenied, answer);
  EXPECT_EQ(FileStatus::kOk, fs_->failure());
}
TEST_F(RecordFileSystemTest, AnUnlockWithoutDescriptorsCanBeRepeated) {
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  fs_.reset();
  rlimit limit;
  ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &limit));
  const int next = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(next, 0);
  close(next);
  // One for the profile and none for what is in it.
  rlimit one = limit;
  one.rlim_cur = next + 1;
  ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &one));
  const auto refused = RecordFileSystem::Open(path_, TestProfileKey(), &fs_);
  ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &limit));
  EXPECT_EQ(FileStatus::kTryAgain, refused);
  EXPECT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestProfileKey(), &fs_));
}
TEST_F(RecordFileSystemTest, ALockIsNoFailure) {
  bool told = false;
  fs_->SetFailureObserver([&](FileStatus) { told = true; });
  ASSERT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_EQ(FileStatus::kOk, fs_->failure());
  EXPECT_FALSE(told);
}
}  // namespace

MULTIPROCESS_TEST_MAIN(AlloyProfileCreationChild) {
  const auto* command = base::CommandLine::ForCurrentProcess();
  // One count for all directories: each keeps its own copy of the function.
  static int left = 0;
  if (!base::StringToInt(command->GetSwitchValueASCII("last-step"), &left)) {
    return 1;
  }
  ObjectDirectory::SetFaultOfNewDirectoriesForTesting(
      [](PublishFence, const base::FilePath&) {
        if (--left == 0) {
          _exit(9);
        }
        return FileStatus::kOk;
      });
  std::shared_ptr<RecordFileSystem> files;
  // Nothing is written after the creation, not even at the end.
  _exit(RecordFileSystem::Create(command->GetSwitchValuePath("profile-path"),
                                 TestProfileKey(), {}, &files) == FileStatus::kOk
            ? 0
            : 2);
}
}  // namespace alloy::site_records
