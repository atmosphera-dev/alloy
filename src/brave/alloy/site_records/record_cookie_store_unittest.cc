// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_cookie_store.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/callback_helpers.h"
#include "base/strings/string_number_conversions.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/bind_post_task.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/cookies/canonical_cookie.h"
#include "net/cookies/cookie_partition_key.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {

using Cookies = std::vector<net::CanonicalCookie>;
using Loaded = base::test::TestFuture<const Cookies&>;
using Admission = RecordStores::Admission;

SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x53);
  return SecretKey(bytes);
}

struct CookieOptions {
  std::string domain;
  bool persistent = true;
  std::optional<net::CookiePartitionKey> partition;
};
net::CanonicalCookie Cookie(const GURL& url, const std::string& name, const std::string& value,
                            CookieOptions options = {}) {
  const auto now = base::Time::Now();
  auto cookie = net::CanonicalCookie::CreateSanitizedCookie(url, name, value, options.domain, "/",
      now, options.persistent ? now + base::Days(30) : base::Time(), now, /*secure=*/true,
      /*http_only=*/true, net::CookieSameSite::NO_RESTRICTION, net::COOKIE_PRIORITY_HIGH,
      options.partition, /*status=*/nullptr);
  CHECK(cookie);
  return *cookie;
}
std::map<std::string, std::string> Values(const Cookies& cookies) {
  std::map<std::string, std::string> values;
  for (const auto& cookie : cookies)
    EXPECT_TRUE(values.emplace(cookie.Domain() + " " + cookie.Name(), cookie.Value()).second)
        << "delivered twice: " << cookie.Name();
  return values;
}
using Expected = std::map<std::string, std::string>;

class RecordCookieStoreTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path(), TestKey(), {}, &files_));
    MakeStores();
  }
  void TearDown() override {
    pipe_.reset();
    cookies_ = nullptr;
    tasks_.RunUntilIdle();
  }
  base::FilePath path() const { return temp_.GetPath().AppendASCII("profile"); }
  void MakeStores() {
    stores_ = base::MakeRefCounted<RecordStores>(files_, base::BindPostTaskToCurrentDefault(
        base::BindLambdaForTesting([this](FileStatus status) { errors_.push_back(status); })));
    cookies_ = base::MakeRefCounted<RecordCookieStore>(stores_);
    pipe_.Bind(cookies_->Bind());
  }
  bool CloseStores() {
    base::test::TestFuture<bool> closed;
    stores_->CloseAll(base::Seconds(2), closed.GetCallback());
    pipe_.reset();
    return closed.Get();
  }
  // The end of the profile and its next unlock.
  void Reopen() {
    EXPECT_TRUE(CloseStores());
    cookies_ = nullptr;
    stores_ = nullptr;
    tasks_.RunUntilIdle();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
    MakeStores();
  }
  // What is on the disk at this moment, as after the end of the process.
  Expected LoadCopy() {
    Expected result;
    const auto copy = temp_.GetPath().AppendASCII("copy" + std::to_string(++copies_));
    EXPECT_TRUE(base::CopyDirectory(path(), copy, true));
    std::shared_ptr<RecordFileSystem> files;
    EXPECT_EQ(FileStatus::kOk, RecordFileSystem::Open(copy, TestKey(), &files));
    auto stores = base::MakeRefCounted<RecordStores>(files,
        base::BindRepeating([](FileStatus) { ADD_FAILURE() << "error in the copy"; }));
    auto cookies = base::MakeRefCounted<RecordCookieStore>(stores);
    mojo::Remote<network::mojom::AlloyCookieStore> pipe(cookies->Bind());
    Loaded loaded;
    pipe->Load(loaded.GetCallback());
    result = Values(loaded.Get());
    pipe.reset();
    cookies = nullptr;
    tasks_.RunUntilIdle();
    EXPECT_EQ(FileStatus::kOk, files->Lock());
    return result;
  }
  Cookies LoadAll() {
    Loaded loaded;
    pipe_->Load(loaded.GetCallback());
    return loaded.Take();
  }
  Cookies LoadKey(const std::string& key) {
    Loaded loaded;
    pipe_->LoadForKey(key, loaded.GetCallback());
    return loaded.Take();
  }
  void Flush() {
    base::test::TestFuture<void> flushed;
    pipe_->Flush(flushed.GetCallback());
    ASSERT_TRUE(flushed.Wait());
  }
  bool HasRecord(const GURL& url) {
    RecordInfo record;
    return files_->ResolveRecord(url, url::Origin::Create(url), false, &record) == FileStatus::kOk;
  }
  scoped_refptr<RecordShard> OpenShard(const GURL& url) {
    base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
    stores_->Open(url, url::Origin::Create(url), StorePurpose::kCookies, Admission::kCreate,
                  base::DoNothing(), opened.GetCallback());
    EXPECT_EQ(FileStatus::kOk, opened.Get<0>());
    return std::get<1>(opened.Take());
  }
  // The coordinator's half of a deletion, as SitePrefStore runs it.
  base::UnguessableToken RetireKey(const GURL& url) {
    RecordInfo record;
    base::UnguessableToken ticket;
    EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
    EXPECT_EQ(FileStatus::kOk, files_->RetireRecordWithSettings(record.id, {}, &ticket));
    return ticket;
  }
  std::map<base::FilePath, std::string> DiskContent() {
    std::map<base::FilePath, std::string> content;
    base::FileEnumerator files(path(), true, base::FileEnumerator::FILES);
    for (auto name = files.Next(); !name.empty(); name = files.Next())
      EXPECT_TRUE(base::ReadFileToString(name, &content[name]));
    return content;
  }

  base::test::TaskEnvironment tasks_{base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  base::ScopedTempDir temp_;
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<RecordStores> stores_;
  scoped_refptr<RecordCookieStore> cookies_;
  mojo::Remote<network::mojom::AlloyCookieStore> pipe_;
  std::vector<FileStatus> errors_;
  int copies_ = 0;
  const GURL a_{"https://www.alpha.test/"}, b_{"https://beta.test/"}, ip_{"https://127.0.0.1/"};
};

