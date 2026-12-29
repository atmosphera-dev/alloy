// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <latch>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

// Sealed objects wait in memory until the commit that publishes them. These
// tests check what that must never change (order, atomicity, deletion, nothing
// left behind) and what it is for (a commit costs what changed, nothing else).
namespace alloy::site_records {
namespace {

constexpr auto kPurpose = StorePurpose::kIndexedDb;
constexpr size_t kPage = kRecordChunkSize;

SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x44);
  return SecretKey(bytes);
}

std::string Pages(size_t count, char fill) {
  return std::string(count * kPage, fill);
}

class RecordFileBatchTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk,
              RecordFileSystem::Create(path_, TestKey(), {}, &fs_));
    Resolve("https://batch.example/", true, &record_);
    cap_ = fs_->Capability(record_.id, kPurpose);
  }

  void Resolve(std::string_view principal, bool create, RecordInfo* out) {
    const GURL url(principal);
    ASSERT_EQ(FileStatus::kOk,
              fs_->ResolveRecord(url, url::Origin::Create(url), create, out));
  }

  void Lock() {
    ASSERT_EQ(FileStatus::kOk, fs_->Lock());
    fs_.reset();
  }

  void Unlock() {
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestKey(), &fs_));
    Resolve("https://batch.example/", false, &record_);
    cap_ = fs_->Capability(record_.id, kPurpose);
  }

  std::shared_ptr<RecordFile> Open(std::string_view name, RecordOpen mode) {
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk,
              fs_->OpenFile(cap_, kPurpose, name, mode, &file));
    return file;
  }

  void Write(const std::shared_ptr<RecordFile>& file, uint64_t offset,
             std::string_view bytes) {
    ASSERT_EQ(FileStatus::kOk, file->Write(offset, base::as_byte_span(bytes)));
  }

  std::string Read(const std::shared_ptr<RecordFile>& file, size_t length,
                   uint64_t offset = 0) {
    std::vector<uint8_t> bytes(length);
    size_t read = 0;
    EXPECT_EQ(FileStatus::kOk, file->Read(offset, bytes, &read));
    return std::string(bytes.begin(), bytes.begin() + read);
  }

  base::FilePath RecordPath() const {
    return path_.AppendASCII(ObjectName(record_.directory));
  }

  static std::set<base::FilePath> Files(const base::FilePath& directory) {
    std::set<base::FilePath> files;
    base::FileEnumerator scan(directory, true, base::FileEnumerator::FILES);
    for (auto path = scan.Next(); !path.empty(); path = scan.Next()) {
      files.insert(path);
    }
    return files;
  }

  // What the next commit really writes, taken from its fences.
  struct Cost {
    size_t written = 0;
    size_t synced = 0;
  };
  Cost Commit(const std::shared_ptr<RecordFile>& file, size_t page,
              size_t count, char fill) {
    Cost cost;
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
      cost.written += fence == PublishFence::kObjectWritten;
      cost.synced += fence == PublishFence::kObjectSynced;
      return FileStatus::kOk;
    });
    Write(file, page * kPage, Pages(count, fill));
    EXPECT_EQ(FileStatus::kOk, file->Sync());
    fs_->SetFaultForTesting({});
    return cost;
  }

  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> fs_;
  RecordInfo record_;
  RecordCapability cap_;
};

TEST_F(RecordFileBatchTest, CommitWritesWhatChangedNotTheRecord) {
  auto file = Open("database", RecordOpen::kCreate);
  // 32 pages in one write: 32 data pages, a map over them with 63 pages, and
  // one search path each in the namespace and the catalogue.
  const auto batch = Commit(file, 0, 32, 'a');
  EXPECT_LE(batch.written, 32u + 63u + 8u);
  EXPECT_EQ(batch.written, batch.synced);

  const auto small = Commit(file, 7, 1, 'b');
  for (size_t page = 32; page < 256; page += 32) {
    Commit(file, page, 32, 'c');
  }
  const auto large = Commit(file, 7, 1, 'd');
  // Eight times the pages add three levels to the map's search path.
  EXPECT_LE(large.written, small.written + 3u);
  EXPECT_EQ(large.written, large.synced);
}

