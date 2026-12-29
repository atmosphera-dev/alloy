// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/synchronization/waitable_event.h"
#include "base/system/sys_info.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "base/threading/thread.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/record_stores.h"
#include "components/services/storage/public/cpp/buckets/bucket_init_params.h"
#include "components/services/storage/public/cpp/buckets/constants.h"
#include "content/browser/buckets/bucket_context.h"
#include "content/browser/buckets/bucket_manager.h"
#include "content/browser/quota/alloy_record_buckets.h"
#include "content/public/test/browser_task_environment.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/base/schemeful_site.h"
#include "storage/browser/quota/quota_database.h"
#include "storage/browser/quota/quota_internals.mojom.h"
#include "storage/browser/quota/quota_manager.h"
#include "storage/browser/quota/quota_manager_proxy.h"
#include "storage/browser/quota/quota_settings.h"
#include "storage/browser/test/mock_special_storage_policy.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"
#include "third_party/blink/public/mojom/buckets/bucket_manager_host.mojom.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {
using storage::BucketInfo;
using storage::BucketInitParams;
using storage::QuotaDatabase;
using storage::QuotaError;

blink::StorageKey Key(const char* url) {
  return blink::StorageKey::CreateFirstParty(url::Origin::Create(GURL(url)));
}

// The native in-memory quota table on real encrypted records.
class RecordBucketsTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(Path(), ProfileKey(), {}, &files_));
    table_ = Table(files_);
  }
  base::FilePath Path() const { return temp_.GetPath().AppendASCII("profile"); }
  static SecretKey ProfileKey() {
    ObjectId bytes{};
    bytes.fill(0x47);
    return SecretKey(bytes);
  }
  std::unique_ptr<QuotaDatabase> Table(std::shared_ptr<RecordFileSystem> files) {
    auto table = std::make_unique<QuotaDatabase>(base::FilePath());
    table->SetAlloyBucketRecords(content::MakeAlloyRecordBuckets(
        base::MakeRefCounted<RecordStores>(std::move(files), base::BindRepeating(
            [](std::vector<FileStatus>* errors, FileStatus status) { errors->push_back(status); },
            &errors_)), policy_));
    return table;
  }
  void Restart() {
    table_.reset();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(Path(), ProfileKey(), &files_));
    table_ = Table(files_);
  }
  // What a new process would find if this one were killed now.
  std::vector<BucketInfo> AfterKill() {
    const auto copy = temp_.GetPath().AppendASCII("killed" + std::to_string(++copies_));
    EXPECT_TRUE(base::CopyDirectory(Path(), copy, true));
    std::shared_ptr<RecordFileSystem> files;
    EXPECT_EQ(FileStatus::kOk, RecordFileSystem::Open(copy, ProfileKey(), &files));
    auto table = Table(files);
    auto found = table->GetAllBuckets();
    EXPECT_TRUE(found.has_value());
    return {found->begin(), found->end()};
  }
  BucketInfo Make(const BucketInitParams& params) {
    auto made = table_->UpdateOrCreateBucket(params, 0);
    EXPECT_TRUE(made.has_value());
    return *made;
  }
  std::vector<BucketInfo> All() {
    auto found = table_->GetAllBuckets();
    EXPECT_TRUE(found.has_value());
    return {found->begin(), found->end()};
  }
  RecordInfo Record(const blink::StorageKey& key, FileStatus expected = FileStatus::kOk) {
    RecordInfo record;
    EXPECT_EQ(expected, files_->ResolveRecord(key.origin().GetURL(), key.origin(), false, &record));
    return record;
  }

  scoped_refptr<storage::MockSpecialStoragePolicy> policy_ =
      base::MakeRefCounted<storage::MockSpecialStoragePolicy>();
  base::test::TaskEnvironment environment_{base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  base::ScopedTempDir temp_;
  std::vector<FileStatus> errors_;
  std::shared_ptr<RecordFileSystem> files_;
  std::unique_ptr<QuotaDatabase> table_;
  int copies_ = 0;
};