TEST_F(RecordCookieStoreTest, EveryAttributeSurvivesTheNextUnlock) {
  const auto own_partition = net::CookiePartitionKey::FromURLForTesting(
      a_, net::CookiePartitionKey::AncestorChainBit::kSameSite);
  const std::vector<net::CanonicalCookie> written = {
      Cookie(a_, "host", "one"), Cookie(a_, "domain", "two", {.domain = "alpha.test"}),
      Cookie(a_, "partitioned", "three", {.partition = own_partition}),
      Cookie(b_, "other", "four"), Cookie(ip_, "address", "five")};
  for (const auto& cookie : written) pipe_->Add(cookie);
  Reopen();
  const auto read = LoadAll();
  ASSERT_EQ(written.size(), read.size());
  for (const auto& cookie : written)
    EXPECT_EQ(1, std::ranges::count_if(read, [&](const auto& other) {
      return cookie.HasEquivalentDataMembers(other);
    })) << cookie.Name();
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, OnlyPersistentFirstPartyCookiesReachARecord) {
  using net::CookiePartitionKey;
  using Ancestor = CookiePartitionKey::AncestorChainBit;
  const auto partition = [](const GURL& site, Ancestor ancestor,
                            std::optional<base::UnguessableToken> nonce = std::nullopt) {
    return CookieOptions{.partition = CookiePartitionKey::FromURLForTesting(site, ancestor, nonce)};
  };
  const std::vector<net::CanonicalCookie> in_memory = {
      Cookie(a_, "session", "x", {.persistent = false}),
      Cookie(a_, "embedded", "x", partition(b_, Ancestor::kCrossSite)),
      Cookie(a_, "other-top-site", "x", partition(b_, Ancestor::kSameSite)),
      Cookie(a_, "below-other", "x", partition(a_, Ancestor::kCrossSite)),
      Cookie(a_, "nonce", "x", partition(a_, Ancestor::kSameSite, base::UnguessableToken::Create()))};
  for (const auto& cookie : in_memory) {
    EXPECT_EQ("", RecordDomainForCookie(cookie)) << cookie.Name();
    pipe_->Add(cookie);
    pipe_->UpdateAccessTime(cookie);
    pipe_->Delete(cookie);
  }
  Flush();
  EXPECT_FALSE(HasRecord(a_));
  EXPECT_EQ("alpha.test", RecordDomainForCookie(Cookie(a_, "kept", "x")));
  EXPECT_EQ("alpha.test", RecordDomainForCookie(Cookie(a_, "kept", "x", partition(a_, Ancestor::kSameSite))));
  EXPECT_EQ("127.0.0.1", RecordDomainForCookie(Cookie(ip_, "kept", "x")));
}

