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
#include "base/functional/function_ref.h"
#include "base/strings/string_number_conversions.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/bind_post_task.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/cookies/alloy_cookie_changes.h"
#include "net/cookies/canonical_cookie.h"
#include "net/cookies/cookie_monster.h"
#include "net/cookies/cookie_partition_key.h"
#include "net/extras/sqlite/alloy_store_files.h"
#include "net/extras/sqlite/sqlite_persistent_cookie_store.h"
#include "net/log/net_log_with_source.h"
#include "services/network/alloy_cookie_client.h"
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

// The browser side of a pipe that only notes down what it is told.
class Messages final : public network::mojom::AlloyCookieStore {
 public:
  explicit Messages(Cookies stored = {}) : stored_(std::move(stored)) {}
  mojo::PendingRemote<network::mojom::AlloyCookieStore> Bind() { return receiver_.BindNewPipeAndPassRemote(); }
  void Load(LoadCallback reply) override {
    log.push_back("load");
    std::move(reply).Run(std::exchange(stored_, {}));
  }
  void LoadForKey(const std::string& key, LoadForKeyCallback reply) override {
    log.push_back("load " + key);
    std::move(reply).Run({});
  }
  void Add(const net::CanonicalCookie& cookie) override { Note("add ", net::AlloyCookieOperation::kAdd, cookie); }
  void UpdateAccessTime(const net::CanonicalCookie& cookie) override {
    Note("access ", net::AlloyCookieOperation::kUpdateAccessTime, cookie);
  }
  void Delete(const net::CanonicalCookie& cookie) override {
    Note("delete ", net::AlloyCookieOperation::kDelete, cookie);
  }
  void Flush(FlushCallback reply) override { log.push_back("flush"); std::move(reply).Run(); }

  std::vector<std::string> log;
  net::AlloyCookieChanges changes;

 private:
  void Note(const char* what, net::AlloyCookieOperation operation, const net::CanonicalCookie& cookie) {
    log.push_back(what + cookie.Name() + "=" + cookie.Value());
    changes.emplace_back(operation, cookie);
  }
  Cookies stored_;
  mojo::Receiver<network::mojom::AlloyCookieStore> receiver_{this};
};

// The cookie jar of the network process.
class CookieJar {
 public:
  explicit CookieJar(mojo::PendingRemote<network::mojom::AlloyCookieStore> store)
      : jar_(base::MakeRefCounted<network::AlloyCookieClient>(std::move(store)), /*net_log=*/nullptr) {}
  void Set(const GURL& url, const net::CanonicalCookie& cookie) {
    base::test::TestFuture<net::CookieAccessResult> set;
    jar_.SetCanonicalCookieAsync(std::make_unique<net::CanonicalCookie>(cookie), url,
        net::CookieOptions::MakeAllInclusive(), set.GetCallback(), std::nullopt);
    EXPECT_TRUE(set.Get().status.IsInclude());
  }
  Expected All() {
    base::test::TestFuture<const Cookies&> all;
    jar_.GetAllCookiesAsync(all.GetCallback());
    return Values(all.Get());
  }