TEST_F(RecordBucketsTest, DefaultAndNamedBucketsSurviveARestart) {
  const auto normal = Make(BucketInitParams::ForDefaultBucket(Key("https://www.alpha.test")));
  BucketInitParams params(Key("https://beta.test"), "inbox");
  params.expiration = base::Time::Now() + base::Days(30);
  params.persistent = true;
  params.quota = 4321;
  params.durability = blink::mojom::BucketDurability::kStrict;
  const auto named = Make(params);
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastModifiedTime(named.id, base::Time::Now()));
  Restart();
  const auto found = All();
  ASSERT_EQ(2u, found.size());
  auto again = table_->GetBucket(Key("https://beta.test"), "inbox");
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(named.id, again->id);
  EXPECT_EQ(params.expiration, again->expiration);
  EXPECT_TRUE(again->persistent);
  EXPECT_EQ(4321, again->quota);
  EXPECT_EQ(blink::mojom::BucketDurability::kStrict, again->durability);
  auto default_again = table_->GetBucket(Key("https://www.alpha.test"), storage::kDefaultBucketName);
  ASSERT_TRUE(default_again.has_value());
  EXPECT_EQ(normal.id, default_again->id);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, EveryAnsweredChangeSurvivesAKill) {
  const auto key = Key("https://alpha.test");
  const auto made = Make(BucketInitParams(key, "drafts"));
  auto killed = AfterKill();
  ASSERT_EQ(1u, killed.size());
  EXPECT_EQ(made.id, killed[0].id);
  const auto expiration = base::Time::Now() + base::Days(1);
  ASSERT_TRUE(table_->UpdateBucketExpiration(made.id, expiration).has_value());
  EXPECT_EQ(expiration, AfterKill().at(0).expiration);
  ASSERT_TRUE(table_->UpdateBucketPersistence(made.id, true).has_value());
  EXPECT_TRUE(AfterKill().at(0).persistent);
  ASSERT_TRUE(table_->DeleteBucketData(made.ToBucketLocator()).has_value());
  EXPECT_TRUE(AfterKill().empty());
  EXPECT_TRUE(All().empty());
}

TEST_F(RecordBucketsTest, TimesFollowWithTheNextCommit) {
  const auto made = Make(BucketInitParams::ForDefaultBucket(Key("https://alpha.test")));
  const auto later = base::Time::Now() + base::Hours(3);
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, later));
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastModifiedTime(made.id, later));
  table_->CommitNow();
  Restart();
  auto entry = table_->GetBucketInfoForTest(made.id);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(later, (*entry)->last_accessed);
  EXPECT_EQ(later, (*entry)->last_modified);
  EXPECT_EQ(1, (*entry)->use_count);
}

// A lock has to save them for all sites, and they only order evictions.
TEST_F(RecordBucketsTest, TimesOfAllSitesCostOnePublication) {
  std::vector<BucketInfo> made;
  for (const char* site : {"https://alpha.test", "https://beta.test", "https://gamma.test", "http://localhost"}) {
    made.push_back(Make(BucketInitParams::ForDefaultBucket(Key(site))));
    made.push_back(Make(BucketInitParams(Key(site), "drafts")));
  }
  int publications = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootRenamed) ++publications;
    return FileStatus::kOk;
  });
  const auto later = base::Time::Now() + base::Hours(3);
  for (const auto& bucket : made) {
    ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(bucket.id, later));
    ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastModifiedTime(bucket.id, later));
  }
  table_.reset();
  EXPECT_EQ(1, publications);
  files_->SetFaultForTesting({});
  EXPECT_EQ(made.size(), AfterKill().size());
  Restart();
  EXPECT_EQ(made.size(), All().size());
  for (const auto& bucket : made) {
    const auto saved = table_->GetBucketInfoForTest(bucket.id);
    ASSERT_TRUE(saved.has_value());
    EXPECT_EQ(later, (*saved)->last_accessed);
    EXPECT_EQ(later, (*saved)->last_modified);
  }
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, OtherKeysStayInMemory) {
  const auto alpha = url::Origin::Create(GURL("https://alpha.test"));
  using Ancestor = blink::mojom::AncestorChainBit;
  const std::vector<blink::StorageKey> keys = {
      blink::StorageKey::CreateWithNonce(alpha, base::UnguessableToken::Create()),
      blink::StorageKey::Create(alpha, net::SchemefulSite(GURL("https://beta.test")), Ancestor::kCrossSite),
      blink::StorageKey::Create(alpha, net::SchemefulSite(alpha), Ancestor::kCrossSite),
      blink::StorageKey::CreateFirstParty(url::Origin::Create(GURL("file:///page")))};
  for (const auto& key : keys) {
    const auto made = Make(BucketInitParams(key, "memory"));
    EXPECT_TRUE(table_->UpdateBucketPersistence(made.id, true).has_value()) << key.GetDebugString();
    EXPECT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, base::Time::Now()));
  }
  table_->CommitNow();
  EXPECT_EQ(keys.size(), All().size());
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
  Restart();
  EXPECT_TRUE(All().empty());
}

