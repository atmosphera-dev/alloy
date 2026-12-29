// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/record_stores.h"

#include <atomic>
#include <optional>
#include <tuple>

#include "base/barrier_closure.h"
#include "base/files/file_path.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/callback_helpers.h"
#include "base/run_loop.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "sql/database.h"
#include "sql/statement.h"
#include "sql/test/test_helpers.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::site_records {
namespace {

constexpr auto kLimit = base::Seconds(2);

SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x47);
  return SecretKey(bytes);
}

// What a native store does: it owns the database together with the shard.
class NativeStore {
 public:
  explicit NativeStore(scoped_refptr<RecordShard> shard)
      : shard_(std::move(shard)),
        db_(shard_->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag) {}
  bool Put(const std::string& value) {
    if (!db_.is_open() && !(db_.Open(base::FilePath("/store")) &&
        db_.Execute("PRAGMA synchronous=FULL") &&
        db_.Execute("CREATE TABLE IF NOT EXISTS t(v TEXT)"))) return false;
    sql::Statement insert(db_.GetUniqueStatement("INSERT INTO t VALUES(?)"));
    insert.BindString(0, value);
    return insert.Run();
  }
  std::vector<std::string> Values() {
    std::vector<std::string> values;
    if (!db_.is_open() && !db_.Open(base::FilePath("/store"))) return {"unreadable"};
    sql::Statement select(db_.GetUniqueStatement("SELECT v FROM t ORDER BY rowid"));
    while (select.Step()) values.push_back(select.ColumnString(0));
    return values;
  }

 private:
  // Declared first: the database closes before the shard is released.
  scoped_refptr<RecordShard> shard_;
  sql::Database db_;
};

// Runs `step` once, before it accepts the next task. A test can so step in at the
// moment at which a store is told to close.
class SteppingRunner final : public base::SingleThreadTaskRunner {
 public:
  explicit SteppingRunner(scoped_refptr<base::SingleThreadTaskRunner> runner)
      : runner_(std::move(runner)) {}
  void StepIn(base::OnceClosure step) { step_ = std::move(step); }
  bool PostDelayedTask(const base::Location& from, base::OnceClosure task,
                       base::TimeDelta delay) override {
    if (step_) std::move(step_).Run();
    return runner_->PostDelayedTask(from, std::move(task), delay);
  }
  bool PostNonNestableDelayedTask(const base::Location& from, base::OnceClosure task,
                                  base::TimeDelta delay) override {
    return PostDelayedTask(from, std::move(task), delay);
  }
  bool RunsTasksInCurrentSequence() const override { return runner_->RunsTasksInCurrentSequence(); }

 private:
  ~SteppingRunner() override = default;
  const scoped_refptr<base::SingleThreadTaskRunner> runner_;
  base::OnceClosure step_;
};

class RecordStoresTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path(), TestKey(), {}, &files_));
    MakeStores();
  }
  base::FilePath path() const { return temp_.GetPath().AppendASCII("profile"); }
  void MakeStores() {
    stores_ = base::MakeRefCounted<RecordStores>(files_,
        base::BindLambdaForTesting([this](FileStatus status) { errors_.push_back(status); }));
  }
  void Reopen() {
    stores_ = nullptr;
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
    MakeStores();
  }
  using Result = base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>>;
  void Open(const GURL& url, Result& result, base::OnceClosure close = base::DoNothing(),
            StorePurpose purpose = StorePurpose::kCookies,
            RecordStores::Admission admission = RecordStores::Admission::kCreate) {
    stores_->Open(url, url::Origin::Create(url), purpose, admission, std::move(close),
                  result.GetCallback());
  }
  scoped_refptr<RecordShard> OpenNow(const GURL& url, StorePurpose purpose = StorePurpose::kCookies) {
    Result result;
    Open(url, result, base::DoNothing(), purpose);
    EXPECT_EQ(FileStatus::kOk, result.Get<0>());
    return std::get<1>(result.Take());
  }
  // Opens a store whose close request goes through the returned runner.
  scoped_refptr<SteppingRunner> OpenStepping(const GURL& url, scoped_refptr<RecordShard>* shard) {
    auto runner = base::MakeRefCounted<SteppingRunner>(base::SingleThreadTaskRunner::GetCurrentDefault());
    Result result;
    {
      base::SingleThreadTaskRunner::CurrentHandleOverrideForTesting stepping(runner);
      Open(url, result);
    }
    EXPECT_EQ(FileStatus::kOk, result.Get<0>());
    *shard = std::get<1>(result.Take());
    return runner;
  }
  bool HasRecord(const GURL& url) {
    RecordInfo record;
    return files_->ResolveRecord(url, url::Origin::Create(url), false, &record) == FileStatus::kOk;
  }
  // The coordinator's half of a deletion, as SitePrefStore runs it.
  base::UnguessableToken RetireKey(const GURL& url) {
    RecordInfo record;
    base::UnguessableToken ticket;
    EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
    EXPECT_EQ(FileStatus::kOk, files_->RetireRecordWithSettings(record.id, {}, &ticket));
    return ticket;
  }

  base::test::TaskEnvironment tasks_{base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  base::ScopedTempDir temp_;
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<RecordStores> stores_;
  std::vector<FileStatus> errors_;
  const GURL a_{"https://www.alpha.test/"}, b_{"https://beta.test/"};
};

TEST_F(RecordStoresTest, StoredValuesReopenInTheirOwnRecord) {
  EXPECT_TRUE(NativeStore(OpenNow(a_)).Put("alpha"));
  EXPECT_TRUE(NativeStore(OpenNow(b_)).Put("beta"));
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  Reopen();
  EXPECT_EQ(std::vector<std::string>{"alpha"}, NativeStore(OpenNow(GURL("http://alpha.test:81/"))).Values());
  EXPECT_EQ(std::vector<std::string>{"beta"}, NativeStore(OpenNow(b_)).Values());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordStoresTest, OnlyPrincipalsWithARecordAreAdmitted) {
  for (const char* url : {"http://localhost:8080/", "http://127.0.0.1/", "https://[::1]/"})
    EXPECT_TRUE(OpenNow(GURL(url))) << url;
  for (const char* url : {"about:blank", "data:text/html,x", "file:///tmp/x"}) {
    Result result;
    Open(GURL(url), result);
    EXPECT_EQ(FileStatus::kDenied, result.Get<0>()) << url;
  }
  Result opaque;
  stores_->Open(a_, url::Origin(), StorePurpose::kCookies, RecordStores::Admission::kCreate,
                base::DoNothing(), opaque.GetCallback());
  EXPECT_EQ(FileStatus::kDenied, opaque.Get<0>());
  EXPECT_FALSE(HasRecord(a_));
}

TEST_F(RecordStoresTest, ReadingAnUnknownSiteCreatesNoRecord) {
  Result result;
  Open(a_, result, base::DoNothing(), StorePurpose::kCookies, RecordStores::Admission::kExisting);
  EXPECT_EQ(FileStatus::kNotFound, result.Get<0>());
  EXPECT_FALSE(HasRecord(a_));
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordStoresTest, SecondOpenWaitsForTheFirstLeaseOfTheSameStoreOnly) {
  auto first = OpenNow(a_);
  Result second, third;
  Open(a_, second);
  Open(a_, third);
  EXPECT_TRUE(OpenNow(a_, StorePurpose::kDomStorage));
  EXPECT_TRUE(OpenNow(b_));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(second.IsReady());
  first = nullptr;
  ASSERT_EQ(FileStatus::kOk, second.Get<0>());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(third.IsReady());
  std::ignore = second.Take();
  EXPECT_EQ(FileStatus::kOk, third.Get<0>());
}