 private:
  net::CookieMonster jar_;
};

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
    files_->SetDamageObserver([post = base::BindPostTaskToCurrentDefault(base::BindLambdaForTesting(
        [this](const std::string& domain) { damaged_.push_back(domain); }))](const std::string& domain) {
      post.Run(domain);
    });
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
    return ReadCopy([](mojo::PendingRemote<network::mojom::AlloyCookieStore> store) {
      mojo::Remote<network::mojom::AlloyCookieStore> pipe(std::move(store));
      Loaded loaded;
      pipe->Load(loaded.GetCallback());
      return Values(loaded.Get());
    });
  }
  // The same, as the cookie jar of the next process has it.
  Expected JarOfCopy() {
    return ReadCopy([](mojo::PendingRemote<network::mojom::AlloyCookieStore> store) {
      return CookieJar(std::move(store)).All();
    });
  }
  Expected ReadCopy(
      base::FunctionRef<Expected(mojo::PendingRemote<network::mojom::AlloyCookieStore>)> read) {
    const auto copy = temp_.GetPath().AppendASCII("copy" + std::to_string(++copies_));
    EXPECT_TRUE(base::CopyDirectory(path(), copy, true));
    std::shared_ptr<RecordFileSystem> files;
    EXPECT_EQ(FileStatus::kOk, RecordFileSystem::Open(copy, TestKey(), &files));
    auto stores = base::MakeRefCounted<RecordStores>(files,
        base::BindRepeating([](FileStatus) { ADD_FAILURE() << "error in the copy"; }));
    auto cookies = base::MakeRefCounted<RecordCookieStore>(stores);
    const auto result = read(cookies->Bind());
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
  std::vector<std::string> damaged_;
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

TEST_F(RecordCookieStoreTest, CountsTheCookiesOfOneSite) {
  const auto embedded = CookieOptions{.partition = net::CookiePartitionKey::FromURLForTesting(
      ip_, net::CookiePartitionKey::AncestorChainBit::kCrossSite)};
  const Cookies cookies{Cookie(a_, "one", "x"), Cookie(GURL("https://sub.alpha.test/"), "two", "x"),
                        Cookie(a_, "session", "x", {.persistent = false}), Cookie(ip_, "other", "x"),
                        Cookie(a_, "embedded", "x", embedded)};
  const auto counts = CountCookies(cookies, "alpha.test");
  EXPECT_EQ(2, counts.stored);
  EXPECT_EQ(1, counts.session);
  EXPECT_EQ(1, CountCookies(cookies, "127.0.0.1").stored);
  EXPECT_EQ(0, CountCookies(cookies, "").stored + CountCookies(cookies, "missing.test").session);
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

// A process can be killed after any message, and what is saved then is what stays.
TEST_F(RecordCookieStoreTest, ARenewedCookieIsTheOldOrTheNewOneAfterEveryMessage) {
  const GURL other_port("https://www.alpha.test:8443/");
  auto stored = Cookie(a_, "login", "0");
  pipe_->Add(stored);
  Flush();
  int renewals = 0;
  // The row stays, then the port of the source changes, and then it changes back.
  for (const GURL& url : {a_, other_port, other_port, a_}) {
    SCOPED_TRACE(++renewals);
    tasks_.FastForwardBy(base::Minutes(5));
    const auto renewed = Cookie(url, "login", base::NumberToString(renewals));
    const Expected before{{"www.alpha.test login", stored.Value()}},
        after{{"www.alpha.test login", renewed.Value()}};
    Messages messages({stored});
    {
      CookieJar jar(messages.Bind());
      EXPECT_EQ(before, jar.All());
      jar.Set(url, renewed);
      EXPECT_EQ(after, jar.All());
      tasks_.RunUntilIdle();
    }
    tasks_.RunUntilIdle();
    ASSERT_FALSE(messages.changes.empty());
    for (const auto& [operation, cookie] : messages.changes) {
      switch (operation) {
        case net::AlloyCookieOperation::kAdd: pipe_->Add(cookie); break;
        case net::AlloyCookieOperation::kUpdateAccessTime: pipe_->UpdateAccessTime(cookie); break;
        case net::AlloyCookieOperation::kDelete: pipe_->Delete(cookie); break;
      }
      Flush();
      const auto left = JarOfCopy();
      EXPECT_TRUE(left == before || left == after) << left.size() << " cookies";
    }
    EXPECT_EQ(after, LoadCopy());
    stored = renewed;
  }
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordCookieStoreTest, AnAdditionReplacesTheStoredCookie) {
  pipe_->Add(Cookie(a_, "name", "one"));
  pipe_->Add(Cookie(a_, "name", "two"));
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test name", "two"}}), LoadCopy());
  pipe_->Add(Cookie(a_, "name", "three"));
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test name", "three"}}), LoadCopy());
  Reopen();
  // While the database is still being opened.
  auto shard = OpenShard(a_);
  pipe_->Add(Cookie(a_, "name", "four"));
  pipe_.FlushForTesting();
  shard = nullptr;
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test name", "four"}}), LoadCopy());
  EXPECT_TRUE(errors_.empty());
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
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
  EXPECT_EQ(before.size(), DiskContent().size());
  Reopen();
  const auto shard = OpenShard(a_);
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, files_->Stat(shard->capability(), StorePurpose::kCookies, "Cookies", &info));
  EXPECT_EQ(garbage.size(), info.length);
}

// One damaged site must not keep the cookies of all others waiting. It has no answer
// itself before its requests are refused, and what it had stored is not touched.
TEST_F(RecordCookieStoreTest, TheOtherSitesHaveTheirCookiesBesideADamagedOne) {
  pipe_->Add(Cookie(a_, "login", "alpha"));
  pipe_->Add(Cookie(b_, "login", "beta"));
  pipe_->Add(Cookie(ip_, "login", "ip"));
  Reopen();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  const auto directory = path().AppendASCII(ObjectName(record.directory));
  const auto whole = DiskContent();
  for (auto [name, content] : whole) {
    if (!directory.IsParent(name)) continue;
    content[content.size() / 2] ^= 1;
    ASSERT_TRUE(base::WriteFile(name, content));
  }
  Loaded all, damaged, again;
  pipe_->Load(all.GetCallback());
  pipe_->LoadForKey("alpha.test", damaged.GetCallback());
  EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(LoadKey("beta.test")));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_FALSE(damaged.IsReady());
  EXPECT_FALSE(all.IsReady());
  cookies_->LeaveOut("alpha.test", base::DoNothing());
  EXPECT_EQ((Expected{{"127.0.0.1 login", "ip"}}), Values(all.Take()));
  EXPECT_TRUE(damaged.Take().empty());
  pipe_->LoadForKey("alpha.test", again.GetCallback());
  EXPECT_TRUE(again.Take().empty());
  // A change of its cookies is not saved, and the others are.
  pipe_->Add(Cookie(a_, "login", "new"));
  pipe_->Add(Cookie(b_, "login", "new"));
  Flush();
  for (const auto& [name, content] : DiskContent()) {
    if (directory.IsParent(name)) {
      EXPECT_NE(whole.at(name), content);
    }
  }
  EXPECT_TRUE(errors_.empty());
  // The next process with the files put back.
  EXPECT_TRUE(CloseStores());
  cookies_ = nullptr;
  stores_ = nullptr;
  tasks_.RunUntilIdle();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  files_.reset();
  for (const auto& [name, content] : whole) {
    if (directory.IsParent(name)) {
      ASSERT_TRUE(base::WriteFile(name, content));
    }
  }
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
  MakeStores();
  EXPECT_EQ((Expected{{"www.alpha.test login", "alpha"}, {"beta.test login", "new"}, {"127.0.0.1 login", "ip"}}),
            Values(LoadAll()));
}