TEST_F(RecordBucketsTest, KeptIdsAreNeverReusedByOtherBuckets) {
  const auto kept = Make(BucketInitParams::ForDefaultBucket(Key("https://alpha.test")));
  Restart();
  const auto other = Make(BucketInitParams::ForDefaultBucket(Key("https://beta.test")));
  const auto memory = Make(BucketInitParams(blink::StorageKey::CreateWithNonce(
      url::Origin::Create(GURL("https://alpha.test")), base::UnguessableToken::Create()), "memory"));
  EXPECT_NE(kept.id, other.id);
  EXPECT_NE(kept.id, memory.id);
  EXPECT_NE(other.id, memory.id);
}

TEST_F(RecordBucketsTest, ExpiredBucketIsFoundAfterARestart) {
  BucketInitParams params(Key("https://alpha.test"), "short");
  params.expiration = base::Time::Now() + base::Minutes(5);
  const auto made = Make(params);
  Restart();
  environment_.FastForwardBy(base::Minutes(6));
  table_->SetAlreadyEvictedStaleStorageForTesting(true);
  auto expired = table_->GetExpiredBuckets(nullptr);
  ASSERT_TRUE(expired.has_value());
  ASSERT_EQ(1u, expired->size());
  EXPECT_EQ(made.id, expired->begin()->id);
  ASSERT_TRUE(table_->DeleteBucketData(made.ToBucketLocator()).has_value());
  Restart();
  EXPECT_TRUE(All().empty());
}

TEST_F(RecordBucketsTest, NothingComesBackAfterTheSiteWasDeleted) {
  const auto key = Key("https://alpha.test"), beta = Key("https://beta.test");
  const auto made = Make(BucketInitParams(key, "drafts"));
  Make(BucketInitParams::ForDefaultBucket(beta));
  base::UnguessableToken ticket;
  ASSERT_EQ(FileStatus::kOk, files_->RetireRecordWithSettings(Record(key).id, {}, &ticket));
  // Late work of pages that are still closing is refused, not a crash.
  EXPECT_FALSE(table_->UpdateOrCreateBucket(BucketInitParams(key, "late"), 0).has_value());
  EXPECT_FALSE(table_->UpdateOrCreateBucket(BucketInitParams::ForDefaultBucket(key), 0).has_value());
  BucketInitParams changed(key, "drafts");
  changed.persistent = true;
  EXPECT_FALSE(table_->UpdateOrCreateBucket(changed, 0).has_value());
  changed.persistent.reset();
  changed.expiration = base::Time::Now() + base::Days(1);
  EXPECT_FALSE(table_->UpdateOrCreateBucket(changed, 0).has_value());
  EXPECT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, base::Time::Now()));
  table_->CommitNow();
  // The row goes although its record is gone already.
  EXPECT_TRUE(table_->DeleteBucketData(made.ToBucketLocator()).has_value());
  RecordDeletion result;
  ASSERT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &result));
  EXPECT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, base::Time::Now()));
  table_->CommitNow();
  Record(key, FileStatus::kNotFound);
  Restart();
  ASSERT_EQ(1u, All().size());
  EXPECT_EQ(beta, All()[0].storage_key);
  Record(key, FileStatus::kNotFound);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, LateTimesNeitherRecreateARecordNorABucket) {
  const auto key = Key("https://alpha.test");
  const auto made = Make(BucketInitParams(key, "drafts"));
  RecordDeletion result;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(Record(key).id, [] {}, &result));
  // The row is still in the table: its deletion did not get here yet.
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, base::Time::Now()));
  table_->CommitNow();
  Record(key, FileStatus::kNotFound);
  // The site is visited again and starts with a new record.
  auto newer = Table(files_);
  ASSERT_TRUE(newer->UpdateOrCreateBucket(BucketInitParams::ForDefaultBucket(key), 0).has_value());
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, base::Time::Now()));
  table_->CommitNow();
  const auto found = AfterKill();
  ASSERT_EQ(1u, found.size());
  EXPECT_TRUE(found[0].is_default());
}