TEST_F(RecordStoresTest, DeletedSiteClosesItsStoresAndStartsEmptyLater) {
  bool closed = false, retired = false;
  Result opened, waiting;
  Open(a_, opened, base::BindLambdaForTesting([&] { closed = true; }));
  ASSERT_EQ(FileStatus::kOk, opened.Get<0>());
  auto store = std::make_optional<NativeStore>(std::get<1>(opened.Take()));
  ASSERT_TRUE(store->Put("deleted"));
  auto other = OpenNow(b_);
  Open(a_, waiting);
  const auto ticket = RetireKey(a_);
  stores_->Retire(a_, url::Origin::Create(a_), base::BindLambdaForTesting([&](bool closed) { retired = closed; }));
  EXPECT_EQ(FileStatus::kBusy, waiting.Get<0>());
  tasks_.RunUntilIdle();
  EXPECT_TRUE(closed);
  EXPECT_FALSE(retired);
  EXPECT_FALSE(store->Put("late"));
  // Until the deletion ends, no new record of this site can appear. That is known
  // at once, while the old store still has the site open.
  Result during, elsewhere;
  Open(a_, during);
  EXPECT_EQ(FileStatus::kBusy, during.Get<0>());
  Open(GURL("https://gamma.test/"), elsewhere);
  EXPECT_EQ(FileStatus::kOk, elsewhere.Get<0>());
  EXPECT_FALSE(retired);
  store.reset();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(retired);
  EXPECT_FALSE(HasRecord(a_));
  RecordDeletion result;
  ASSERT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &result));
  EXPECT_TRUE(other->capability().active());
  NativeStore fresh(OpenNow(a_));
  ASSERT_TRUE(fresh.Put("new"));
  EXPECT_EQ(std::vector<std::string>{"new"}, fresh.Values());
  EXPECT_TRUE(errors_.empty());
}

// The second store found its record just before the key was destroyed, and becomes
// open while the retirement tells the first one to close.
TEST_F(RecordStoresTest, OpenThatCrossesARetirementIsAskedToCloseToo) {
  scoped_refptr<RecordShard> first;
  auto runner = OpenStepping(a_, &first);
  bool closed = false, retired = false;
  Result crossing;
  Open(a_, crossing, base::BindLambdaForTesting([&] { closed = true; }), StorePurpose::kDomStorage);
  runner->StepIn(base::BindLambdaForTesting([&] {
    EXPECT_EQ(FileStatus::kOk, crossing.Get<0>());
  }));
  stores_->Retire(a_, url::Origin::Create(a_), base::BindLambdaForTesting([&](bool closed) { retired = closed; }));
  ASSERT_TRUE(crossing.IsReady());
  tasks_.RunUntilIdle();
  EXPECT_TRUE(closed);
  first = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_FALSE(retired);
  std::ignore = crossing.Take();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(retired);
}

TEST_F(RecordStoresTest, OpenThatCrossesTheCloseOfAnotherStoreIsRefused) {
  scoped_refptr<RecordShard> first;
  auto runner = OpenStepping(a_, &first);
  Result crossing;
  Open(b_, crossing);
  runner->StepIn(base::BindLambdaForTesting([&] {
    EXPECT_EQ(FileStatus::kDenied, crossing.Get<0>());
  }));
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  ASSERT_TRUE(crossing.IsReady());
  first = nullptr;
  EXPECT_TRUE(closed.Get());
}