TEST_F(RecordCookieStoreTest, ThePagesOwnCookiesGoAheadOfAllOthers) {
  for (int i = 0; i < 12; ++i)
    pipe_->Add(Cookie(GURL("https://site" + std::to_string(i) + ".test/"), "name", std::to_string(i)));
  Reopen();
  std::vector<std::string> order;
  Expected all;
  base::test::TestFuture<void> done;
  // As the cookie jar asks: everything first, then the site of the request.
  pipe_->Load(base::BindLambdaForTesting([&](const Cookies& cookies) {
    order.push_back("rest");
    all = Values(cookies);
    done.SetValue();
  }));
  pipe_->LoadForKey("site11.test", base::BindLambdaForTesting([&](const Cookies& cookies) {
    order.push_back("own");
    EXPECT_EQ((Expected{{"site11.test name", "11"}}), Values(cookies));
  }));
  ASSERT_TRUE(done.Wait());
  EXPECT_EQ((std::vector<std::string>{"own", "rest"}), order);
  EXPECT_EQ(11u, all.size());
  EXPECT_FALSE(all.contains("site11.test name"));
  EXPECT_TRUE(LoadKey("site3.test").empty());
}

TEST_F(RecordCookieStoreTest, ASiteWithoutCookiesOpensNoDatabase) {
  // With the lease taken, an open of the cookie store would wait.
  const auto lease = OpenShard(a_);
  EXPECT_TRUE(LoadKey("alpha.test").empty());
  EXPECT_TRUE(LoadAll().empty());
  pipe_->Delete(Cookie(a_, "never-stored", "x"));
  Flush();
  EXPECT_TRUE(LoadKey("unknown.test").empty());
  EXPECT_FALSE(HasRecord(GURL("https://unknown.test/")));
}

TEST_F(RecordCookieStoreTest, IdleSitesCloseTheirDatabases) {
  constexpr size_t kSites = RecordCookieStore::kIdleStores + 4;
  std::vector<GURL> sites;
  for (size_t i = 0; i < kSites; ++i) sites.emplace_back("https://site" + std::to_string(i) + ".test/");
  for (const auto& site : sites) pipe_->Add(Cookie(site, "name", "value"));
  Flush();
  tasks_.RunUntilIdle();
  size_t closed = 0;
  for (const auto& site : sites)
    stores_->Open(site, url::Origin::Create(site), StorePurpose::kCookies, Admission::kExisting,
        base::DoNothing(), base::BindLambdaForTesting([&](FileStatus status, scoped_refptr<RecordShard>) {
          if (status == FileStatus::kOk) ++closed;
        }));
  tasks_.RunUntilIdle();
  EXPECT_EQ(kSites - RecordCookieStore::kIdleStores, closed);
  // A closed site takes changes again.
  pipe_->Add(Cookie(sites[0], "late", "value"));
  Reopen();
  EXPECT_EQ(2u, LoadKey("site0.test").size());
}

TEST_F(RecordCookieStoreTest, ChangesAreSavedShortlyAfterTheyHappen) {
  const auto kept = Cookie(a_, "kept", "one"), removed = Cookie(a_, "removed", "two");
  pipe_->Add(kept);
  pipe_->Add(removed);
  pipe_->Add(Cookie(b_, "other", "three"));
  tasks_.FastForwardBy(RecordCookieStore::kSaveDelay);
  tasks_.RunUntilIdle();
  EXPECT_EQ((Expected{{"www.alpha.test kept", "one"}, {"www.alpha.test removed", "two"},
                      {"beta.test other", "three"}}), LoadCopy());
  pipe_->Delete(removed);
  tasks_.FastForwardBy(RecordCookieStore::kSaveDelay);
  tasks_.RunUntilIdle();
  EXPECT_EQ((Expected{{"www.alpha.test kept", "one"}, {"beta.test other", "three"}}), LoadCopy());
  // An explicit flush does not wait for the delay.
  pipe_->Delete(kept);
  Flush();
  EXPECT_EQ((Expected{{"beta.test other", "three"}}), LoadCopy());
}

// A deletion and a lock wait for a flush. On a busy disk it must not come after one
// save for every second that has passed.
TEST_F(RecordCookieStoreTest, SavesAskedForDuringASaveBecomeOne) {
  pipe_->Add(Cookie(a_, "first", "one"));
  Flush();
  base::WaitableEvent started, go_on;
  std::atomic<int> publications = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootRenamed && ++publications == 1) {
      started.Signal();
      go_on.Wait();
    }
    return FileStatus::kOk;
  });
  std::vector<base::test::TestFuture<void>> flushed(20);
  for (size_t i = 0; i < flushed.size(); ++i) {
    pipe_->Add(Cookie(a_, "cookie" + base::NumberToString(i), "later"));
    pipe_->Flush(flushed[i].GetCallback());
    if (!i) started.Wait();
  }
  pipe_.FlushForTesting();
  EXPECT_FALSE(flushed.back().IsReady());
  go_on.Signal();
  for (auto& flush : flushed) EXPECT_TRUE(flush.Wait());
  EXPECT_EQ(2, publications);
  files_->SetFaultForTesting({});
  const auto saved = LoadCopy();
  EXPECT_EQ(flushed.size() + 1, saved.size());
  EXPECT_TRUE(saved.contains("www.alpha.test cookie19"));
}