// The jar takes the answer about all sites as complete. As long as a request to the damaged
// one can still leave, it would go without its cookies.
TEST_F(RecordCookieStoreTest, TheAnswerAboutAllSitesWaitsUntilADamagedOneIsRefused) {
  pipe_->Add(Cookie(a_, "login", "alpha"));
  pipe_->Add(Cookie(b_, "login", "beta"));
  Reopen();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  files_->ReportDamage(record.id);
  Loaded all;
  pipe_->Load(all.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(all.IsReady());
  cookies_->LeaveOut("alpha.test", base::DoNothing());
  EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(all.Take()));
  EXPECT_TRUE(errors_.empty());
}

// A page of the damaged site can be the first to ask, before anybody asks for all.
TEST_F(RecordCookieStoreTest, AQuestionAboutADamagedSiteLeavesTheOthersTheirAnswers) {
  pipe_->Add(Cookie(a_, "login", "alpha"));
  pipe_->Add(Cookie(b_, "login", "beta"));
  Reopen();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  files_->ReportDamage(record.id);
  Loaded damaged, all;
  pipe_->LoadForKey("alpha.test", damaged.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(damaged.IsReady());
  pipe_->Load(all.GetCallback());
  EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(LoadKey("beta.test")));
  cookies_->LeaveOut("alpha.test", base::DoNothing());
  EXPECT_TRUE(damaged.Take().empty());
  EXPECT_TRUE(all.Take().empty());
  EXPECT_TRUE(errors_.empty());
}