TEST_F(RecordStoresTest, DeleteAllFenceRefusesKnownAndNewSites) {
  std::ignore = OpenNow(a_);
  base::UnguessableToken fence;
  ASSERT_EQ(FileStatus::kOk, files_->BeginSiteDeletion(&fence));
  for (const auto& url : {a_, b_}) {
    Result result;
    Open(url, result);
    EXPECT_EQ(FileStatus::kBusy, result.Get<0>());
  }
  EXPECT_FALSE(HasRecord(b_));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordStoresTest, CloseAllWaitsForEveryStoreAndRefusesTheRest) {
  int closing = 0;
  Result one, two, waiting, late;
  Open(a_, one, base::BindLambdaForTesting([&] { ++closing; }));
  Open(b_, two, base::BindLambdaForTesting([&] { ++closing; }));
  auto first = std::get<1>(one.Take());
  auto second = std::get<1>(two.Take());
  Open(a_, waiting);
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  EXPECT_EQ(FileStatus::kDenied, waiting.Get<0>());
  Open(GURL("https://gamma.test/"), late);
  EXPECT_EQ(FileStatus::kDenied, late.Get<0>());
  EXPECT_EQ(2, closing);
  // The keys are still there, so a closing store can save.
  EXPECT_TRUE(NativeStore(std::move(first)).Put("saved while closing"));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(closed.IsReady());
  second = nullptr;
  EXPECT_TRUE(closed.Get());
  Reopen();
  EXPECT_EQ(std::vector<std::string>{"saved while closing"}, NativeStore(OpenNow(a_)).Values());
}

TEST_F(RecordStoresTest, ASlowDiskGetsTheTimeItNeedsAndSilenceEndsTheWait) {
  Result one, two;
  Open(a_, one);
  Open(b_, two);
  auto first = std::get<1>(one.Take());
  auto second = std::get<1>(two.Take());
  base::test::TestFuture<bool> closed;
  stores_->CloseAllWhileWriting(kLimit, closed.GetCallback());
  {
    NativeStore store(std::move(first));
    for (int round = 0; round < 10; ++round) {
      tasks_.FastForwardBy(kLimit * 0.7);
      ASSERT_FALSE(closed.IsReady()) << round;
      ASSERT_TRUE(store.Put("saved slowly"));
    }
  }
  tasks_.FastForwardBy(kLimit * 0.7);
  EXPECT_FALSE(closed.IsReady());
  // The other store writes nothing and does not end.
  tasks_.FastForwardBy(kLimit);
  ASSERT_TRUE(closed.IsReady());
  EXPECT_FALSE(closed.Get());
  second = nullptr;
}

TEST_F(RecordStoresTest, SleepCutsAWaitShortThatHasBegun) {
  auto open = OpenNow(a_);
  base::test::TestFuture<bool> closed, hurried;
  stores_->CloseAllWhileWriting(kLimit * 100, closed.GetCallback());
  tasks_.FastForwardBy(kLimit);
  EXPECT_FALSE(closed.IsReady());
  stores_->CloseAll(kLimit, hurried.GetCallback());
  tasks_.FastForwardBy(kLimit);
  ASSERT_TRUE(closed.IsReady());
  EXPECT_FALSE(closed.Get());
  EXPECT_FALSE(hurried.Get());
  open = nullptr;
}

// Changes of cookies that are still on their way exist nowhere else. The other stores
// use the same disk, so they are asked only when those are saved.
TEST_F(RecordStoresTest, CloseAllAsksTheOtherStoresAfterTheCookiesAreSaved) {
  auto cookies = stores_->AddSource(StorePurpose::kCookies);
  auto page = stores_->AddSource(StorePurpose::kDomStorage);
  std::vector<std::string> asked;
  Result cookie_store, dom_store, late_store;
  const auto close = [&](const char* name) {
    return base::BindLambdaForTesting([&asked, name] { asked.push_back(name); });
  };
  Open(a_, dom_store, close("dom"), StorePurpose::kDomStorage);
  Open(a_, cookie_store, close("cookies"));
  auto dom_shard = std::get<1>(dom_store.Take());
  auto cookie_shard = std::get<1>(cookie_store.Take());
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  // Opened by a page whose first change came with the lock.
  stores_->Open(b_, url::Origin::Create(b_), StorePurpose::kDomStorage,
                RecordStores::Admission::kCreate, close("late dom"), late_store.GetCallback(), page.get());
  auto late_shard = std::get<1>(late_store.Take());
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"cookies"}, asked);
  // The source of the pages does not count, only that of the cookies.
  page = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"cookies"}, asked);
  cookies = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"cookies", "dom", "late dom"}), asked);
  EXPECT_FALSE(closed.IsReady());
  cookie_shard = dom_shard = late_shard = nullptr;
  EXPECT_TRUE(closed.Get());
}