// The next pipe may only load once every change of the old one is saved, also a
// change whose database is still being opened when another site is saved.
TEST_F(RecordCookieStoreTest, ATimedSaveDoesNotEndThePipeBeforeAQueuedDeletion) {
  const auto removed = Cookie(a_, "removed", "old");
  pipe_->Add(removed);
  Reopen();
  auto shard = OpenShard(a_);
  pipe_->Delete(removed);
  pipe_->Add(Cookie(b_, "other", "new"));
  pipe_.FlushForTesting();
  pipe_.reset();
  tasks_.RunUntilIdle();
  tasks_.FastForwardBy(2 * RecordCookieStore::kSaveDelay);
  pipe_.Bind(cookies_->Bind());
  Loaded loaded;
  pipe_->Load(loaded.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(loaded.IsReady());
  shard = nullptr;
  EXPECT_EQ((Expected{{"beta.test other", "new"}}), Values(loaded.Get()));
}

TEST_F(RecordCookieStoreTest, AFollowUpSaveDoesNotAnswerAFlushBeforeAQueuedDeletion) {
  const auto removed = Cookie(a_, "removed", "old");
  pipe_->Add(removed);
  Reopen();
  auto shard = OpenShard(a_);
  pipe_->Delete(removed);
  pipe_->Add(Cookie(b_, "other", "new"));
  tasks_.RunUntilIdle();
  base::WaitableEvent started, go_on;
  std::atomic<int> publications = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootRenamed && ++publications == 1) {
      started.Signal();
      go_on.Wait();
    }
    return FileStatus::kOk;
  });
  tasks_.AdvanceClock(RecordCookieStore::kSaveDelay);
  started.Wait();
  // The next save is asked for while the first one runs, and then a flush.
  pipe_->Add(Cookie(b_, "during", "new"));
  pipe_.FlushForTesting();
  tasks_.AdvanceClock(RecordCookieStore::kSaveDelay);
  base::test::TestFuture<void> flushed;
  pipe_->Flush(flushed.GetCallback());
  pipe_.FlushForTesting();
  go_on.Signal();
  tasks_.RunUntilIdle();
  EXPECT_EQ(2, publications);
  EXPECT_FALSE(flushed.IsReady());
  files_->SetFaultForTesting({});
  shard = nullptr;
  EXPECT_TRUE(flushed.Wait());
  EXPECT_EQ((Expected{{"beta.test other", "new"}, {"beta.test during", "new"}}), LoadCopy());
}

// A flush waits for the databases that were being opened when it was asked for,
// and not for those that open later: with many busy sites one always does.
TEST_F(RecordCookieStoreTest, AFlushDoesNotWaitForSitesThatOpenLater) {
  pipe_->Add(Cookie(a_, "first", "one"));
  pipe_->Add(Cookie(ip_, "first", "one"));
  Reopen();
  auto before = OpenShard(a_), after = OpenShard(ip_);
  base::test::TestFuture<void> flushed;
  pipe_->Add(Cookie(a_, "before", "two"));
  pipe_->Flush(flushed.GetCallback());
  pipe_->Add(Cookie(ip_, "after", "two"));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(flushed.IsReady());
  before = nullptr;
  EXPECT_TRUE(flushed.Wait());
  EXPECT_TRUE(LoadCopy().contains("www.alpha.test before"));
  after = nullptr;
}