TEST_F(RecordBucketsTest, DeletingAllSitesRefusesNewBuckets) {
  const auto key = Key("https://alpha.test");
  Make(BucketInitParams(key, "drafts"));
  base::UnguessableToken fence;
  ASSERT_EQ(FileStatus::kOk, files_->BeginSiteDeletion(&fence));
  EXPECT_FALSE(table_->UpdateOrCreateBucket(BucketInitParams(key, "late"), 0).has_value());
  EXPECT_FALSE(table_->UpdateOrCreateBucket(
      BucketInitParams::ForDefaultBucket(Key("https://beta.test")), 0).has_value());
  EXPECT_EQ(1u, All().size());
  RecordDeletion result;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(Record(key).id, [] {}, &result));
  EXPECT_FALSE(table_->UpdateOrCreateBucket(BucketInitParams(key, "late"), 0).has_value());
  ASSERT_EQ(FileStatus::kOk, files_->EndSiteDeletion(fence));
  EXPECT_TRUE(AfterKill().empty());
  EXPECT_TRUE(table_->UpdateOrCreateBucket(BucketInitParams(key, "new"), 0).has_value());
  EXPECT_EQ(1u, AfterKill().size());
}

TEST_F(RecordBucketsTest, TwoTablesOfOneProfileKeepEachOthersBuckets) {
  const auto key = Key("https://alpha.test");
  const auto first = Make(BucketInitParams(key, "first"));
  auto newer = Table(files_);
  ASSERT_TRUE(newer->UpdateOrCreateBucket(BucketInitParams(key, "second"), 0).has_value());
  // The older context saves its times when it closes.
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(first.id, base::Time::Now()));
  table_.reset();
  EXPECT_EQ(2u, AfterKill().size());
}

TEST_F(RecordBucketsTest, TwoTablesNameTheSameFilesForOneBucket) {
  const auto key = Key("https://alpha.test");
  auto newer = Table(files_);
  // Both know the site before the bucket exists.
  EXPECT_TRUE(All().empty());
  ASSERT_TRUE(newer->GetAllBuckets().has_value());
  const auto first = Make(BucketInitParams(key, "drafts"));
  BucketInitParams params(key, "drafts");
  params.expiration = base::Time::Now() + base::Days(3);
  params.persistent = true;
  const auto second = newer->UpdateOrCreateBucket(params, 0);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(first.id, second->id);
  EXPECT_TRUE(second->persistent);
  EXPECT_EQ(params.expiration, second->expiration);
  const auto found = AfterKill();
  ASSERT_EQ(1u, found.size());
  EXPECT_EQ(first.id, found[0].id);
  EXPECT_TRUE(found[0].persistent);
}

TEST_F(RecordBucketsTest, BucketThatAnotherTableRemovedIsNotUsedAgain) {
  const auto key = Key("https://alpha.test");
  const auto old = Make(BucketInitParams(key, "drafts"));
  auto newer = Table(files_);
  ASSERT_TRUE(newer->GetBucket(key, "drafts").has_value());
  ASSERT_TRUE(table_->DeleteBucketData(old.ToBucketLocator()).has_value());
  const auto made = newer->UpdateOrCreateBucket(BucketInitParams(key, "drafts"), 0);
  ASSERT_TRUE(made.has_value());
  EXPECT_NE(old.id, made->id);
  const auto found = AfterKill();
  ASSERT_EQ(1u, found.size());
  EXPECT_EQ(made->id, found[0].id);
}