// The user deletes the site before its requests are refused, so nobody ever says that they
// are. Whoever has asked is still there, and so is everybody who waits for all sites.
TEST_F(RecordCookieStoreTest, QuestionsGoOnWhenADamagedSiteIsDeletedBeforeItIsRefused) {
  for (const bool found_first : {true, false}) {
    SCOPED_TRACE(found_first);
    pipe_->Add(Cookie(a_, "login", "old"));
    pipe_->Add(Cookie(b_, "login", "beta"));
    Reopen();
    Loaded own, all;
    if (!found_first) {
      // The answer from the old database, or that it is closed, is still on its way.
      pipe_->LoadForKey("alpha.test", own.GetCallback());
      pipe_.FlushForTesting();
    }
    RecordInfo record;
    ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
    files_->ReportDamage(record.id);
    if (found_first) {
      pipe_->LoadForKey("alpha.test", own.GetCallback());
      pipe_->Load(all.GetCallback());
      tasks_.RunUntilIdle();
      EXPECT_FALSE(own.IsReady());
      EXPECT_FALSE(all.IsReady());
    }
    RecordDeletion deletion;
    ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
    cookies_->Readmit("alpha.test");
    if (!found_first) pipe_->Load(all.GetCallback());
    // Nobody asks again before they are answered: that would start the reading anew.
    tasks_.RunUntilIdle();
    ASSERT_TRUE(own.IsReady());
    ASSERT_TRUE(all.IsReady());
    EXPECT_TRUE(own.Take().empty());
    EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(all.Take()));
    EXPECT_TRUE(LoadKey("alpha.test").empty());
    // What the site stores from now on is saved and found again.
    pipe_->Add(Cookie(a_, "login", "new"));
    Flush();
    EXPECT_EQ((Expected{{"www.alpha.test login", "new"}, {"beta.test login", "beta"}}), LoadCopy());
    EXPECT_TRUE(errors_.empty());
  }
}

// The second time is a new one: that the first was refused answers nothing.
TEST_F(RecordCookieStoreTest, ASiteThatIsDamagedAgainIsHeldAgain) {
  for (const bool refused_first : {true, false}) {
    SCOPED_TRACE(refused_first);
    pipe_->Add(Cookie(b_, "login", "beta"));
    pipe_->Add(Cookie(a_, "login", "old"));
    Reopen();
    const auto damage = [&] {
      RecordInfo record;
      ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &record));
      files_->ReportDamage(record.id);
    };
    damage();
    Loaded first, held, all;
    pipe_->LoadForKey("alpha.test", first.GetCallback());
    tasks_.RunUntilIdle();
    EXPECT_FALSE(first.IsReady());
    if (refused_first) {
      cookies_->LeaveOut("alpha.test", base::DoNothing());
      EXPECT_TRUE(first.Take().empty());
    }
    RecordInfo record;
    RecordDeletion deletion;
    ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
    ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
    // The new record is damaged before anything else has a turn.
    damage();
    cookies_->Readmit("alpha.test");
    // Another process of the jar asks, which has heard no answer yet.
    pipe_.reset();
    pipe_.Bind(cookies_->Bind());
    pipe_->Load(all.GetCallback());
    pipe_->LoadForKey("alpha.test", held.GetCallback());
    EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(LoadKey("beta.test")));
    tasks_.RunUntilIdle();
    EXPECT_FALSE(held.IsReady());
    EXPECT_FALSE(all.IsReady());
    cookies_->LeaveOut("alpha.test", base::DoNothing());
    EXPECT_TRUE(held.Take().empty());
    EXPECT_TRUE(all.Take().empty());
    // For the next round.
    ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
    ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
    cookies_->Readmit("alpha.test");
  }
  EXPECT_TRUE(errors_.empty());
}

// The network process ends while a question is held. The next one starts from the same
// state, whatever has happened to the site between them.
TEST_F(RecordCookieStoreTest, AHeldQuestionEndsWithItsPipe) {
  for (const bool deleted_between : {true, false}) {
    SCOPED_TRACE(deleted_between);
    pipe_->Add(Cookie(a_, "login", "old"));
    pipe_->Add(Cookie(b_, "login", "beta"));
    Reopen();
    RecordInfo record;
    ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
    files_->ReportDamage(record.id);
    Loaded lost, held, all;
    pipe_->LoadForKey("alpha.test", lost.GetCallback());
    tasks_.RunUntilIdle();
    pipe_.reset();
    RecordDeletion deletion;
    if (deleted_between) {
      ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
      cookies_->Readmit("alpha.test");
    }
    pipe_.Bind(cookies_->Bind());
    pipe_->Load(all.GetCallback());
    pipe_->LoadForKey("alpha.test", held.GetCallback());
    tasks_.RunUntilIdle();
    EXPECT_FALSE(lost.IsReady());
    EXPECT_EQ(deleted_between, held.IsReady());
    EXPECT_EQ(deleted_between, all.IsReady());
    if (!deleted_between) cookies_->LeaveOut("alpha.test", base::DoNothing());
    EXPECT_TRUE(held.Take().empty());
    EXPECT_EQ((Expected{{"beta.test login", "beta"}}), Values(all.Take()));
  }
  EXPECT_TRUE(errors_.empty());
}