TEST_F(RecordStoresTest, CookiesThatAreNeverSavedDoNotCostTheOtherStoresTheirTime) {
  auto cookies = stores_->AddSource(StorePurpose::kCookies);
  int asked = 0;
  Result dom_store;
  Open(a_, dom_store, base::BindLambdaForTesting([&] { ++asked; }), StorePurpose::kDomStorage);
  NativeStore dom(std::get<1>(dom_store.Take()));
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  tasks_.FastForwardBy(kLimit / 2 - base::Milliseconds(1));
  EXPECT_EQ(0, asked);
  tasks_.FastForwardBy(base::Milliseconds(1));
  EXPECT_EQ(1, asked);
  // The keys are still there for the other half of the limit.
  EXPECT_TRUE(dom.Put("saved in time"));
  tasks_.FastForwardBy(kLimit / 2);
  EXPECT_FALSE(closed.Get());
  // The source ends too late to ask anyone again.
  cookies = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_EQ(1, asked);
}

TEST_F(RecordStoresTest, CloseAllGivesUpAtTheLimitAndLockThenRefusesTheStore) {
  NativeStore stuck(OpenNow(a_));
  ASSERT_TRUE(stuck.Put("committed"));
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  tasks_.FastForwardBy(kLimit - base::Milliseconds(1));
  EXPECT_FALSE(closed.IsReady());
  tasks_.FastForwardBy(base::Milliseconds(1));
  EXPECT_FALSE(closed.Get());
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  EXPECT_TRUE(files_->KeysClearedForTesting());
  EXPECT_FALSE(stuck.Put("too late"));
}

TEST_F(RecordStoresTest, RetirementsEndWhenCloseAllGivesUp) {
  auto stuck = OpenNow(a_), other = OpenNow(b_);
  base::test::TestFuture<bool> before, closed, after, unused_site;
  stores_->Retire(a_, url::Origin::Create(a_), before.GetCallback());
  // Alone it waits as long as it takes.
  tasks_.FastForwardBy(kLimit * 10);
  EXPECT_FALSE(before.IsReady());
  stores_->CloseAll(kLimit, closed.GetCallback());
  tasks_.FastForwardBy(kLimit - base::Milliseconds(1));
  EXPECT_FALSE(before.IsReady());
  tasks_.FastForwardBy(base::Milliseconds(1));
  EXPECT_FALSE(closed.Get());
  EXPECT_FALSE(before.Get());
  // The next site of a delete-all does not start to wait again.
  stores_->Retire(b_, url::Origin::Create(b_), after.GetCallback());
  EXPECT_FALSE(after.Get());
  const GURL unused("https://gamma.test/");
  stores_->Retire(unused, url::Origin::Create(unused), unused_site.GetCallback());
  EXPECT_TRUE(unused_site.Get());
}

TEST_F(RecordStoresTest, OpenThatCrossesCloseAllIsRefused) {
  Result result;
  Open(a_, result);
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  EXPECT_FALSE(closed.IsReady());
  EXPECT_EQ(FileStatus::kDenied, result.Get<0>());
  EXPECT_TRUE(closed.Get());
  EXPECT_FALSE(HasRecord(a_));
}