TEST_F(RecordCookieStoreTest, TheNextPipeSeesTheLastMessagesOfThePreviousOne) {
  pipe_->Add(Cookie(a_, "first", "one"));
  Flush();
  mojo::Remote<network::mojom::AlloyCookieStore> next(cookies_->Bind());
  Loaded own, rest;
  next->Load(rest.GetCallback());
  next->LoadForKey("alpha.test", own.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(own.IsReady());
  // What a crashed network process had already sent.
  pipe_->Add(Cookie(a_, "second", "two"));
  pipe_->Add(Cookie(b_, "third", "three"));
  pipe_.reset();
  EXPECT_EQ((Expected{{"www.alpha.test first", "one"}, {"www.alpha.test second", "two"}}), Values(own.Get()));
  EXPECT_EQ((Expected{{"beta.test third", "three"}}), Values(rest.Get()));
}

TEST_F(RecordCookieStoreTest, ALockWaitsForThePipeAndSavesItsLastMessages) {
  pipe_->Add(Cookie(a_, "before", "one"));
  Flush();
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(base::Seconds(2), closed.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(closed.IsReady());
  pipe_->Add(Cookie(a_, "during", "two"));
  pipe_->Add(Cookie(b_, "new-site", "three"));
  pipe_.reset();
  EXPECT_TRUE(closed.Get());
  EXPECT_FALSE(cookies_->Bind().is_valid());
  EXPECT_EQ((Expected{{"www.alpha.test before", "one"}, {"www.alpha.test during", "two"},
                      {"beta.test new-site", "three"}}), LoadCopy());
}

// Closing a database that has nothing left to save must not cost a publication of its
// own: a lock has one time limit for all of them.
TEST_F(RecordCookieStoreTest, SavedDatabasesCloseWithoutPublishing) {
  Expected expected;
  for (const GURL& url : {a_, b_, ip_}) {
    pipe_->Add(Cookie(url, "removed", "old"));
    pipe_->Add(Cookie(url, "saved", "one"));
    expected[url.GetHost() + " saved"] = "one";
  }
  Flush();
  for (const GURL& url : {a_, b_, ip_}) pipe_->Delete(Cookie(url, "removed", "old"));
  Flush();
  std::atomic<int> publications = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootRenamed) ++publications;
    return FileStatus::kOk;
  });
  EXPECT_TRUE(CloseStores());
  EXPECT_EQ(0, publications);
  files_->SetFaultForTesting({});
  // The journals that stay undo nothing, neither after a crash nor after an unlock.
  EXPECT_EQ(expected, LoadCopy());
  cookies_ = nullptr;
  stores_ = nullptr;
  tasks_.RunUntilIdle();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
  MakeStores();
  EXPECT_EQ(expected, Values(LoadAll()));
  // And they are used again by the next change.
  pipe_->Add(Cookie(a_, "next", "two"));
  expected["www.alpha.test next"] = "two";
  Reopen();
  EXPECT_EQ(expected, Values(LoadAll()));
  EXPECT_TRUE(errors_.empty());
}