// Found while its database is open, by another store or by a save.
TEST_F(RecordCookieStoreTest, DamageBelowAnOpenDatabaseHoldsUpNobody) {
  EXPECT_TRUE(LoadAll().empty());
  pipe_->Add(Cookie(a_, "one", "1"));
  pipe_->Add(Cookie(b_, "one", "1"));
  Flush();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  files_->ReportDamage(record.id);
  pipe_->Add(Cookie(a_, "two", "2"));
  pipe_->Add(Cookie(b_, "two", "2"));
  Flush();
  EXPECT_TRUE(errors_.empty());
  cookies_->LeaveOut("alpha.test", base::DoNothing());
  pipe_->Add(Cookie(b_, "three", "3"));
  Flush();
  EXPECT_EQ((Expected{{"www.alpha.test one", "1"}, {"beta.test one", "1"}, {"beta.test two", "2"},
                      {"beta.test three", "3"}}), LoadCopy());
  // Deleted, it is a site like any other.
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
  cookies_->Readmit("alpha.test");
  pipe_->Add(Cookie(a_, "again", "4"));
  Flush();
  const auto stored = LoadCopy();
  EXPECT_EQ(4u, stored.size());
  EXPECT_EQ("4", stored.at("www.alpha.test again"));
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
    auto stores = base::MakeRefCounted<RecordStores>(files, base::BindPostTaskToCurrentDefault(
        base::BindLambdaForTesting([&](FileStatus) { ADD_FAILURE() << "only the site is damaged"; })));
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
      RecordInfo closed;
      ASSERT_EQ(FileStatus::kOk, files->ResolveRecord(a_, url::Origin::Create(a_), false, &closed));
      EXPECT_TRUE(closed.damaged);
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
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
  EXPECT_EQ(before, DiskContent());
}

class AlloyCookieClientTest : public testing::Test {
 protected:
  using Log = std::vector<std::string>;
  // What has been sent when everything that was started has ended.
  Log Sent() {
    tasks_.RunUntilIdle();
    return std::exchange(messages_.log, {});
  }
  base::test::TaskEnvironment tasks_;
  Messages messages_;
  scoped_refptr<network::AlloyCookieClient> client_ =
      base::MakeRefCounted<network::AlloyCookieClient>(messages_.Bind());
  const GURL url_{"https://alpha.test/"}, other_port_{"https://alpha.test:8443/"};
  const net::CanonicalCookie old_ = Cookie(url_, "login", "old"), new_ = Cookie(url_, "login", "new");
};

TEST_F(AlloyCookieClientTest, ARenewalIsOneAddition) {
  client_->DeleteCookie(old_);
  client_->AddCookie(new_);
  EXPECT_EQ(Log{"add login=new"}, Sent());
  // Each task by itself.
  client_->DeleteCookie(new_);
  EXPECT_EQ(Log{"delete login=new"}, Sent());
  client_->AddCookie(old_);
  EXPECT_EQ(Log{"add login=old"}, Sent());
}

TEST_F(AlloyCookieClientTest, ARenewalWithAnotherKeyAddsBeforeItDeletes) {
  client_->DeleteCookie(old_);
  client_->AddCookie(Cookie(other_port_, "login", "moved"));
  EXPECT_EQ((Log{"add login=moved", "delete login=old"}), Sent());
}

TEST_F(AlloyCookieClientTest, TheLastStateOfATaskIsSent) {
  client_->AddCookie(new_);
  client_->DeleteCookie(new_);
  EXPECT_EQ(Log{"delete login=new"}, Sent());
  client_->DeleteCookie(Cookie(url_, "gone", "x"));
  client_->UpdateCookieAccessTime(Cookie(url_, "read", "x"));
  client_->DeleteCookie(old_);
  client_->AddCookie(new_);
  client_->UpdateCookieAccessTime(new_);
  client_->UpdateCookieAccessTime(new_);
  EXPECT_EQ((Log{"add login=new", "access read=x", "access login=new", "delete gone=x"}), Sent());
}