// Another process may still have changes on their way when the lock begins.
TEST_F(RecordStoresTest, CloseAllWaitsForASourceAndOpensStoresForItsLastChanges) {
  auto source = stores_->AddSource(StorePurpose::kCookies);
  ASSERT_TRUE(source);
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  EXPECT_FALSE(stores_->AddSource(StorePurpose::kCookies));
  Result refused, admitted;
  Open(a_, refused);
  EXPECT_EQ(FileStatus::kDenied, refused.Get<0>());
  bool asked = false;
  stores_->Open(a_, url::Origin::Create(a_), StorePurpose::kCookies, RecordStores::Admission::kCreate,
                base::BindLambdaForTesting([&] { asked = true; }), admitted.GetCallback(), source.get());
  ASSERT_EQ(FileStatus::kOk, admitted.Get<0>());
  tasks_.RunUntilIdle();
  EXPECT_TRUE(asked);
  source = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_FALSE(closed.IsReady());
  EXPECT_TRUE(NativeStore(std::get<1>(admitted.Take())).Put("last change"));
  EXPECT_TRUE(closed.Get());
  Reopen();
  EXPECT_EQ(std::vector<std::string>{"last change"}, NativeStore(OpenNow(a_)).Values());
}

TEST_F(RecordStoresTest, ASourceOpensNothingAfterTheLimit) {
  auto source = stores_->AddSource(StorePurpose::kCookies);
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  tasks_.FastForwardBy(kLimit);
  EXPECT_FALSE(closed.Get());
  Result late;
  stores_->Open(a_, url::Origin::Create(a_), StorePurpose::kCookies, RecordStores::Admission::kCreate,
                base::DoNothing(), late.GetCallback(), source.get());
  EXPECT_EQ(FileStatus::kDenied, late.Get<0>());
}

TEST_F(RecordStoresTest, FilesAreFoundWithoutOpeningAStore) {
  EXPECT_TRUE(NativeStore(OpenNow(a_)).Put("alpha"));
  std::ignore = OpenNow(b_);
  const auto lease = OpenNow(a_);
  const auto has = [&](const GURL& url) {
    return stores_->HasFile(url, url::Origin::Create(url), StorePurpose::kCookies, "store");
  };
  EXPECT_EQ(FileStatus::kOk, has(a_));
  EXPECT_EQ(FileStatus::kNotFound, has(b_));
  EXPECT_EQ(FileStatus::kNotFound, has(GURL("https://gamma.test/")));
  EXPECT_FALSE(HasRecord(GURL("https://gamma.test/")));
  std::vector<std::string> domains;
  std::vector<std::string> damaged;
  EXPECT_EQ(FileStatus::kOk, stores_->DomainsWithFile(StorePurpose::kCookies, "store", &domains, &damaged));
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, domains);
  EXPECT_TRUE(damaged.empty());
  // A damaged site is neither one with the file nor one without.
  lease->ReportError(FileStatus::kIntegrity);
  EXPECT_EQ(FileStatus::kIntegrity, has(a_));
  EXPECT_EQ(FileStatus::kNotFound, has(b_));
  domains.clear();
  EXPECT_EQ(FileStatus::kOk, stores_->DomainsWithFile(StorePurpose::kCookies, "store", &domains, &damaged));
  EXPECT_TRUE(domains.empty());
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordStoresTest, LastProfileReferenceOutlivesOpenStoresOnly) {
  bool released = false;
  const auto release = [&] { return base::BindLambdaForTesting([&] { released = true; }); };
  stores_->WhenUnused(kLimit, release());
  EXPECT_TRUE(released);
  released = false;
  auto store = std::make_optional<NativeStore>(OpenNow(a_));
  stores_->WhenUnused(kLimit, release());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(released);
  // Waiting does not close anything: another context may use the same profile.
  EXPECT_TRUE(store->Put("still open"));
  EXPECT_TRUE(OpenNow(b_));
  store.reset();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(released);
  released = false;
  auto stuck = OpenNow(a_);
  stores_->WhenUnused(kLimit, release());
  tasks_.FastForwardBy(kLimit);
  EXPECT_TRUE(released);
}