// The disk fills up after the last save. Nothing is written any more, so nothing fails.
TEST_F(RecordCookieStoreTest, SavedDatabasesCloseOnAFullDisk) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  Flush();
  files_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1}; });
  EXPECT_TRUE(CloseStores());
  files_->SetFreeSpaceForTesting({});
  EXPECT_EQ((Expected{{"www.alpha.test saved", "one"}}), LoadCopy());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, ADeletedSiteStaysDeleted) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  pipe_->Add(Cookie(b_, "other", "two"));
  Flush();
  pipe_->Add(Cookie(a_, "unsaved", "three"));
  const auto ticket = RetireKey(a_);
  bool retired = false;
  stores_->Retire(a_, url::Origin::Create(a_), base::BindLambdaForTesting([&](bool closed) { retired = closed; }));
  // Requests of the site that were still running.
  pipe_->Add(Cookie(a_, "late", "four"));
  pipe_->UpdateAccessTime(Cookie(a_, "saved", "one"));
  // The network process ends its part with this.
  Flush();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(retired);
  RecordDeletion deleted;
  ASSERT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &deleted));
  tasks_.FastForwardBy(RecordCookieStore::kSaveDelay * 2);
  EXPECT_FALSE(HasRecord(a_));
  EXPECT_EQ((Expected{{"beta.test other", "two"}}), LoadCopy());
  // A later visit starts from nothing.
  pipe_->Add(Cookie(a_, "new", "five"));
  Reopen();
  EXPECT_EQ((Expected{{"www.alpha.test new", "five"}}), Values(LoadKey("alpha.test")));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, ADeletionDuringTheLoadIsAnsweredWithoutThatSite) {
  pipe_->Add(Cookie(a_, "deleted", "one"));
  pipe_->Add(Cookie(b_, "other", "two"));
  Reopen();
  Loaded own, rest;
  pipe_->Load(rest.GetCallback());
  pipe_->LoadForKey("alpha.test", own.GetCallback());
  const auto ticket = RetireKey(a_);
  base::test::TestFuture<bool> retired;
  stores_->Retire(a_, url::Origin::Create(a_), retired.GetCallback());
  EXPECT_TRUE(own.Get().empty());
  EXPECT_EQ((Expected{{"beta.test other", "two"}}), Values(rest.Get()));
  EXPECT_TRUE(retired.Get());
  RecordDeletion deleted;
  EXPECT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &deleted));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, DeleteAllRefusesNewCookies) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  Flush();
  base::UnguessableToken fence;
  ASSERT_EQ(FileStatus::kOk, files_->BeginSiteDeletion(&fence));
  pipe_->Add(Cookie(a_, "late", "two"));
  pipe_->Add(Cookie(b_, "new-site", "three"));
  Flush();
  tasks_.RunUntilIdle();
  EXPECT_FALSE(HasRecord(b_));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, ALockedProfileDoesNotAnswer) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  Reopen();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  Loaded own, rest;
  pipe_->Load(rest.GetCallback());
  pipe_->LoadForKey("alpha.test", own.GetCallback());
  Flush();
  tasks_.RunUntilIdle();
  EXPECT_FALSE(own.IsReady());
  EXPECT_FALSE(rest.IsReady());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, AFullDiskKeepsTheProfileAndItsStoredCookies) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  Reopen();
  files_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 0, .files = 1000}; });
  EXPECT_EQ((Expected{{"www.alpha.test saved", "one"}}), Values(LoadKey("alpha.test")));
  pipe_->Add(Cookie(a_, "refused", "two"));
  pipe_->Add(Cookie(b_, "refused-site", "three"));
  Flush();
  tasks_.RunUntilIdle();
  // Other sites are still answered, and nothing closes the profile.
  EXPECT_TRUE(LoadKey("beta.test").empty());
  EXPECT_TRUE(LoadAll().empty());
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(files_->unlocked());
  files_->SetFreeSpaceForTesting({});
  pipe_->Add(Cookie(a_, "later", "four"));
  Reopen();
  // What was refused is saved as well, now that there is room.
  EXPECT_EQ((Expected{{"www.alpha.test saved", "one"}, {"www.alpha.test refused", "two"},
                      {"www.alpha.test later", "four"}, {"beta.test refused-site", "three"}}), Values(LoadAll()));
  EXPECT_TRUE(errors_.empty());
}

// The authenticated content is not a cookie database, or not a whole one.
TEST_F(RecordCookieStoreTest, AChangeOnAFullDiskIsSavedOnceThereIsRoom) {
  const auto removed = Cookie(a_, "removed", "old"), old = Cookie(a_, "replaced", "old");
  pipe_->Add(removed);
  pipe_->Add(old);
  Flush();
  files_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1}; });
  pipe_->Delete(removed);
  pipe_->Delete(old);
  pipe_->Add(Cookie(a_, "replaced", "new"));
  Flush();
  files_->SetFreeSpaceForTesting({});
  pipe_->Add(Cookie(b_, "other", "three"));
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test replaced", "new"}, {"beta.test other", "three"}}), LoadCopy());
  EXPECT_TRUE(errors_.empty());
}

// A refusal in the middle of a batch: earlier statements may be in the database,
// later ones are not. Whatever was written, the last state of each cookie wins.
TEST_F(RecordCookieStoreTest, ARefusalAtAnyMomentLosesNoChangeAndNoProfile) {
  bool refused = true;
  for (int room_for = 0; refused; ++room_for) {
    SCOPED_TRACE(room_for);
    ASSERT_LT(room_for, 200);
    const auto number = base::NumberToString(room_for);
    const auto removed = Cookie(a_, "removed" + number, "old");
    pipe_->Add(removed);
    for (const GURL& url : {a_, b_}) {
      pipe_->Delete(Cookie(url, "replaced", "any"));
      pipe_->Add(Cookie(url, "replaced", "old" + number));
    }
    Flush();
    refused = false;
    int asked = 0;
    files_->SetFreeSpaceForTesting([&] {
      if (asked++ < room_for) return DiskSpace{};
      refused = true;
      return DiskSpace{.bytes = 1};
    });
    pipe_->Delete(removed);
    for (const GURL& url : {a_, b_}) {
      pipe_->Delete(Cookie(url, "replaced", "any"));
      pipe_->Add(Cookie(url, "replaced", "new" + number));
    }
    Flush();
    // Set once more before there is room.
    pipe_->Delete(Cookie(b_, "replaced", "any"));
    pipe_->Add(Cookie(b_, "replaced", "newest" + number));
    files_->SetFreeSpaceForTesting({});
    Flush();
    EXPECT_EQ((Expected{{"www.alpha.test replaced", "new" + number}, {"beta.test replaced", "newest" + number}}),
              LoadCopy());
    ASSERT_TRUE(errors_.empty());
  }
}