TEST_F(RecordBucketsTest, AnUpdateOfABucketThatAnotherTableRemovedFails) {
  const auto key = Key("https://alpha.test");
  const auto expiring = Make(BucketInitParams(key, "expiring")), persistent = Make(BucketInitParams(key, "persistent"));
  const auto kept = Make(BucketInitParams(key, "kept"));
  auto newer = Table(files_);
  ASSERT_TRUE(newer->GetBucketById(expiring.id).has_value());
  for (const auto& bucket : {expiring, persistent})
    ASSERT_TRUE(table_->DeleteBucketData(bucket.ToBucketLocator()).has_value());
  const auto expired = newer->UpdateBucketExpiration(expiring.id, base::Time::Now() + base::Days(1));
  ASSERT_FALSE(expired.has_value());
  EXPECT_EQ(QuotaError::kNotFound, expired.error().quota_error);
  const auto persisted = newer->UpdateBucketPersistence(persistent.id, true);
  ASSERT_FALSE(persisted.has_value());
  EXPECT_EQ(QuotaError::kNotFound, persisted.error().quota_error);
  // The table has learned of it, and goes on.
  EXPECT_FALSE(newer->GetBucketById(expiring.id).has_value());
  EXPECT_TRUE(newer->UpdateBucketPersistence(kept.id, true).has_value());
  EXPECT_TRUE(errors_.empty());
  const auto found = AfterKill();
  ASSERT_EQ(1u, found.size());
  EXPECT_EQ(kept.id, found[0].id);
}

// Tells when a table asks about a site, which is between reading its list and
// removing what is not on it.
class AskedPolicy final : public storage::MockSpecialStoragePolicy {
 public:
  bool IsStorageSessionOnly(const GURL& url) override {
    if (asked) std::move(asked).Run();
    return MockSpecialStoragePolicy::IsStorageSessionOnly(url);
  }
  base::OnceClosure asked;

 private:
  ~AskedPolicy() override = default;
};

TEST_F(RecordBucketsTest, BucketMadeWhileAnotherTableLoadsKeepsItsFiles) {
  const auto key = Key("https://alpha.test");
  Make(BucketInitParams(key, "first"));
  auto policy = base::MakeRefCounted<AskedPolicy>();
  const auto stores = base::MakeRefCounted<RecordStores>(files_, base::DoNothing());
  auto older = content::MakeAlloyRecordBuckets(stores, nullptr);
  auto newer = content::MakeAlloyRecordBuckets(stores, policy);
  const auto databases = files_->Capability(Record(key).id, StorePurpose::kIndexedDb);
  storage::AlloyBucketRecords::Row row;
  row.id = 4711;
  row.storage_key = key;
  row.name = "second";
  bool made = false;
  base::WaitableEvent done;
  base::Thread thread("older context");
  ASSERT_TRUE(thread.Start());
  policy->asked = base::BindLambdaForTesting([&] {
    thread.task_runner()->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
      made = older->Create(&row) &&
          files_->CreateDirectory(databases, StorePurpose::kIndexedDb, "4711") == FileStatus::kOk;
      done.Signal();
    }));
    // Without the lock it is made now. With it, it waits until the load is over.
    done.TimedWait(base::Seconds(1));
  });
  std::vector<storage::AlloyBucketRecords::Row> rows;
  EXPECT_TRUE(newer->Load(&rows));
  thread.Stop();
  EXPECT_TRUE(made);
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kOk, files_->Stat(databases, StorePurpose::kIndexedDb, "4711", &info));
  EXPECT_EQ(2u, AfterKill().size());
}

TEST_F(RecordBucketsTest, OlderTableChangesNothingButWhatItWasAskedFor) {
  const auto key = Key("https://alpha.test");
  const auto made = Make(BucketInitParams(key, "drafts"));
  auto newer = Table(files_);
  const auto expiration = base::Time::Now() + base::Days(3);
  ASSERT_TRUE(newer->UpdateBucketExpiration(made.id, expiration).has_value());
  ASSERT_TRUE(newer->UpdateBucketPersistence(made.id, true).has_value());
  const auto late = base::Time::Now() + base::Hours(2), early = late - base::Hours(1);
  ASSERT_EQ(QuotaError::kNone, newer->SetBucketLastAccessTime(made.id, late));
  newer->CommitNow();
  // The older context saves its times when it closes.
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(made.id, early));
  ASSERT_EQ(QuotaError::kNone, table_->SetBucketLastModifiedTime(made.id, late));
  table_->CommitNow();
  std::vector<storage::AlloyBucketRecords::Row> rows;
  auto records = content::MakeAlloyRecordBuckets(
      base::MakeRefCounted<RecordStores>(files_, base::DoNothing()), policy_);
  ASSERT_TRUE(records->Load(&rows));
  ASSERT_EQ(1u, rows.size());
  EXPECT_TRUE(rows[0].persistent);
  EXPECT_EQ(expiration, rows[0].expiration);
  EXPECT_EQ(late, rows[0].last_accessed);
  EXPECT_EQ(late, rows[0].last_modified);
  // A change of one field leaves the others alone, too.
  const auto sooner = base::Time::Now() + base::Days(1);
  ASSERT_TRUE(table_->UpdateBucketExpiration(made.id, sooner).has_value());
  const auto found = AfterKill();
  ASSERT_EQ(1u, found.size());
  EXPECT_TRUE(found[0].persistent);
  EXPECT_EQ(sooner, found[0].expiration);
}