TEST_F(RecordStoresTest, DamageClosesTheSiteAndOnlyOtherFaultsReachTheOwner) {
  auto shard = OpenNow(a_), other = OpenNow(b_);
  for (const auto status : {FileStatus::kOk, FileStatus::kDenied, FileStatus::kBusy, FileStatus::kCancelled})
    shard->ReportError(status);
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(shard->capability().active());
  shard->ReportError(FileStatus::kIntegrity);
  EXPECT_FALSE(shard->capability().active());
  EXPECT_TRUE(other->capability().active());
  EXPECT_TRUE(files_->unlocked());
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(stores_->IsDamageOfSite(FileStatus::kIntegrity));
  // Its stores are refused with the reason, and those of others are not.
  shard = nullptr;
  other = nullptr;
  base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> refused;
  stores_->Open(a_, url::Origin::Create(a_), StorePurpose::kCookies, RecordStores::Admission::kCreate,
                base::DoNothing(), refused.GetCallback());
  EXPECT_EQ(FileStatus::kIntegrity, refused.Get<0>());
  EXPECT_TRUE(OpenNow(b_));
  EXPECT_TRUE(errors_.empty());
  stores_->ReportError(FileStatus::kIo, {});
  EXPECT_EQ(std::vector<FileStatus>{FileStatus::kIo}, errors_);
}

TEST_F(RecordStoresTest, AFailedPublicationIsNoSuccess) {
  auto shard = OpenNow(a_);
  EXPECT_EQ(FileStatus::kOk, stores_->Publish());
  files_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  std::shared_ptr<RecordFile> file;
  EXPECT_NE(FileStatus::kOk, files_->OpenFile(shard->capability(), shard->purpose(), "new",
                                              RecordOpen::kCreate, &file));
  EXPECT_NE(FileStatus::kOk, stores_->Publish());
  files_->SetFaultForTesting({});
  shard = nullptr;
}

TEST_F(RecordStoresTest, TwoSequencesWriteAtTheSameTime) {
  struct Writer {
    scoped_refptr<base::SequencedTaskRunner> runner;
    GURL url;
    StorePurpose purpose;
    std::string name;
  };
  // Two sites, and one site with two stores.
  std::vector<Writer> writers;
  for (const auto& [url, purpose, name] : std::vector<std::tuple<GURL, StorePurpose, std::string>>{
           {a_, StorePurpose::kCookies, "alpha-cookies"},
           {a_, StorePurpose::kDomStorage, "alpha-dom"},
           {b_, StorePurpose::kCookies, "beta-cookies"}})
    writers.push_back({base::ThreadPool::CreateSequencedTaskRunner(
        {base::MayBlock(), base::WithBaseSyncPrimitives()}), url, purpose, name});
  constexpr int kWrites = 6;
  std::atomic<size_t> open{0};
  base::WaitableEvent all_open;
  base::RunLoop done;
  auto finished = base::BarrierClosure(writers.size(), done.QuitClosure());
  for (const auto& writer : writers) {
    writer.runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&, writer] {
      stores_->Open(writer.url, url::Origin::Create(writer.url), writer.purpose,
          RecordStores::Admission::kCreate, base::DoNothing(), base::BindLambdaForTesting(
              [&, writer](FileStatus status, scoped_refptr<RecordShard> shard) {
                ASSERT_EQ(FileStatus::kOk, status);
                NativeStore store(std::move(shard));
                if (++open == writers.size()) all_open.Signal();
                all_open.Wait();
                for (int i = 0; i < kWrites; ++i)
                  EXPECT_TRUE(store.Put(writer.name + std::to_string(i)));
                finished.Run();
              }));
    }));
  }
  done.Run();
  tasks_.RunUntilIdle();
  Reopen();
  for (const auto& writer : writers) {
    std::vector<std::string> expected;
    for (int i = 0; i < kWrites; ++i) expected.push_back(writer.name + std::to_string(i));
    EXPECT_EQ(expected, NativeStore(OpenNow(writer.url, writer.purpose)).Values()) << writer.name;
  }
  EXPECT_TRUE(errors_.empty());
}

}  // namespace
}  // namespace alloy::site_records