TEST(CookieChangesTest, OnlyTheLastStateOfACookieIsKept) {
  using enum CookieOperation;
  const GURL url("https://alpha.test/");
  const auto one = Cookie(url, "one", "1"), other = Cookie(url, "other", "2");
  CookieChanges changes;
  const auto list = [&] {
    std::string text;
    for (const auto& [operation, cookie] : changes)
      text += (operation == kAdd ? "+" : operation == kDelete ? "-" : "t") + cookie.Name() + cookie.Value() + " ";
    return text;
  };
  for (int i = 0; i < 100; ++i) {
    KeepLastState(changes, 0, kDelete, one);
    KeepLastState(changes, 0, kAdd, Cookie(url, "one", base::NumberToString(i)));
    KeepLastState(changes, 0, kUpdateAccessTime, one);
    KeepLastState(changes, 0, kAdd, other);
  }
  EXPECT_EQ("+one99 tone1 +other2 ", list());
  KeepLastState(changes, 0, kDelete, one);
  EXPECT_EQ("+other2 -one1 ", list());
  // What a running save covers stays, and newer changes come after it.
  KeepLastState(changes, 1, kDelete, other);
  KeepLastState(changes, 1, kAdd, one);
  EXPECT_EQ("+other2 -other2 +one1 ", list());
}

// A full disk does not even let the database open, or it is still being opened.
TEST_F(RecordCookieStoreTest, QueuedChangesEndInTheLastState) {
  const auto stored = Cookie(a_, "stored", "old"), removed = Cookie(a_, "removed", "old");
  pipe_->Add(stored);
  pipe_->Add(removed);
  Reopen();
  auto shard = OpenShard(a_);
  for (int i = 0; i < 20; ++i) {
    // As the cookie jar replaces a cookie.
    pipe_->Delete(stored);
    pipe_->Add(Cookie(a_, "stored", "new" + base::NumberToString(i)));
    pipe_->Add(Cookie(a_, "short-lived", "x"));
    pipe_->Delete(Cookie(a_, "short-lived", "x"));
  }
  pipe_->Delete(removed);
  pipe_.FlushForTesting();
  shard = nullptr;
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test stored", "new19"}}), LoadCopy());
  // A site whose only cookie came and went gets no database.
  files_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1}; });
  pipe_->Add(Cookie(b_, "short-lived", "x"));
  pipe_.FlushForTesting();
  tasks_.RunUntilIdle();
  pipe_->Delete(Cookie(b_, "short-lived", "x"));
  Flush();
  files_->SetFreeSpaceForTesting({});
  Flush();
  EXPECT_TRUE(LoadKey("beta.test").empty());
  EXPECT_EQ(FileStatus::kNotFound, stores_->HasFile(b_, url::Origin::Create(b_), StorePurpose::kCookies, "Cookies"));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, AFlushIsNotAnsweredWhenThePublicationFails) {
  pipe_->Add(Cookie(a_, "saved", "one"));
  Flush();
  files_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootRenamed ? FileStatus::kIo : FileStatus::kOk;
  });
  pipe_->Add(Cookie(a_, "lost", "two"));
  base::test::TestFuture<void> first, second;
  pipe_->Flush(first.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(first.IsReady());
  ASSERT_FALSE(errors_.empty());
  // Nor is a later one that finds nothing left to save.
  files_->SetFaultForTesting({});
  pipe_->Flush(second.GetCallback());
  tasks_.FastForwardBy(2 * RecordCookieStore::kSaveDelay);
  EXPECT_FALSE(second.IsReady());
  EXPECT_TRUE(pipe_.is_connected());
  // The end of the pipe does not wait for what cannot be saved.
  EXPECT_TRUE(CloseStores());
  EXPECT_FALSE(first.IsReady() || second.IsReady());
}