TEST_F(RecordBucketsTest, LockedProfileRefusesInsteadOfAnsweringWithNothing) {
  const auto made = Make(BucketInitParams::ForDefaultBucket(Key("https://alpha.test")));
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  EXPECT_FALSE(table_->UpdateBucketPersistence(made.id, true).has_value());
  EXPECT_FALSE(table_->DeleteBucketData(made.ToBucketLocator()).has_value());
  EXPECT_FALSE(Table(files_)->GetAllBuckets().has_value());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, SessionOnlySitesLeaveNoBuckets) {
  const auto session = Key("https://alpha.test"), normal = Key("https://beta.test");
  policy_->AddSessionOnly(session.origin().GetURL());
  Make(BucketInitParams::ForDefaultBucket(session));
  const auto named = Make(BucketInitParams(session, "drafts"));
  Make(BucketInitParams::ForDefaultBucket(normal));
  EXPECT_TRUE(table_->UpdateBucketPersistence(named.id, true).has_value());
  EXPECT_EQ(QuotaError::kNone, table_->SetBucketLastAccessTime(named.id, base::Time::Now()));
  table_->CommitNow();
  EXPECT_EQ(3u, All().size());
  Record(session, FileStatus::kNotFound);
  Restart();
  ASSERT_EQ(1u, All().size());
  EXPECT_EQ(normal, All()[0].storage_key);
}

TEST_F(RecordBucketsTest, SiteThatBecameSessionOnlyLosesItsBucketsAtTheNextStart) {
  const auto key = Key("https://alpha.test");
  Make(BucketInitParams(key, "drafts"));
  // As after a kill: nothing ran between the change and the next start.
  const auto copy = temp_.GetPath().AppendASCII("changed");
  ASSERT_TRUE(base::CopyDirectory(Path(), copy, true));
  policy_->AddSessionOnly(key.origin().GetURL());
  std::shared_ptr<RecordFileSystem> files;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(copy, ProfileKey(), &files));
  auto found = Table(files)->GetAllBuckets();
  ASSERT_TRUE(found.has_value());
  EXPECT_TRUE(found->empty());
  policy_->RemoveSessionOnly(key.origin().GetURL());
  found = Table(files)->GetAllBuckets();
  ASSERT_TRUE(found.has_value());
  EXPECT_TRUE(found->empty());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, DatabasesWithoutAKeptBucketAreRemovedBeforeTheFirstUse) {
  const auto key = Key("https://alpha.test");
  const auto kept = Make(BucketInitParams(key, "kept"));
  const auto capability = files_->Capability(Record(key).id, StorePurpose::kIndexedDb);
  for (const std::string& directory : {base::NumberToString(kept.id.value()), std::string("1234")}) {
    ASSERT_EQ(FileStatus::kOk, files_->CreateDirectory(capability, StorePurpose::kIndexedDb, directory));
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, files_->OpenFile(capability, StorePurpose::kIndexedDb, directory + "/db",
                                                RecordOpen::kCreate, &file));
    ASSERT_EQ(FileStatus::kOk, file->Close());
  }
  const auto directories = [&](const RecordCapability& record) {
    std::vector<RecordDirectoryEntry> entries;
    EXPECT_EQ(FileStatus::kOk, files_->List(record, StorePurpose::kIndexedDb, "", &entries));
    return entries.size();
  };
  EXPECT_EQ(2u, directories(capability));
  Restart();
  EXPECT_EQ(1u, All().size());
  EXPECT_EQ(1u, directories(files_->Capability(Record(key).id, StorePurpose::kIndexedDb)));
  // The same for a site that has become session-only.
  Restart();
  policy_->AddSessionOnly(key.origin().GetURL());
  EXPECT_TRUE(All().empty());
  EXPECT_EQ(0u, directories(files_->Capability(Record(key).id, StorePurpose::kIndexedDb)));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordBucketsTest, ChangedSessionOnlySettingIsFollowedWhileOpen) {
  const auto key = Key("https://alpha.test");
  const auto on_disk = [&] {
    // The copy is read without the setting, so it shows everything there is.
    policy_->RemoveSessionOnly(key.origin().GetURL());
    return AfterKill();
  };
  const auto used = Make(BucketInitParams(key, "used")), unused = Make(BucketInitParams(key, "unused"));
  policy_->AddSessionOnly(key.origin().GetURL());
  // A lookup takes its row out at once, the next commit takes out the others.
  ASSERT_TRUE(table_->GetBucket(key, "used").has_value());
  auto left = on_disk();
  ASSERT_EQ(1u, left.size());
  EXPECT_EQ(unused.id, left[0].id);
  policy_->AddSessionOnly(key.origin().GetURL());
  table_->CommitNow();
  EXPECT_TRUE(on_disk().empty());
  // Both live on in this session, and are kept again when they are used.
  EXPECT_EQ(2u, All().size());
  ASSERT_TRUE(table_->GetBucket(key, "used").has_value());
  left = on_disk();
  ASSERT_EQ(1u, left.size());
  EXPECT_EQ(used.id, left[0].id);
  // Its removal in between does not count any more.
  const auto again = table_->GetBucket(key, "used");
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(used.id, again->id);
}