TEST_F(RecordFileBatchTest, CommitDoesNotReadOtherFilesOfTheRecord) {
  auto other = Open("other", RecordOpen::kCreate);
  Write(other, 0, Pages(4, 'o'));
  ASSERT_EQ(FileStatus::kOk, other->Close());
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(1, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());

  // Find the pages of |other| as the ones that go when it is removed.
  std::set<base::FilePath> pages;
  {
    std::map<base::FilePath, std::vector<uint8_t>> before;
    for (const auto& path : Files(path_)) {
      before.emplace(path, *base::ReadFileToBytes(path));
    }
    ASSERT_EQ(FileStatus::kOk, file->Close());
    file.reset();
    ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "other"));
    const auto after = Files(RecordPath());
    for (const auto& [path, bytes] : before) {
      if (path.DirName() == RecordPath() && !after.contains(path)) {
        pages.insert(path);
      }
    }
    Lock();
    for (const auto& path : Files(path_)) {
      ASSERT_TRUE(base::DeleteFile(path));
    }
    for (const auto& [path, bytes] : before) {
      ASSERT_TRUE(base::WriteFile(path, bytes));
    }
    Unlock();
  }
  ASSERT_GE(pages.size(), 4u);
  file = Open("database", RecordOpen::kOpen);
  // Namespace pages are shared, so damage the content of |other| only: every
  // page that is missing here is data or map, or the namespace path that the
  // next commit replaces anyway.
  Write(file, 0, Pages(1, 'b'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  size_t damaged = 0;
  for (const auto& path : pages) {
    if (base::PathExists(path)) {
      ASSERT_TRUE(base::WriteFile(path, "damaged"));
      ++damaged;
    }
  }
  ASSERT_GE(damaged, 4u);
  Write(file, 0, Pages(1, 'c'));
  EXPECT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_EQ(Pages(1, 'c'), Read(file, kPage));
  // The damage is not hidden either: whoever opens that file is told.
  std::shared_ptr<RecordFile> refused;
  EXPECT_EQ(FileStatus::kIntegrity,
            fs_->OpenFile(cap_, kPurpose, "other", RecordOpen::kOpen, &refused));
  // This record is closed. The profile is not.
  EXPECT_FALSE(cap_.active());
  EXPECT_TRUE(fs_->unlocked());
}

TEST_F(RecordFileBatchTest, FencesKeepTheirOrder) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(8, 'a'));
  std::vector<std::pair<PublishFence, base::FilePath>> seen;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    const bool object = fence == PublishFence::kObjectWritten ||
                        fence == PublishFence::kObjectSynced;
    seen.emplace_back(fence, object ? path.DirName() : path);
    return FileStatus::kOk;
  });
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  fs_->SetFaultForTesting({});
  const auto catalogue = seen.empty() ? base::FilePath() : [&] {
    for (const auto& [fence, path] : seen) {
      if (fence == PublishFence::kObjectWritten && path != RecordPath()) {
        return path;
      }
    }
    return base::FilePath();
  }();
  const auto first = [&](PublishFence fence, const base::FilePath& path) {
    const auto it = std::ranges::find(seen, std::pair(fence, path));
    EXPECT_NE(seen.end(), it) << static_cast<int>(fence);
    return it - seen.begin();
  };
  const auto last = [&](PublishFence fence, const base::FilePath& path) {
    const auto it = std::find(seen.rbegin(), seen.rend(), std::pair(fence, path));
    EXPECT_NE(seen.rend(), it) << static_cast<int>(fence);
    return seen.rend() - it - 1;
  };
  // Objects durable, then their directory, then the parent that names them.
  const auto record = RecordPath();
  EXPECT_LT(last(PublishFence::kObjectWritten, record),
            last(PublishFence::kObjectSynced, record));
  EXPECT_LT(last(PublishFence::kObjectSynced, record),
            first(PublishFence::kObjectsDirectorySynced, record));
  EXPECT_LT(first(PublishFence::kObjectsDirectorySynced, record),
            first(PublishFence::kObjectWritten, catalogue));
  EXPECT_LT(last(PublishFence::kObjectSynced, catalogue),
            first(PublishFence::kObjectsDirectorySynced, catalogue));
  std::vector<PublishFence> root;
  for (const auto& [fence, path] : seen) {
    if (fence == PublishFence::kRootWritten || fence == PublishFence::kRootSynced ||
        fence == PublishFence::kRootRenamed ||
        fence == PublishFence::kRootDirectorySynced) {
      root.push_back(fence);
    }
  }
  EXPECT_EQ((std::vector<PublishFence>{
                PublishFence::kRootWritten, PublishFence::kRootSynced,
                PublishFence::kRootRenamed, PublishFence::kRootDirectorySynced}),
            root);
  const auto written = std::ranges::find(seen, PublishFence::kRootWritten,
      &std::pair<PublishFence, base::FilePath>::first) - seen.begin();
  EXPECT_LT(first(PublishFence::kObjectsDirectorySynced, catalogue), written);
  // Nothing old goes before the new root is durable, key pages first.
  const auto durable = std::ranges::find(seen, PublishFence::kRootDirectorySynced,
      &std::pair<PublishFence, base::FilePath>::first) - seen.begin();
  EXPECT_LT(durable, first(PublishFence::kObsoleteObjectsUnlinked, catalogue));
  EXPECT_LT(first(PublishFence::kObsoleteDirectorySynced, catalogue),
            first(PublishFence::kObsoleteObjectsUnlinked, record));
}

// Many changed records are published together, one step at a time for all.
class RecordFileManyTest : public RecordFileBatchTest {
 protected:
  static constexpr int kRecords = 20;
  static std::string Site(int i) {
    return "https://site" + std::to_string(i) + ".example/";
  }
  std::shared_ptr<RecordFile> OpenIn(int i, RecordOpen mode) {
    RecordInfo record;
    Resolve(Site(i), mode == RecordOpen::kCreate, &record);
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk, fs_->OpenFile(fs_->Capability(record.id, kPurpose),
                                             kPurpose, "database", mode, &file));
    return file;
  }
  void WriteAll(char fill) {
    files_.resize(kRecords);
    for (int i = 0; i < kRecords; ++i) {
      if (!files_[i]) files_[i] = OpenIn(i, RecordOpen::kCreate);
      // More objects than one batch takes.
      Write(files_[i], 0, Pages(4, fill));
    }
  }
  std::vector<std::shared_ptr<RecordFile>> files_;
};

TEST_F(RecordFileManyTest, EachStepIsDoneForAllBeforeTheNext) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  WriteAll('b');
  std::vector<PublishFence> seen;
  std::set<base::FilePath> unsynced;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    seen.push_back(fence);
    if (fence == PublishFence::kObjectWritten) unsynced.insert(path);
    if (fence == PublishFence::kObjectSynced) unsynced.erase(path);
    if (fence == PublishFence::kObjectsDirectorySynced) EXPECT_TRUE(unsynced.empty());
    return FileStatus::kOk;
  });
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  fs_->SetFaultForTesting({});
  // Runs of the same step: one for the records and one for the catalogue, not
  // one per record.
  const auto runs = [&](PublishFence wanted) {
    int count = 0;
    for (size_t i = 0; i < seen.size(); ++i) {
      count += seen[i] == wanted && (i == 0 || seen[i - 1] != wanted);
    }
    return count;
  };
  EXPECT_EQ(2, std::ranges::count(seen, PublishFence::kAllObjectsSynced));
  EXPECT_EQ(2, std::ranges::count(seen, PublishFence::kAllDirectoriesSynced));
  EXPECT_EQ(2, runs(PublishFence::kObjectsDirectorySynced));
  EXPECT_EQ(2, runs(PublishFence::kObsoleteObjectsUnlinked));
  EXPECT_EQ(2, runs(PublishFence::kObsoleteDirectorySynced));
  EXPECT_EQ(kRecords + 1, std::ranges::count(seen, PublishFence::kObjectsDirectorySynced));
  EXPECT_EQ(kRecords + 1, std::ranges::count(seen, PublishFence::kObsoleteDirectorySynced));
}

// A batch is about speed. It must not need more descriptors than are left.
TEST_F(RecordFileManyTest, PublishesWithFewFreeDescriptors) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  WriteAll('b');
  rlimit before;
  ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &before));
  const int next = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(next, 0);
  close(next);
  auto few = before;
  few.rlim_cur = next + 6;
  ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &few));
  const auto status = fs_->Sync();
  ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &before));
  EXPECT_EQ(FileStatus::kOk, status);
  files_.clear();
  Lock();
  Unlock();
  for (int i = 0; i < kRecords; ++i) {
    EXPECT_EQ(Pages(4, 'b'), Read(OpenIn(i, RecordOpen::kOpen), 5 * kPage));
  }
}