TEST_F(RecordCookieStoreTest, AnUnusableDatabaseIsAnErrorAndStaysAsItIs) {
  const std::string garbage(3 * 4096, 'x');
  {
    const auto shard = OpenShard(a_);
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, files_->OpenFile(shard->capability(), StorePurpose::kCookies, "Cookies",
                                                RecordOpen::kOpenOrCreate, &file));
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(garbage)));
    ASSERT_EQ(FileStatus::kOk, file->Sync());
  }
  pipe_->Add(Cookie(b_, "other", "two"));
  Reopen();
  const auto before = DiskContent();
  Loaded own, rest;
  pipe_->Load(rest.GetCallback());
  pipe_->LoadForKey("alpha.test", own.GetCallback());
  pipe_->Add(Cookie(a_, "late", "x"));
  Flush();
  tasks_.RunUntilIdle();
  EXPECT_FALSE(own.IsReady());
  EXPECT_FALSE(rest.IsReady());
  ASSERT_FALSE(errors_.empty());
  EXPECT_EQ(FileStatus::kIntegrity, errors_.front());
  const auto shard = OpenShard(a_);
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, files_->Stat(shard->capability(), StorePurpose::kCookies, "Cookies", &info));
  EXPECT_EQ(garbage.size(), info.length);
  EXPECT_EQ(before.size(), DiskContent().size());
}

// Whichever object of the site is damaged: the answer is whole, or there is none.
// Long values lie in pages that are only read after the database has opened.
TEST_F(RecordCookieStoreTest, NoDamageLeadsToAPartOfTheCookies) {
  Expected all;
  for (int i = 0; i < 6; ++i) {
    const auto name = "name" + std::to_string(i);
    const std::string value(3900, 'a' + i);
    pipe_->Add(Cookie(a_, name, value));
    all.emplace("www.alpha.test " + name, value);
  }
  Flush();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  const auto directory = ObjectName(record.directory);
  std::vector<base::FilePath> objects;
  base::FileEnumerator names(path().AppendASCII(directory), false, base::FileEnumerator::FILES);
  for (auto name = names.Next(); !name.empty(); name = names.Next()) objects.push_back(name.BaseName());
  size_t whole = 0, none = 0;
  for (const auto& object : objects) {
    base::ScopedTempDir temp;
    ASSERT_TRUE(temp.CreateUniqueTempDir());
    const auto copy = temp.GetPath().AppendASCII("profile");
    ASSERT_TRUE(base::CopyDirectory(path(), copy, true));
    const auto damaged = copy.AppendASCII(directory).Append(object);
    std::string content;
    ASSERT_TRUE(base::ReadFileToString(damaged, &content));
    content[content.size() / 2] ^= 1;
    ASSERT_TRUE(base::WriteFile(damaged, content));
    std::shared_ptr<RecordFileSystem> files;
    if (RecordFileSystem::Open(copy, TestKey(), &files) != FileStatus::kOk) {
      ++none;
      continue;
    }
    size_t errors = 0;
    auto stores = base::MakeRefCounted<RecordStores>(files, base::BindPostTaskToCurrentDefault(
        base::BindLambdaForTesting([&](FileStatus status) {
          EXPECT_EQ(FileStatus::kIntegrity, status);
          ++errors;
        })));
    auto cookies = base::MakeRefCounted<RecordCookieStore>(stores);
    mojo::Remote<network::mojom::AlloyCookieStore> pipe(cookies->Bind());
    Loaded loaded;
    pipe->LoadForKey("alpha.test", loaded.GetCallback());
    tasks_.RunUntilIdle();
    if (loaded.IsReady()) {
      ++whole;
      EXPECT_EQ(all, Values(loaded.Get()));
    } else {
      ++none;
      EXPECT_GT(errors, 0u);
    }
    pipe.reset();
    cookies = nullptr;
    tasks_.RunUntilIdle();
  }
  EXPECT_GT(none, 0u);
  EXPECT_EQ(objects.size(), whole + none);
}

TEST_F(RecordCookieStoreTest, ADamagedObjectIsAnErrorAndNothingIsRewritten) {
  for (int i = 0; i < 40; ++i)
    pipe_->Add(Cookie(a_, "name" + std::to_string(i), std::string(1000, 'v')));
  Reopen();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  const auto directory = path().AppendASCII(ObjectName(record.directory));
  size_t damaged_objects = 0;
  for (auto [name, content] : DiskContent()) {
    if (!directory.IsParent(name)) continue;
    content[0] ^= 1;
    ASSERT_TRUE(base::WriteFile(name, content));
    ++damaged_objects;
  }
  ASSERT_GT(damaged_objects, 0u);
  const auto before = DiskContent();
  Loaded own;
  pipe_->LoadForKey("alpha.test", own.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(own.IsReady());
  ASSERT_FALSE(errors_.empty());
  EXPECT_EQ(FileStatus::kIntegrity, errors_.front());
  EXPECT_EQ(before, DiskContent());
}

}  // namespace
}  // namespace alloy::site_records