class PageBuckets final : public content::BucketContext {
 public:
  explicit PageBuckets(blink::StorageKey key) : key_(std::move(key)) {}
  blink::StorageKey GetBucketStorageKey() override { return key_; }
  blink::mojom::PermissionStatus GetPermissionStatus(blink::PermissionType) override {
    return blink::mojom::PermissionStatus::GRANTED;
  }
  void BindCacheStorageForBucket(const storage::BucketInfo&,
                                 mojo::PendingReceiver<blink::mojom::CacheStorage>) override {}
  void GetSandboxedFileSystemForBucket(const storage::BucketInfo&, const std::vector<std::string>&,
      blink::mojom::FileSystemAccessManager::GetSandboxedFileSystemCallback) override {}
  storage::BucketClientInfo GetBucketClientInfo() const override { return {}; }
  base::WeakPtr<PageBuckets> GetWeakPtr() { return weak_factory_.GetWeakPtr(); }

 private:
  const blink::StorageKey key_;
  base::WeakPtrFactory<PageBuckets> weak_factory_{this};
};

// What a page gets through the native Buckets API when its record refuses.
TEST(RecordBucketsApiTest, RefusalsAreErrorsOfThePageNotOfTheBrowser) {
  content::BrowserTaskEnvironment environment;
  base::ScopedTempDir temp;
  ASSERT_TRUE(temp.CreateUniqueTempDir());
  ObjectId bytes{};
  bytes.fill(0x48);
  std::shared_ptr<RecordFileSystem> files;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(temp.GetPath().AppendASCII("profile"),
                                                      SecretKey(bytes), {}, &files));
  auto quota = base::MakeRefCounted<storage::QuotaManager>(
      true, base::FilePath(), base::SingleThreadTaskRunner::GetCurrentDefault(), nullptr,
      base::BindRepeating(&content::GetAlloyRecordQuotaSettings));
  quota->SetAlloyBucketRecords(content::MakeAlloyRecordBuckets(
      base::MakeRefCounted<RecordStores>(files, base::BindRepeating([](FileStatus) { ADD_FAILURE(); })), nullptr));
  const auto key = Key("https://alpha.test");
  PageBuckets page(key);
  content::BucketManager manager(nullptr, quota->proxy());
  mojo::Remote<blink::mojom::BucketManagerHost> api;
  manager.BindReceiver(page.GetWeakPtr(), api.BindNewPipeAndPassReceiver(), base::DoNothing());
  // True when the page got a bucket.
  const auto open = [&](const char* name, bool persisted = false) {
    auto policies = blink::mojom::BucketPolicies::New();
    policies->has_persisted = persisted;
    policies->persisted = persisted;
    base::test::TestFuture<mojo::PendingRemote<blink::mojom::BucketHost>, blink::mojom::BucketError> opened;
    api->OpenBucket(name, std::move(policies), opened.GetCallback());
    return std::get<0>(opened.Take()).is_valid();
  };
  const auto remove = [&](const char* name) {
    base::test::TestFuture<bool> removed;
    api->DeleteBucket(name, removed.GetCallback());
    return removed.Get();
  };
  ASSERT_TRUE(open("kept"));
  // A full disk refuses new buckets and changes of old ones.
  files->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1024}; });
  EXPECT_FALSE(open("new"));
  EXPECT_FALSE(open("kept", true));
  files->SetFreeSpaceForTesting({});
  EXPECT_TRUE(open("new"));
  // So does a site that is being deleted, and then a locked profile.
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files->ResolveRecord(key.origin().GetURL(), key.origin(), false, &record));
  base::UnguessableToken ticket;
  ASSERT_EQ(FileStatus::kOk, files->RetireRecordWithSettings(record.id, {}, &ticket));
  EXPECT_FALSE(open("late"));
  EXPECT_FALSE(open("kept", true));
  EXPECT_TRUE(remove("kept"));
  RecordDeletion result;
  ASSERT_EQ(FileStatus::kOk, files->FinishRecordDeletion(ticket, &result));
  ASSERT_TRUE(open("again"));
  ASSERT_EQ(FileStatus::kOk, files->Lock());
  EXPECT_FALSE(open("locked"));
  EXPECT_FALSE(open("again", true));
  EXPECT_FALSE(remove("again"));
  EXPECT_TRUE(api.is_connected());
}