// Threads that work on their own files of one profile.
class RecordFileThreadsTest : public RecordFileManyTest {
 protected:
  // Every thread has written before the first one syncs, and all others wait
  // when the first publication begins. Returns what each Sync() answered.
  std::vector<FileStatus> SyncAtOnce(int count, char fill,
                                     std::function<FileStatus(PublishFence)> fault) {
    std::vector<FileStatus> answers(count, FileStatus::kInvalid);
    publications_ = 0;
    fs_->SetFaultForTesting([this, count, fault](PublishFence fence, const base::FilePath&) {
      if (fence == PublishFence::kObjectWritten && publications_ == 0) {
        while (fs_->WaitingForTesting() + 1 < static_cast<size_t>(count)) {
          std::this_thread::yield();
        }
      }
      publications_ += fence == PublishFence::kRootRenamed;
      return fault ? fault(fence) : FileStatus::kOk;
    });
    std::latch written(count);
    std::vector<std::thread> threads;
    for (int i = 0; i < count; ++i) {
      threads.emplace_back([&, i] {
        const auto bytes = Pages(1, fill);
        EXPECT_EQ(FileStatus::kOk, files_[i]->Write(0, base::as_byte_span(bytes)));
        written.arrive_and_wait();
        answers[i] = files_[i]->Sync();
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    return answers;
  }
  std::atomic<int> publications_{0};
};

TEST_F(RecordFileThreadsTest, SyncsAtTheSameTimeShareOnePublication) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  const auto answers = SyncAtOnce(12, 'b', {});
  EXPECT_EQ(std::vector<FileStatus>(12, FileStatus::kOk), answers);
  EXPECT_EQ(1, publications_);
  // What comes after that publication needs its own.
  Write(files_[0], 0, Pages(1, 'c'));
  EXPECT_EQ(FileStatus::kOk, files_[0]->Sync());
  EXPECT_EQ(2, publications_);
  // A lock and a deletion always publish.
  RecordInfo record;
  Resolve(Site(19), false, &record);
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kOk, fs_->DeleteRecord(record.id, {}, &deletion));
  EXPECT_EQ(3, publications_);
  EXPECT_EQ(FileStatus::kOk, fs_->Sync());
  const int before = publications_;
  EXPECT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_EQ(before + 1, publications_);
}

TEST_F(RecordFileThreadsTest, AChangeDuringAPublicationIsNotCoveredByIt) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  std::thread late;
  FileStatus answer = FileStatus::kInvalid;
  int publications = 0;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootWritten && !late.joinable()) {
      late = std::thread([&] {
        Write(files_[1], 0, Pages(1, 'l'));
        answer = files_[1]->Sync();
      });
      while (fs_->WaitingForTesting() == 0) {
        std::this_thread::yield();
      }
    }
    publications += fence == PublishFence::kRootRenamed;
    return FileStatus::kOk;
  });
  Write(files_[0], 0, Pages(1, 'e'));
  EXPECT_EQ(FileStatus::kOk, files_[0]->Sync());
  late.join();
  fs_->SetFaultForTesting({});
  EXPECT_EQ(FileStatus::kOk, answer);
  EXPECT_EQ(2, publications);
}

TEST_F(RecordFileThreadsTest, AFailedPublicationFailsEveryoneWhoWaits) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  const auto answers = SyncAtOnce(12, 'b', [](PublishFence fence) {
    return fence == PublishFence::kRootWritten ? FileStatus::kIo : FileStatus::kOk;
  });
  EXPECT_EQ(std::vector<FileStatus>(12, FileStatus::kIo), answers);
  EXPECT_EQ(0, publications_);
  EXPECT_FALSE(fs_->unlocked());
}

// Every call that SQLite makes on a cookie database, while another store waits.
TEST_F(RecordFileThreadsTest, CallsOfCookieDatabasesGoAheadOfOtherStores) {
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  RecordInfo record;
  Resolve(Site(3), false, &record);
  const auto other_store = fs_->Capability(record.id, kPurpose);
  int made_count = 0;
  for (const auto purpose : {StorePurpose::kCookies, kPurpose}) {
    const auto capability = fs_->Capability(record.id, purpose);
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(capability, purpose, "calls", RecordOpen::kCreate, &file));
    std::vector<uint8_t> bytes(100, 'c');
    RecordFileInfo info;
    RecordFileLock held;
    bool reserved = false;
    size_t read = 0;
    std::shared_ptr<RecordFile> again;
    const std::vector<std::function<FileStatus()>> calls = {
        [&] { return file->Write(0, bytes); },
        [&] { return file->Read(0, bytes, &read); },
        [&] { return file->SetLength(50); },
        [&] { return file->GetInfo(&info); },
        [&] { return file->Lock(RecordFileLock::kShared); },
        [&] { return file->GetLock(&held); },
        [&] { return file->HasReservedLock(&reserved); },
        [&] { return file->Unlock(RecordFileLock::kNone); },
        [&] { return fs_->Stat(capability, purpose, "calls", &info); },
        [&] { return fs_->OpenFile(capability, purpose, "calls", RecordOpen::kOpen, &again); },
        [&] { return again->Close(); },
        [&] { return fs_->Remove(capability, purpose, "calls"); }};
    for (size_t i = 0; i < calls.size(); ++i) {
      SCOPED_TRACE(i);
      std::thread other, caller;
      FileStatus called = FileStatus::kInvalid, made = FileStatus::kInvalid;
      std::optional<uint64_t> passed;
      const auto self = std::this_thread::get_id();
      fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
        const auto join_line = [&](size_t waiting) {
          while (fs_->WaitingForTesting() < waiting) std::this_thread::yield();
        };
        const auto id = std::this_thread::get_id();
        if (id == self && !other.joinable()) {
          other = std::thread([&] {
            made = fs_->CreateDirectory(other_store, kPurpose, "other" + std::to_string(++made_count));
          });
          join_line(1);
          caller = std::thread([&] { called = calls[i](); });
          join_line(2);
        } else if (id == other.get_id() && !passed) {
          passed = fs_->OvertakenForTesting();
        }
        return FileStatus::kOk;
      });
      Write(files_[1], 0, Pages(1, 'h'));
      EXPECT_EQ(FileStatus::kOk, files_[1]->Sync());
      other.join();
      caller.join();
      fs_->SetFaultForTesting({});
      EXPECT_EQ(FileStatus::kOk, made);
      EXPECT_EQ(FileStatus::kOk, called);
      EXPECT_EQ(purpose == StorePurpose::kCookies ? 1u : 0u, passed);
    }
  }
}