TEST_F(AlloyCookieClientTest, EveryOtherMessageComesAfterTheChangesBeforeIt) {
  const auto renew = [&] {
    client_->DeleteCookie(old_);
    client_->AddCookie(new_);
  };
  renew();
  client_->Flush(base::DoNothing());
  client_->DeleteCookie(new_);
  EXPECT_EQ((Log{"add login=new", "flush", "delete login=new"}), Sent());
  renew();
  client_->Load(base::DoNothing(), net::NetLogWithSource());
  EXPECT_EQ((Log{"add login=new", "load"}), Sent());
  renew();
  client_->LoadCookiesForKey("alpha.test", base::DoNothing());
  EXPECT_EQ((Log{"add login=new", "load alpha.test"}), Sent());
  // The jar ends in the task of its last change.
  renew();
  client_ = nullptr;
  EXPECT_EQ(Log{"add login=new"}, Sent());
}

// The native cookie database as a site record uses it, on plain files.
class RecordCookieDatabaseTest : public testing::Test {
 protected:
  class PlainFiles final : public net::AlloyStoreFiles {
   public:
    sql::DatabaseOptions Options() const override { return sql::DatabaseOptions(); }
    void OnFailure(int error) override { ADD_FAILURE() << error; }
    void OnDiskFull() override { ADD_FAILURE(); }

   private:
    ~PlainFiles() override = default;
  };
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    Open();
  }
  void TearDown() override {
    store_ = nullptr;
    tasks_.RunUntilIdle();
  }
  // Changes are only written to a database that has been opened by a load.
  Expected Open() {
    store_ = base::MakeRefCounted<net::SQLitePersistentCookieStore>(
        temp_.GetPath().AppendASCII("Cookies"), base::SequencedTaskRunner::GetCurrentDefault(),
        database_runner_, /*restore_old_session_cookies=*/false, nullptr,
        /*enable_exclusive_access=*/false, base::MakeRefCounted<PlainFiles>());
    base::test::TestFuture<std::vector<std::unique_ptr<net::CanonicalCookie>>> loaded;
    store_->Load(loaded.GetCallback(), net::NetLogWithSource());
    Cookies cookies;
    for (auto& cookie : loaded.Take()) cookies.push_back(*cookie);
    return Values(cookies);
  }
  Expected Reopen() {
    store_ = nullptr;
    tasks_.RunUntilIdle();
    return Open();
  }
  void Commit() {
    base::test::TestFuture<void> committed;
    store_->Flush(committed.GetCallback());
    ASSERT_TRUE(committed.Wait());
  }
  net::CanonicalCookie Value(const char* value) { return Cookie(url_, "name", value); }

  base::test::TaskEnvironment tasks_;
  base::ScopedTempDir temp_;
  const scoped_refptr<base::SequencedTaskRunner> database_runner_ =
      base::ThreadPool::CreateSequencedTaskRunner({base::MayBlock()});
  scoped_refptr<net::SQLitePersistentCookieStore> store_;
  const GURL url_{"https://alpha.test/"};
};

TEST_F(RecordCookieDatabaseTest, AnAdditionReplacesTheRow) {
  store_->AddCookie(Value("one"));
  Commit();
  store_->AddCookie(Value("two"));
  EXPECT_EQ((Expected{{"alpha.test name", "two"}}), Reopen());
  // Queued together, with other operations of the row before and after.
  store_->UpdateCookieAccessTime(Value("two"));
  store_->AddCookie(Value("three"));
  store_->UpdateCookieAccessTime(Value("three"));
  store_->AddCookie(Value("four"));
  store_->UpdateCookieAccessTime(Value("four"));
  EXPECT_EQ((Expected{{"alpha.test name", "four"}}), Reopen());
  store_->DeleteCookie(Value("four"));
  store_->AddCookie(Value("five"));
  EXPECT_EQ((Expected{{"alpha.test name", "five"}}), Reopen());
}

TEST_F(RecordCookieDatabaseTest, ACommitBetweenQueuedOperationsKeepsACookie) {
  store_->AddCookie(Value("one"));
  Commit();
  // The port of the source is part of the row: both are there until the deletion.
  store_->AddCookie(Cookie(GURL("https://alpha.test:8443/"), "name", "moved"));
  Commit();
  store_->DeleteCookie(Value("one"));
  Commit();
  EXPECT_EQ((Expected{{"alpha.test name", "moved"}}), Reopen());
  store_->AddCookie(Value("two"));
  store_->DeleteCookie(Value("two"));
  Commit();
  store_->AddCookie(Value("three"));
  Commit();
  store_->AddCookie(Cookie(GURL("https://alpha.test:8443/"), "name", "four"));
  store_->DeleteCookie(Value("three"));
  EXPECT_EQ((Expected{{"alpha.test name", "four"}}), Reopen());
}

}  // namespace
}  // namespace alloy::site_records