TEST(RecordQuotaTest, EncryptedContextsHaveTheLimitsOfIncognitoMode) {
  base::test::TaskEnvironment environment;
  base::test::TestFuture<std::optional<storage::QuotaSettings>> encrypted;
  content::GetAlloyRecordQuotaSettings(encrypted.GetCallback());
  const int64_t ram = base::SysInfo::AmountOfTotalPhysicalMemory().InBytes();
  ASSERT_TRUE(encrypted.Get());
  EXPECT_GE(encrypted.Get()->pool_size, ram * 15 / 100 - 1);
  EXPECT_LE(encrypted.Get()->pool_size, ram / 5 + 1);
  EXPECT_EQ(encrypted.Get()->pool_size / 3, encrypted.Get()->per_storage_key_quota);
}

// Only this site: the table has the buckets of all others, and nobody gets a new one for
// the damaged one.
TEST_F(RecordBucketsTest, AnUnreadableListCostsItsSiteAndStaysUnchanged) {
  const auto key = Key("https://alpha.test"), other = Key("https://beta.test");
  Make(BucketInitParams::ForDefaultBucket(key));
  const auto kept = Make(BucketInitParams(other, "kept"));
  const auto open = [&] {
    const auto capability = files_->Capability(Record(key).id, StorePurpose::kQuota);
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk, files_->OpenFile(capability, StorePurpose::kQuota, "buckets",
                                                RecordOpen::kOpen, &file));
    return file;
  };
  const std::string garbage = "not a bucket list";
  auto file = open();
  ASSERT_EQ(FileStatus::kOk, file->SetLength(0));
  ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(garbage)));
  ASSERT_EQ(FileStatus::kOk, file->Sync());
  file.reset();
  Restart();
  const auto all = All();
  ASSERT_EQ(1u, all.size());
  EXPECT_EQ(kept.id, all.front().id);
  EXPECT_TRUE(Record(key).damaged);
  EXPECT_FALSE(Record(other).damaged);
  EXPECT_FALSE(table_->UpdateOrCreateBucket(BucketInitParams(key, "new"), 0).has_value());
  EXPECT_TRUE(table_->UpdateOrCreateBucket(BucketInitParams(other, "new"), 0).has_value());
  EXPECT_TRUE(errors_.empty());
  // Also a table that is made while the site is damaged already.
  auto second = Table(files_);
  auto found = second->GetAllBuckets();
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(2u, found->size());
  second.reset();
  table_.reset();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(Path(), ProfileKey(), &files_));
  file = open();
  RecordFileInfo info;
  ASSERT_EQ(FileStatus::kOk, file->GetInfo(&info));
  EXPECT_EQ(garbage.size(), info.length);
}

}  // namespace
}  // namespace alloy::site_records