TEST_F(RecordFileThreadsTest, DeletionAndLockGoAheadOfBusyStores) {
  constexpr int kThreads = 12;
  WriteAll('a');
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  const auto self = std::this_thread::get_id();
  std::optional<uint64_t> overtaken;
  uint64_t longest = 0;
  size_t waiting = 0;
  std::atomic<int> publications{0};
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (std::this_thread::get_id() != self) {
      longest = std::max(longest, fs_->OvertakenForTesting());
    } else if (!overtaken) {
      overtaken = fs_->OvertakenForTesting();
    }
    waiting = std::max(waiting, fs_->WaitingForTesting());
    publications += fence == PublishFence::kRootRenamed;
    return FileStatus::kOk;
  });
  std::vector<std::thread> stores;
  for (int i = 0; i < kThreads; ++i) {
    stores.emplace_back([&, i] {
      // Without a pause, until the profile is locked.
      const auto bytes = Pages(1, 'w');
      while (files_[i]->Write(0, base::as_byte_span(bytes)) == FileStatus::kOk &&
             files_[i]->Sync() == FileStatus::kOk) {
      }
    });
  }
  const auto busy = [&] {
    for (const int until = publications + 3; publications < until;) {
      std::this_thread::yield();
    }
  };
  busy();
  RecordInfo record;
  Resolve(Site(kThreads), false, &record);  // Its store is idle.
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kOk, fs_->DeleteRecord(record.id, {}, &deletion));
  EXPECT_EQ(RecordDeletion::kDeleted, deletion);
  // Only who was inside already came first.
  EXPECT_EQ(0u, overtaken);
  busy();
  overtaken.reset();
  EXPECT_EQ(FileStatus::kOk, fs_->Lock());
  EXPECT_EQ(0u, overtaken);
  for (auto& store : stores) {
    store.join();
  }
  // Nobody waits longer than one turn of everyone else.
  EXPECT_LE(longest, kThreads + 2u);
  EXPECT_GT(waiting, 1u);
}

TEST_F(RecordFileManyTest, AFailedFlushPublishesNoneOfThem) {
  for (auto broken : {PublishFence::kObjectSynced, PublishFence::kAllObjectsSynced,
                      PublishFence::kObjectsDirectorySynced,
                      PublishFence::kAllDirectoriesSynced}) {
    SCOPED_TRACE(static_cast<int>(broken));
    WriteAll('a');
    ASSERT_EQ(FileStatus::kOk, fs_->Sync());
    WriteAll('b');
    int count = 0;
    fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
      // Not the first one, so that some records have come further than others.
      return fence == broken && (++count == 5 || broken == PublishFence::kAllObjectsSynced ||
                                 broken == PublishFence::kAllDirectoriesSynced)
                 ? FileStatus::kIo : FileStatus::kOk;
    });
    EXPECT_EQ(FileStatus::kIo, fs_->Sync());
    EXPECT_FALSE(fs_->unlocked());
    files_.clear();
    fs_.reset();
    Unlock();
    for (int i = 0; i < kRecords; ++i) {
      files_.push_back(OpenIn(i, RecordOpen::kOpen));
      EXPECT_EQ(Pages(4, 'a'), Read(files_[i], 5 * kPage));
    }
  }
}

// The walk that runs at the first store open deletes every object it cannot
// reach and fails on every one it misses. If it changes nothing, the listing
// was exactly the reachable set.
TEST_F(RecordFileBatchTest, ListingEqualsReachableAfterRandomOperations) {
  std::mt19937 random(20261225);
  const auto pick = [&](size_t bound) { return random() % bound; };
  std::map<std::string, std::string> model;
  for (int round = 0; round < 12; ++round) {
    SCOPED_TRACE(round);
    std::map<std::string, std::shared_ptr<RecordFile>> open;
    std::vector<std::pair<std::shared_ptr<RecordFile>, std::string>> detached;
    for (int step = 0; step < 40; ++step) {
      const std::string name = "f" + std::to_string(pick(5));
      const auto action = pick(12);
      if (action < 6) {
        auto& file = open[name];
        if (!file) {
          file = Open(name, RecordOpen::kOpenOrCreate);
        }
        auto& bytes = model[name];
        const size_t offset = pick(20 * kPage);
        const std::string value(1 + pick(5 * kPage), 'a' + pick(26));
        Write(file, offset, value);
        bytes.resize(std::max(bytes.size(), offset + value.size()), '\0');
        bytes.replace(offset, value.size(), value);
      } else if (action == 6 && open[name]) {
        const size_t length = pick(25 * kPage);
        ASSERT_EQ(FileStatus::kOk, open[name]->SetLength(length));
        model[name].resize(length, '\0');
      } else if (action == 7 && open[name]) {
        ASSERT_EQ(FileStatus::kOk, open[name]->Sync());
      } else if (action == 8 && open[name]) {
        ASSERT_EQ(FileStatus::kOk, open[name]->Close());
        open.erase(name);
      } else if (action == 9 && model.contains(name)) {
        ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, name));
        if (open[name]) {
          detached.emplace_back(open[name], model[name]);
        }
        open.erase(name);
        model.erase(name);
      } else if (action == 10 && model.contains(name)) {
        const std::string to = "f" + std::to_string(pick(5));
        if (to != name) {
          ASSERT_EQ(FileStatus::kOk, fs_->Rename(cap_, kPurpose, name, to));
          if (open[to]) {
            detached.emplace_back(open[to], model[to]);
          }
          open[to] = open[name];
          model[to] = model[name];
          open.erase(name);
          model.erase(name);
        }
      } else if (action == 11 && !detached.empty()) {
        auto& [file, bytes] = detached.back();
        EXPECT_EQ(bytes, Read(file, bytes.size() + 1));
        if (pick(2)) {
          Write(file, 0, "detached");
          bytes.resize(std::max<size_t>(bytes.size(), 8), '\0');
          bytes.replace(0, 8, "detached");
          EXPECT_EQ(bytes, Read(file, bytes.size() + 1));
        } else {
          ASSERT_EQ(FileStatus::kOk, file->Close());
          detached.pop_back();
        }
      }
    }
    for (const auto& [name, bytes] : model) {
      SCOPED_TRACE(name);
      const auto file = open[name] ? open[name] : Open(name, RecordOpen::kOpen);
      EXPECT_EQ(bytes, Read(file, bytes.size() + 1));
    }
    // Half of the rounds lock with every handle still open.
    if (round % 2) {
      open.clear();
      detached.clear();
    }
    Lock();
    const auto listing = Files(path_);
    Unlock();
    for (const auto& [name, bytes] : model) {
      SCOPED_TRACE(name);
      EXPECT_EQ(bytes, Read(Open(name, RecordOpen::kOpen), bytes.size() + 1));
    }
    EXPECT_EQ(listing, Files(path_));
  }
}

TEST_F(RecordFileBatchTest, UnpublishedObjectsOfADeletedRecordNeverReachTheDisk) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(4, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  const auto directory = RecordPath();
  const auto published = Files(directory);
  Write(file, 0, Pages(4, 'b'));
  bool called = false;
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(record_.id, [&] {
    called = true;
    EXPECT_EQ(published, Files(directory));
    EXPECT_EQ(FileStatus::kDenied, file->Write(0, base::as_byte_span(Pages(1, 'c'))));
    EXPECT_EQ(FileStatus::kDenied, file->Sync());
  }, &deletion));
  EXPECT_TRUE(called);
  EXPECT_EQ(RecordDeletion::kDeleted, deletion);
  EXPECT_FALSE(base::PathExists(directory));
  EXPECT_EQ(FileStatus::kDenied, file->Write(0, base::as_byte_span(Pages(1, 'd'))));
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  EXPECT_FALSE(base::PathExists(directory));
}

TEST_F(RecordFileBatchTest, DetachedHandleReadsWritesAndLeavesNothing) {
  const auto empty = Files(RecordPath()).size();
  auto keep = Open("keep", RecordOpen::kCreate);
  Write(keep, 0, Pages(2, 'k'));
  ASSERT_EQ(FileStatus::kOk, keep->Sync());
  const auto kept = Files(RecordPath()).size();
  ASSERT_GT(kept, empty);
  auto file = Open("detached", RecordOpen::kCreate);
  Write(file, 0, Pages(3, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  Write(file, kPage, Pages(1, 'b'));
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "detached"));
  EXPECT_EQ(Pages(1, 'a') + Pages(1, 'b') + Pages(1, 'a'), Read(file, 4 * kPage));
  Write(file, 0, Pages(1, 'c'));
  // Commits of other files neither lose nor publish the detached content.
  Write(keep, 0, Pages(1, 'K'));
  ASSERT_EQ(FileStatus::kOk, keep->Sync());
  EXPECT_EQ(Pages(1, 'c') + Pages(1, 'b') + Pages(1, 'a'), Read(file, 4 * kPage));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  ASSERT_EQ(FileStatus::kOk, fs_->Sync());
  EXPECT_EQ(kept, Files(RecordPath()).size());
  EXPECT_EQ(Pages(1, 'K') + Pages(1, 'k'), Read(keep, 3 * kPage));
}

TEST_F(RecordFileBatchTest, LockWithADetachedHandleLeavesNothing) {
  auto keep = Open("keep", RecordOpen::kCreate);
  Write(keep, 0, Pages(2, 'k'));
  ASSERT_EQ(FileStatus::kOk, keep->Sync());
  const auto kept = Files(RecordPath()).size();
  auto file = Open("detached", RecordOpen::kCreate);
  Write(file, 0, Pages(3, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap_, kPurpose, "detached"));
  Write(file, 0, Pages(3, 'b'));
  Lock();
  EXPECT_EQ(kept, Files(RecordPath()).size());
  EXPECT_TRUE(file->KeysClearedForTesting());
}

TEST_F(RecordFileBatchTest, DamagedFileMapIsReportedByTheStoreThatOpensIt) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(4, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  // One namespace page, 4 data pages and the 7 map pages over them.
  const auto content = Files(RecordPath());
  ASSERT_EQ(12u, content.size());
  Lock();
  RecordInfo found;
  // Unlock authenticates the namespace; a page of it is what fails here.
  size_t unlock_refused = 0;
  size_t open_refused = 0;
  for (const auto& path : content) {
    const auto bytes = base::ReadFileToBytes(path);
    ASSERT_TRUE(bytes);
    ASSERT_TRUE(base::DeleteFile(path));
    std::shared_ptr<RecordFileSystem> damaged;
    const auto status = RecordFileSystem::Open(path_, TestKey(), &damaged);
    if (status == FileStatus::kIntegrity) {
      ++unlock_refused;
    } else {
      ASSERT_EQ(FileStatus::kOk, status);
      const GURL url("https://batch.example/");
      ASSERT_EQ(FileStatus::kOk, damaged->ResolveRecord(
          url, url::Origin::Create(url), false, &found));
      std::shared_ptr<RecordFile> opened;
      auto result = damaged->OpenFile(damaged->Capability(found.id, kPurpose),
          kPurpose, "database", RecordOpen::kOpen, &opened);
      if (result == FileStatus::kOk) {
        std::vector<uint8_t> output(4 * kPage);
        size_t read = 0;
        result = opened->Read(0, output, &read);
      }
      EXPECT_EQ(FileStatus::kIntegrity, result);
      EXPECT_TRUE(damaged->unlocked());
      open_refused += result == FileStatus::kIntegrity;
    }
    damaged.reset();
    ASSERT_TRUE(base::WriteFile(path, *bytes));
  }
  EXPECT_EQ(1u, unlock_refused);
  EXPECT_EQ(11u, open_refused);
}

// ---- staging limit and leftovers ----

// A power loss or a killed process, as the next start finds it.
class RecordFileLeftoverTest : public RecordFileBatchTest {
 protected:
  void CopyProfileTo(const base::FilePath& target) {
    ASSERT_TRUE(base::CreateDirectory(target));
    ASSERT_TRUE(base::SetPosixFilePermissions(target, 0700));
    base::FileEnumerator directories(path_, true, base::FileEnumerator::DIRECTORIES);
    for (auto path = directories.Next(); !path.empty(); path = directories.Next()) {
      const auto copy = target.Append(path.BaseName());
      ASSERT_TRUE(base::CreateDirectory(copy));
      ASSERT_TRUE(base::SetPosixFilePermissions(copy, 0700));
    }
    for (const auto& path : Files(path_)) {
      base::FilePath relative;
      ASSERT_TRUE(path_.AppendRelativePath(path, &relative));
      ASSERT_TRUE(base::WriteFile(target.Append(relative), *base::ReadFileToBytes(path)));
    }
  }

  // Runs Lock() from another thread once |fence| is reached, and lets the
  // operation that is there go on only when that lock waits for it.
  void LockAt(PublishFence fence) {
    fs_->SetFaultForTesting([this, fence](PublishFence now, const base::FilePath&) {
      if (now == fence && !locker_.joinable()) {
        locker_ = std::thread([this] { lock_status_ = fs_->Lock(); });
        while (!fs_->LockRequestedForTesting()) {
          std::this_thread::yield();
        }
      }
      return FileStatus::kOk;
    });
  }
  FileStatus LockResult() {
    EXPECT_TRUE(locker_.joinable());
    if (locker_.joinable()) {
      locker_.join();
    }
    return lock_status_;
  }

  std::thread locker_;
  FileStatus lock_status_ = FileStatus::kInvalid;

  void Leave(const base::FilePath& directory, char fill) {
    ObjectId id;
    ASSERT_EQ(FileStatus::kOk, RandomId(&id));
    ASSERT_TRUE(base::WriteFile(directory.AppendASCII(ObjectName(id)),
                                std::string(kPage + 16, fill)));
  }
};

TEST_F(RecordFileLeftoverTest, StagingIsBoundedAndEarlyObjectsStayUnreachable) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_EQ(0u, fs_->StagedBytesForTesting());
  const auto published = Files(path_);
  constexpr size_t kLimit = 64 * 1024;
  fs_->SetStagingLimitForTesting(kLimit);
  std::vector<PublishFence> fences;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    fences.push_back(fence);
    return FileStatus::kOk;
  });
  for (size_t page = 0; page < 60; page += 3) {
    Write(file, page * kPage, Pages(3, 'b'));
    EXPECT_LE(fs_->StagedBytesForTesting(), kLimit);
  }
  fs_->SetFaultForTesting({});
  // Early objects are written and durable, but no root names them.
  ASSERT_TRUE(std::ranges::contains(fences, PublishFence::kEarlyObjectsWritten));
  EXPECT_FALSE(std::ranges::contains(fences, PublishFence::kRootWritten));
  EXPECT_GT(Files(path_).size(), published.size());
  EXPECT_EQ(Pages(60, 'b'), Read(file, 61 * kPage));

  const auto crashed = temp_.GetPath().AppendASCII("crashed");
  CopyProfileTo(crashed);
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  Lock();
  Unlock();
  EXPECT_EQ(Pages(60, 'b'), Read(Open("database", RecordOpen::kOpen), 61 * kPage));
  Lock();

  path_ = crashed;
  Unlock();
  EXPECT_EQ(Pages(2, 'a'), Read(Open("database", RecordOpen::kOpen), 3 * kPage));
  EXPECT_EQ(published.size(), Files(crashed).size());
}

TEST_F(RecordFileLeftoverTest, DefaultStagingLimitHoldsForOneLargeWrite) {
  auto file = Open("database", RecordOpen::kCreate);
  constexpr size_t kLimit = 8 * 1024 * 1024;
  size_t early = 0;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    early += fence == PublishFence::kObjectWritten;
    return FileStatus::kOk;
  });
  Write(file, 0, Pages(1500, 'x'));
  EXPECT_GT(early, 0u);
  EXPECT_LE(fs_->StagedBytesForTesting(), kLimit);
  size_t rest = 0;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    rest += fence == PublishFence::kObjectWritten;
    return FileStatus::kOk;
  });
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_LE(rest, kLimit / kPage);
  EXPECT_EQ(0u, fs_->StagedBytesForTesting());
  fs_->SetFaultForTesting({});
  Lock();
  const auto listing = Files(path_);
  Unlock();
  EXPECT_EQ(Pages(1500, 'x'), Read(Open("database", RecordOpen::kOpen), 1501 * kPage));
  EXPECT_EQ(listing, Files(path_));
}

TEST_F(RecordFileLeftoverTest, FailedEarlyWriteKeepsTheOldContentAndLeavesNothing) {
  for (size_t failure = 1; failure <= 40; failure += 3) {
    for (auto broken : {PublishFence::kObjectWritten, PublishFence::kObjectSynced}) {
      SCOPED_TRACE(failure);
      auto file = Open("database", RecordOpen::kOpenOrCreate);
      Write(file, 0, Pages(6, 'a'));
      ASSERT_EQ(FileStatus::kOk, file->Sync());
      Write(file, 0, Pages(1, 'b'));  // Accepted, still staged.
      const std::string old = Pages(1, 'b') + Pages(5, 'a');
      fs_->SetStagingLimitForTesting(5 * kPage);
      size_t count = 0;
      fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
        if (fence == broken && ++count == failure) {
          base::File torn(path, base::File::FLAG_OPEN | base::File::FLAG_WRITE);
          EXPECT_TRUE(torn.SetLength(41));
          return FileStatus::kIo;
        }
        return FileStatus::kOk;
      });
      const auto status = file->Write(0, base::as_byte_span(Pages(6, 'c')));
      const auto expected = count >= failure ? old : Pages(6, 'c');
      EXPECT_EQ(count >= failure ? FileStatus::kIo : FileStatus::kOk, status);
      fs_->SetFaultForTesting({});
      EXPECT_TRUE(fs_->unlocked());
      EXPECT_EQ(expected, Read(file, 7 * kPage));
      ASSERT_EQ(FileStatus::kOk, file->Sync());
      file.reset();
      Lock();
      const auto listing = Files(path_);
      Unlock();
      EXPECT_EQ(expected, Read(Open("database", RecordOpen::kOpen), 7 * kPage));
      EXPECT_EQ(listing, Files(path_));
    }
  }
}

TEST_F(RecordFileLeftoverTest, RefusedObjectsUndoTheOperationNotTheProfile) {
  auto file = Open("one", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Close());
  file = Open("two", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'b'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  Write(file, 0, Pages(1, 'c'));  // Accepted, must survive every refusal.
  const std::string text = "refused";
  const auto settings = fs_->Capability(record_.id, StorePurpose::kSiteSettings);
  const SettingsReplacement valid{settings, StorePurpose::kSiteSettings,
                                  "preferences", base::as_byte_span(text)};
  const SettingsReplacement repeated[] = {valid, valid};
  const auto staged = fs_->StagedBytesForTesting();
  // The second replacement is refused after the first one was sealed.
  EXPECT_EQ(FileStatus::kInvalid, fs_->ReplaceSettings(repeated));
  EXPECT_EQ(staged, fs_->StagedBytesForTesting());

  for (auto broken : {PublishFence::kObjectWritten, PublishFence::kObjectSynced}) {
    fs_->SetFaultForTesting([broken](PublishFence fence, const base::FilePath&) {
      return fence == broken ? FileStatus::kIo : FileStatus::kOk;
    });
    EXPECT_EQ(FileStatus::kIo, fs_->Remove(cap_, kPurpose, "one"));
    EXPECT_EQ(FileStatus::kIo, fs_->Rename(cap_, kPurpose, "one", "two"));
    EXPECT_EQ(FileStatus::kIo, fs_->CreateDirectory(cap_, kPurpose, "folder"));
    EXPECT_EQ(FileStatus::kIo, fs_->ReplaceSettings(base::span_from_ref(valid)));
    fs_->SetFaultForTesting({});
    EXPECT_TRUE(fs_->unlocked());
    EXPECT_EQ(staged, fs_->StagedBytesForTesting());
  }
  EXPECT_EQ(Pages(1, 'c') + Pages(1, 'b'), Read(file, 3 * kPage));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  file.reset();
  Lock();
  const auto listing = Files(path_);
  Unlock();
  EXPECT_EQ(Pages(2, 'a'), Read(Open("one", RecordOpen::kOpen), 3 * kPage));
  EXPECT_EQ(Pages(1, 'c') + Pages(1, 'b'), Read(Open("two", RecordOpen::kOpen), 3 * kPage));
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(cap_, kPurpose, "folder", &info));
  EXPECT_EQ(FileStatus::kNotFound, fs_->Stat(
      fs_->Capability(record_.id, StorePurpose::kSiteSettings),
      StorePurpose::kSiteSettings, "preferences", &info));
  EXPECT_EQ(listing, Files(path_));
}

TEST_F(RecordFileLeftoverTest, DeletionAndLockDropStagedObjects) {
  auto file = Open("database", RecordOpen::kCreate);
  RecordInfo other;
  Resolve("https://other.example/", true, &other);
  Write(file, 0, Pages(4, 'a'));
  EXPECT_GT(fs_->StagedBytesForTesting(), 0u);
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, fs_->DeleteRecord(record_.id, [&] {
    EXPECT_EQ(0u, fs_->StagedBytesForTesting());
    EXPECT_EQ(FileStatus::kDenied, file->Write(0, base::as_byte_span(Pages(1, 'b'))));
    EXPECT_EQ(FileStatus::kDenied, file->SetLength(1));
    EXPECT_EQ(FileStatus::kDenied, file->AppendBuffered(base::as_byte_span(Pages(1, 'b'))));
    EXPECT_EQ(0u, fs_->StagedBytesForTesting());
  }, &deletion));

  std::shared_ptr<RecordFile> live;
  const auto cap = fs_->Capability(other.id, kPurpose);
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap, kPurpose, "database",
                                           RecordOpen::kCreate, &live));
  ASSERT_EQ(FileStatus::kOk, live->Write(0, base::as_byte_span(Pages(4, 'a'))));
  EXPECT_GT(fs_->StagedBytesForTesting(), 0u);
  // A failed publication wipes the keys, and the objects go with them.
  fs_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kObjectWritten ? FileStatus::kIo : FileStatus::kOk;
  });
  EXPECT_EQ(FileStatus::kIo, live->Sync());
  EXPECT_FALSE(fs_->unlocked());
  EXPECT_EQ(0u, fs_->StagedBytesForTesting());
  EXPECT_EQ(FileStatus::kIo, fs_->Lock());
  EXPECT_EQ(0u, fs_->StagedBytesForTesting());
  EXPECT_EQ(FileStatus::kDenied, live->Write(0, base::as_byte_span(Pages(1, 'b'))));
}

TEST_F(RecordFileLeftoverTest, LeftoversGoAtTheFirstStoreOpenOrInTheBackground) {
  const std::string text = "preferences";
  std::vector<base::FilePath> directories;
  for (const auto* host : {"https://one.example/", "https://two.example/"}) {
    RecordInfo info;
    Resolve(host, true, &info);
    directories.push_back(path_.AppendASCII(ObjectName(info.directory)));
    const SettingsReplacement settings{
        fs_->Capability(info.id, StorePurpose::kSiteSettings),
        StorePurpose::kSiteSettings, "preferences", base::as_byte_span(text)};
    ASSERT_EQ(FileStatus::kOk, fs_->ReplaceSettings(base::span_from_ref(settings)));
  }
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  file.reset();
  Lock();
  const auto clean = Files(path_);
  directories.push_back(RecordPath());
  for (const auto& directory : directories) {
    Leave(directory, 'z');
    Leave(directory, 'y');
  }
  Unlock();
  const auto extra = [&](const base::FilePath& directory) {
    size_t count = 0;
    for (const auto& path : Files(directory)) {
      count += !clean.contains(path);
    }
    return count;
  };
  // The settings owner reads one file of every record right after unlock. That
  // must not turn into the walk over all records that unlock used to do.
  RecordInfo one;
  Resolve("https://one.example/", false, &one);
  std::shared_ptr<RecordFile> settings;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(
      fs_->Capability(one.id, StorePurpose::kSiteSettings),
      StorePurpose::kSiteSettings, "preferences", RecordOpen::kOpen, &settings));
  EXPECT_EQ(text, Read(settings, 100));
  for (const auto& directory : directories) {
    EXPECT_EQ(2u, extra(directory));
  }
  // First store open: this record only.
  EXPECT_EQ(Pages(2, 'a'), Read(Open("database", RecordOpen::kOpen), 3 * kPage));
  EXPECT_EQ(0u, extra(directories[2]));
  EXPECT_EQ(2u, extra(directories[0]));
  // The records nobody opens: one per call, until none is left.
  size_t calls = 0;
  LeftoverRound round;
  while (round.more && calls < 10) {
    ++calls;
    ASSERT_EQ(FileStatus::kOk, fs_->CollectLeftovers(&round));
  }
  EXPECT_FALSE(round.more);
  EXPECT_LE(calls, 4u);  // Two sites, the private tree and nothing twice.
  EXPECT_EQ(clean, Files(path_));
  EXPECT_EQ(text, Read(settings, 100));
}

TEST_F(RecordFileLeftoverTest, CleanupKeepsWhatIsStagedReplacedOrDetached) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(6, 'a'));
  auto detached = Open("detached", RecordOpen::kCreate);
  Write(detached, 0, Pages(2, 'd'));
  ASSERT_EQ(FileStatus::kOk, detached->Sync());
  file.reset();
  detached.reset();
  Lock();
  Leave(RecordPath(), 'z');
  Unlock();
  // A site-settings store opens files without starting the cleanup, so it can
  // run while objects wait for the next root, are replaced, or are detached.
  const auto cap = fs_->Capability(record_.id, StorePurpose::kSiteSettings);
  std::shared_ptr<RecordFile> store;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap, StorePurpose::kSiteSettings,
      "store", RecordOpen::kCreate, &store));
  Write(store, 0, Pages(5, 's'));
  ASSERT_EQ(FileStatus::kOk, store->Sync());
  std::shared_ptr<RecordFile> gone;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap, StorePurpose::kSiteSettings,
      "gone", RecordOpen::kCreate, &gone));
  Write(gone, 0, Pages(2, 'g'));
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap, StorePurpose::kSiteSettings, "gone"));
  fs_->SetStagingLimitForTesting(3 * kPage);
  Write(store, kPage, Pages(3, 't'));
  Write(gone, 0, Pages(1, 'h'));
  const auto crashed = temp_.GetPath().AppendASCII("crashed");
  LeftoverRound round;
  while (round.more) {
    ASSERT_EQ(FileStatus::kOk, fs_->CollectLeftovers(&round));
  }
  CopyProfileTo(crashed);
  EXPECT_EQ(Pages(1, 's') + Pages(3, 't') + Pages(1, 's'), Read(store, 6 * kPage));
  EXPECT_EQ(Pages(1, 'h') + Pages(1, 'g'), Read(gone, 3 * kPage));
  ASSERT_EQ(FileStatus::kOk, store->Sync());
  store.reset();
  gone.reset();
  Lock();
  const auto listing = Files(path_);
  Unlock();
  EXPECT_EQ(Pages(6, 'a'), Read(Open("database", RecordOpen::kOpen), 7 * kPage));
  EXPECT_EQ(listing, Files(path_));
  Lock();
  // The published root still had everything it names while that was going on.
  path_ = crashed;
  Unlock();
  const auto old = fs_->Capability(record_.id, StorePurpose::kSiteSettings);
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(old, StorePurpose::kSiteSettings,
      "store", RecordOpen::kOpen, &store));
  EXPECT_EQ(Pages(5, 's'), Read(store, 6 * kPage));
  EXPECT_EQ(Pages(6, 'a'), Read(Open("database", RecordOpen::kOpen), 7 * kPage));
  EXPECT_EQ(Pages(2, 'd'), Read(Open("detached", RecordOpen::kOpen), 3 * kPage));
}

TEST_F(RecordFileLeftoverTest, LockStopsTheCleanupBeforeItRemovesAnything) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  file.reset();
  Lock();
  const auto clean = Files(RecordPath());
  for (char fill : {'v', 'w', 'x', 'y', 'z'}) {
    Leave(RecordPath(), fill);
  }
  Unlock();
  LockAt(PublishFence::kRecordWalked);
  std::shared_ptr<RecordFile> refused;
  EXPECT_EQ(FileStatus::kCancelled,
            fs_->OpenFile(cap_, kPurpose, "database", RecordOpen::kOpen, &refused));
  EXPECT_EQ(FileStatus::kOk, LockResult());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
  EXPECT_EQ(clean.size() + 5, Files(RecordPath()).size());
  fs_.reset();
  Unlock();
  EXPECT_EQ(Pages(2, 'a'), Read(Open("database", RecordOpen::kOpen), 3 * kPage));
  EXPECT_EQ(clean, Files(RecordPath()));
}

TEST_F(RecordFileLeftoverTest, LockStopsTheWalkOverDetachedFiles) {
  Lock();
  Unlock();
  const auto cap = fs_->Capability(record_.id, StorePurpose::kSiteSettings);
  std::vector<base::FilePath> written;
  fs_->SetFaultForTesting([&](PublishFence fence, const base::FilePath& path) {
    if (fence == PublishFence::kObjectWritten && path.DirName() == RecordPath()) {
      written.push_back(path);
    }
    return FileStatus::kOk;
  });
  std::shared_ptr<RecordFile> detached;
  ASSERT_EQ(FileStatus::kOk, fs_->OpenFile(cap, StorePurpose::kSiteSettings,
      "detached", RecordOpen::kCreate, &detached));
  written.clear();
  Write(detached, 0, Pages(1, 'd'));
  ASSERT_EQ(FileStatus::kOk, detached->Sync());
  fs_->SetFaultForTesting({});
  ASSERT_EQ(FileStatus::kOk, fs_->Remove(cap, StorePurpose::kSiteSettings, "detached"));
  // Children come first: the data page, then its map page. Reading that one
  // now would be an integrity error, so the walk shows whether it went on.
  ASSERT_GE(written.size(), 2u);
  ASSERT_TRUE(base::WriteFile(written[1], "damaged"));
  LockAt(PublishFence::kRecordWalked);
  std::shared_ptr<RecordFile> refused;
  EXPECT_EQ(FileStatus::kCancelled,
            fs_->OpenFile(cap_, kPurpose, "database", RecordOpen::kOpen, &refused));
  EXPECT_EQ(FileStatus::kOk, LockResult());
  EXPECT_TRUE(fs_->KeysClearedForTesting());
}

TEST_F(RecordFileLeftoverTest, LockDoesNotInterruptADeletion) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  base::FilePath key_page;
  ASSERT_EQ(FileStatus::kOk,
            fs_->RecordKeyEnvelopePathForTesting(record_.id, &key_page));
  // The first of these belongs to the catalogue, right before its full walk.
  LockAt(PublishFence::kObsoleteDirectorySynced);
  base::UnguessableToken ticket;
  EXPECT_EQ(FileStatus::kOk, fs_->RetireRecordWithSettings(record_.id, {}, &ticket));
  EXPECT_FALSE(base::PathExists(key_page));
  EXPECT_EQ(FileStatus::kOk, LockResult());
  fs_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, TestKey(), &fs_));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fs_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
  EXPECT_FALSE(base::PathExists(RecordPath()));
}

TEST_F(RecordFileLeftoverTest, TornFilesThatCouldNotGoDoNotBlockTheRetry) {
  auto file = Open("database", RecordOpen::kCreate);
  Write(file, 0, Pages(2, 'a'));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  Write(file, 0, Pages(1, 'b'));  // Accepted, still staged.
  const auto directory = RecordPath();
  // The disk fails, and the directory takes no removal at that moment either.
  fs_->SetFaultForTesting([directory](PublishFence fence, const base::FilePath&) {
    if (fence != PublishFence::kObjectSynced) {
      return FileStatus::kOk;
    }
    EXPECT_TRUE(base::SetPosixFilePermissions(directory, 0500));
    return FileStatus::kIo;
  });
  EXPECT_EQ(FileStatus::kIo, fs_->CreateDirectory(cap_, kPurpose, "folder"));
  fs_->SetFaultForTesting({});
  EXPECT_TRUE(fs_->unlocked());
  ASSERT_TRUE(base::SetPosixFilePermissions(directory, 0700));
  EXPECT_EQ(FileStatus::kOk, file->Sync());
  EXPECT_EQ(FileStatus::kOk, fs_->CreateDirectory(cap_, kPurpose, "folder"));
  EXPECT_EQ(Pages(1, 'b') + Pages(1, 'a'), Read(file, 3 * kPage));
  file.reset();
  Lock();
  const auto listing = Files(path_);
  Unlock();
  EXPECT_EQ(Pages(1, 'b') + Pages(1, 'a'), Read(Open("database", RecordOpen::kOpen), 3 * kPage));
  // Neither the retried objects nor the abandoned ones left a file behind.
  EXPECT_EQ(listing, Files(path_));
}

}  // namespace
}  // namespace alloy::site_records
