// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/run_loop.h"
#include "base/strings/cstring_view.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/bind_post_task.h"
#include "base/task/thread_pool.h"
#include "base/test/bind.h"
#include "base/test/test_future.h"
#include "brave/alloy/site_records/record_file_system.h"
#include "brave/alloy/site_records/record_stores.h"
#include "components/services/storage/public/cpp/buckets/bucket_init_params.h"
#include "components/services/storage/public/mojom/storage_policy_update.mojom.h"
#include "content/browser/alloy_record_stores.h"
#include "content/browser/indexed_db/alloy_file_call_watch.h"
#include "content/browser/indexed_db/file_path_util.h"
#include "content/browser/indexed_db/indexed_db_context_impl.h"
#include "content/browser/indexed_db/indexed_db_test_base.h"
#include "content/browser/indexed_db/indexed_db_value.h"
#include "content/browser/indexed_db/instance/alloy_record_databases.h"
#include "content/browser/indexed_db/instance/backing_store.h"
#include "content/browser/indexed_db/instance/bucket_context.h"
#include "content/browser/indexed_db/instance/mock_blob_storage_context.h"
#include "content/browser/indexed_db/instance/sqlite/database_connection.h"
#include "content/browser/indexed_db/instance/test_blob_consumer.h"
#include "content/browser/quota/alloy_record_buckets.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "sql/database.h"
#include "sql/test/test_helpers.h"
#include "sql/statement.h"
#include "storage/browser/quota/quota_database.h"
#include "storage/browser/test/fake_blob.h"
#include "storage/browser/test/mock_special_storage_policy.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace content::indexed_db {
namespace sr = alloy::site_records;
namespace {
using blink::IndexedDBKey;
using Durability = blink::mojom::IDBTransactionDurability;
using Mode = blink::mojom::IDBTransactionMode;
constexpr int64_t kStore = 1, kIndex = 31;
constexpr auto kPurpose = sr::StorePurpose::kIndexedDb;

blink::StorageKey Key(const char* url) {
  return blink::StorageKey::CreateFirstParty(url::Origin::Create(GURL(url)));
}
IndexedDBKey Number(double value) { return IndexedDBKey(value, blink::mojom::IDBKeyType::Number); }
IndexedDBKey Tag() { return IndexedDBKey(std::u16string(u"tag")); }

TEST(AlloyFileCallWatchTest, SeesFileFunctionsOutsideTheAllowedDirectory) {
  base::ScopedTempDir allowed, other;
  ASSERT_TRUE(allowed.CreateUniqueTempDir());
  ASSERT_TRUE(other.CreateUniqueTempDir());
  AlloyFileCallWatch watch(allowed.GetPath());
  EXPECT_TRUE(base::WriteFile(allowed.GetPath().AppendASCII("inside"), "x"));
  EXPECT_GT(watch.allowed_calls(), 0u);
  EXPECT_TRUE(watch.Take().empty());
  const base::FilePath path = other.GetPath().AppendASCII("outside");
  const auto seen = [&](const char* what) { EXPECT_FALSE(watch.Take().empty()) << what; };
  EXPECT_TRUE(base::WriteFile(path, "x")); seen("write");
  base::PathExists(base::FilePath("relative")); seen("exists");
  base::GetFileSize(path); seen("size");
  base::ComputeDirectorySize(other.GetPath()); seen("enumerate");
  base::CreateDirectory(other.GetPath().AppendASCII("made")); seen("mkdir");
  EXPECT_TRUE(base::DeleteFile(path)); seen("delete");
  base::DeletePathRecursively(base::FilePath("relative")); seen("delete recursively");
  sql::Database::Delete(path); seen("SQLite's default file system");
}

}  // namespace

// The native IndexedDB service of an in-memory context, on real encrypted records.
// Ends every test with the check that nothing named a file outside the profile.
class AlloyRecordIndexedDbTest : public IndexedDBTestBase {
 public:
  AlloyRecordIndexedDbTest() : IndexedDBTestBase(/*use_default_buckets=*/true, /*use_sqlite=*/true) {}

 protected:
  void SetUp() override {
    IndexedDBTestBase::SetUp();
    ASSERT_TRUE(profiles_.CreateUniqueTempDir());
    ASSERT_EQ(sr::FileStatus::kOk, sr::RecordFileSystem::Create(Path(), ProfileKey(), {}, &files_));
    StartContext();
    watch_ = std::make_unique<AlloyFileCallWatch>(profiles_.GetPath());
  }
  void TearDown() override {
    context_.reset();
    task_environment_.RunUntilIdle();
    EXPECT_FALSE(stores_->HasOpenStoresForTesting());
    EXPECT_EQ(watch_->Take(), std::vector<std::string>());
    watch_.reset();
    IndexedDBTestBase::TearDown();
  }
  base::FilePath Path() const { return profiles_.GetPath().AppendASCII("profile"); }
  static sr::SecretKey ProfileKey() {
    sr::ObjectId bytes{};
    bytes.fill(0x51);
    return sr::SecretKey(bytes);
  }
  void StartContext() {
    stores_ = base::MakeRefCounted<sr::RecordStores>(files_, base::BindRepeating(
        [](std::vector<sr::FileStatus>* errors, sr::FileStatus status) { errors->push_back(status); },
        &errors_));
    files_->SetDamageObserver([post = base::BindPostTaskToCurrentDefault(base::BindRepeating(
        [](std::vector<std::string>* damaged, const std::string& domain) { damaged->push_back(domain); },
        &damaged_))](const std::string& domain) { post.Run(domain); });
    mojo::PendingRemote<storage::mojom::BlobStorageContext> blobs;
    blob_storage_context_.Clone(blobs.InitWithNewPipeAndPassReceiver());
    mojo::PendingRemote<storage::mojom::FileSystemAccessContext> handles;
    file_system_access_context_.Clone(handles.InitWithNewPipeAndPassReceiver());
    AlloyRecordAccess access;
    access.stores = stores_;
    access.origin_of = base::BindRepeating(&AlloyRecordOriginForStorageKey);
    access.policy = special_storage_policy_;
    context_ = std::make_unique<IndexedDBContextImpl>(
        base::FilePath(), quota_manager_proxy_, std::move(blobs), std::move(handles),
        base::SequencedTaskRunner::GetCurrentDefault(),
        CreateAlwaysActiveClientStateCheckerForTesting(), std::move(access));
    RunPostedTasks();
  }
  bool CloseAll() {
    base::test::TestFuture<bool> closed;
    stores_->CloseAll(base::Seconds(2), closed.GetCallback());
    return closed.Get();
  }
  // Lock, new process, unlock.
  void Restart() {
    factory_remote_.reset();
    context_.reset();
    ASSERT_TRUE(CloseAll());
    ASSERT_EQ(sr::FileStatus::kOk, files_->Lock());
    Reopen(Path());
  }
  void CloseProfile() {
    const std::weak_ptr<sr::RecordFileSystem> profile = files_;
    stores_.reset();
    files_.reset();
    // CloseAll holds the profile until its limit has passed.
    task_environment_.FastForwardBy(base::Seconds(3));
    EXPECT_TRUE(profile.expired());
  }
  void Reopen(const base::FilePath& path) {
    CloseProfile();
    ASSERT_EQ(sr::FileStatus::kOk, sr::RecordFileSystem::Open(path, ProfileKey(), &files_));
    StartContext();
  }
  // Goes on with the files as a killed process would have left them now.
  void Kill() {
    const auto copy = profiles_.GetPath().AppendASCII("killed" + std::to_string(++copies_));
    ASSERT_TRUE(base::CopyDirectory(Path(), copy, true));
    factory_remote_.reset();
    context_.reset();
    ASSERT_TRUE(CloseAll());
    Reopen(copy);
  }
  storage::BucketInfo Bucket(const char* url, const char* name = nullptr) {
    const auto key = Key(url);
    sr::RecordInfo record;
    EXPECT_EQ(sr::FileStatus::kOk, files_->ResolveRecord(key.origin().GetURL(), key.origin(), true, &record));
    return GetOrCreateBucket(name ? storage::BucketInitParams(key, name)
                                  : storage::BucketInitParams::ForDefaultBucket(key));
  }
  sr::RecordCapability Record(const char* url) {
    sr::RecordInfo record;
    EXPECT_EQ(sr::FileStatus::kOk, files_->ResolveRecord(GURL(url), url::Origin::Create(GURL(url)), false, &record));
    return files_->Capability(record.id, kPurpose);
  }
  std::vector<std::string> Files(const char* url, storage::BucketId bucket) {
    std::vector<sr::RecordDirectoryEntry> entries;
    const auto status = files_->List(Record(url), kPurpose, base::NumberToString(bucket.value()), &entries);
    EXPECT_TRUE(status == sr::FileStatus::kOk || status == sr::FileStatus::kNotFound);
    std::vector<std::string> names;
    for (const auto& entry : entries) names.push_back(entry.name);
    return names;
  }
  // Binds a page to the bucket and returns the bucket's native context.
  BucketContext* Bind(const storage::BucketInfo& bucket, mojo::Remote<blink::mojom::IDBFactory>& page) {
    BindFactory(page.BindNewPipeAndPassReceiver(), bucket);
    task_environment_.RunUntilIdle();
    return GetBucketContext(bucket.id);
  }
  BackingStore* Store(const storage::BucketInfo& bucket) {
    auto* context = Bind(bucket, factory_remote_);
    if (!context) return nullptr;
    bucket_ = context;
    return Opened(*context);
  }
  static scoped_refptr<AlloyRecordDatabases> RecordsOf(BucketContext& context) { return context.alloy_records_; }
  static BackingStore* Opened(BucketContext& context) {
    if (!context.backing_store()) {
      const auto status = std::get<0>(context.InitBackingStore(/*create_if_missing=*/true));
      EXPECT_TRUE(status.ok());
    }
    return context.backing_store();
  }
  // What indexedDB.databases() and deleteDatabase() do in a bucket that is not open.
  static std::pair<Status, DatabaseError> OpenExisting(BucketContext& context) {
    auto opened = context.InitBackingStore(/*create_if_missing=*/false);
    return {std::get<0>(opened), std::get<1>(opened)};
  }
  std::vector<PartitionedLock> Lock() {
    base::RunLoop loop;
    PartitionedLockHolder holder;
    bucket_->lock_manager().AcquireLocks({{{0, "01"}, PartitionedLockManager::LockType::kShared}},
                                         holder, loop.QuitClosure());
    loop.Run();
    return std::move(holder.locks);
  }
  std::unique_ptr<BackingStore::Transaction> Begin(BackingStore::Database& database, Mode mode) {
    auto transaction = database.CreateTransaction(Durability::Relaxed, mode);
    transaction->Begin(Lock());
    return transaction;
  }
  bool Commit(std::unique_ptr<BackingStore::Transaction> transaction) {
    bool written = false;
    base::RunLoop loop;
    auto pending = transaction->CommitPhaseOne(
        MockBlobStorageContext::CreateBlobWriteCallback(&written, loop.QuitClosure()), base::DoNothing());
    if (!pending.has_value()) return false;
    if (*pending) loop.Run();
    return (!*pending || written) && transaction->CommitPhaseTwo().ok();
  }
  static IndexedDBExternalObject Blob(const std::string& content) {
    mojo::PendingRemote<blink::mojom::Blob> remote;
    // On its own sequence, because it blocks until all of it has been read.
    base::ThreadPool::CreateSequencedTaskRunner({base::MayBlock(), base::WithBaseSyncPrimitives()})
        ->PostTask(FROM_HERE, base::BindOnce(
            [](std::string content, mojo::PendingReceiver<blink::mojom::Blob> receiver) {
              auto blob = std::make_unique<storage::FakeBlob>("id");
              blob->set_body(content);
              mojo::MakeSelfOwnedReceiver(std::move(blob), std::move(receiver));
            }, content, remote.InitWithNewPipeAndPassReceiver()));
    return IndexedDBExternalObject(std::move(remote), u"text/plain", content.size());
  }
  std::unique_ptr<BackingStore::Database> Open(BackingStore* store, const std::u16string& name) {
    auto opened = store->CreateOrOpenDatabase(name);
    return opened.has_value() ? std::move(*opened) : nullptr;
  }
  // A database with a store, an index and one record that has a blob.
  std::unique_ptr<BackingStore::Database> Create(BackingStore* store, const std::u16string& name,
                                                 const std::string& value, const std::string& blob) {
    auto database = Open(store, name);
    if (!database) return nullptr;
    auto upgrade = Begin(*database, Mode::VersionChange);
    EXPECT_TRUE(upgrade->CreateObjectStore(kStore, u"store", blink::IndexedDBKeyPath(u"id"), false).ok());
    EXPECT_TRUE(upgrade->CreateIndex(kStore, blink::IndexedDBIndexMetadata(
        u"index", kIndex, blink::IndexedDBKeyPath(u"tag"), false, false)).ok());
    EXPECT_TRUE(upgrade->SetDatabaseVersion(1).ok());
    EXPECT_TRUE(Commit(std::move(upgrade)));
    EXPECT_TRUE(Put(*database, 1, value, blob));
    return database;
  }
  bool Put(BackingStore::Database& database, double id, const std::string& value, const std::string& blob) {
    auto write = Begin(database, Mode::ReadWrite);
    std::vector<IndexedDBExternalObject> objects;
    if (!blob.empty()) objects.push_back(Blob(blob));
    auto record = write->PutRecord(kStore, Number(id), IndexedDBValue(value, std::move(objects)));
    if (!record.has_value()) return false;
    EXPECT_TRUE(write->PutIndexDataForRecord(kStore, kIndex, Tag(), *record).ok());
    return Commit(std::move(write));
  }
  // The blob of the only record, as a page holds it.
  mojo::Remote<blink::mojom::Blob> OpenBlob(BackingStore::Database& database) {
    auto read = Begin(database, Mode::ReadOnly);
    auto key = read->GetFirstPrimaryKeyForIndexKey(kStore, kIndex, Tag());
    CHECK(key.has_value());
    auto found = read->GetRecord(kStore, *key);
    CHECK(found.has_value() && !found->external_objects.empty());
    auto value = read->BuildMojoValue(std::move(*found), base::DoNothing());
    mojo::Remote<blink::mojom::Blob> blob(std::move(value->external_objects[0]->get_blob_or_file()->blob));
    EXPECT_TRUE(Commit(std::move(read)));
    return blob;
  }
  static std::string ReadBlob(mojo::Remote<blink::mojom::Blob>& blob) {
    base::test::TestFuture<std::string> content;
    TestBlobConsumer::ReadWholeBlob(blob, content.GetCallback());
    return content.Take();
  }
  // The value found through the index, then "|" and the content of its blob.
  std::string Read(BackingStore::Database& database) {
    auto read = Begin(database, Mode::ReadOnly);
    auto key = read->GetFirstPrimaryKeyForIndexKey(kStore, kIndex, Tag());
    if (!key.has_value()) return "error";
    auto found = read->GetRecord(kStore, *key);
    if (!found.has_value()) return "error";
    if (found->empty()) return "nothing";
    std::string result(found->bits.begin(), found->bits.end());
    if (!found->external_objects.empty()) {
      auto value = read->BuildMojoValue(std::move(*found), base::DoNothing());
      mojo::Remote<blink::mojom::Blob> blob(std::move(value->external_objects[0]->get_blob_or_file()->blob));
      base::test::TestFuture<std::string> content;
      TestBlobConsumer::ReadWholeBlob(blob, content.GetCallback());
      result += "|" + content.Get();
    }
    EXPECT_TRUE(Commit(std::move(read)));
    return result;
  }
  uint64_t Usage(const storage::BucketInfo& bucket) {
    base::test::TestFuture<int64_t> usage;
    context_->GetBucketUsage(bucket.ToBucketLocator(), usage.GetCallback());
    return usage.Get();
  }
  blink::mojom::QuotaStatusCode Delete(const storage::BucketInfo& bucket) {
    bucket_ = nullptr;
    base::test::TestFuture<blink::mojom::QuotaStatusCode> status;
    context_->DeleteBucketData(bucket.ToBucketLocator(), status.GetCallback());
    return status.Get();
  }
  // A site whose pages are done with its data. Chromium closes the database after
  // two seconds and keeps the rest, with the lease on the record, for minutes.
  void StoreAndLeave(const storage::BucketInfo& bucket) {
    ASSERT_TRUE(Create(Store(bucket), u"db", "value", "blob"));
    bucket_ = nullptr;
    factory_remote_.reset();
    task_environment_.FastForwardBy(sqlite::DatabaseConnection::GetDestructionGracePeriodForTesting() +
                                    base::Seconds(1));
    task_environment_.RunUntilIdle();
    ASSERT_TRUE(GetBucketContext(bucket.id));
    ASSERT_TRUE(stores_->HasOpenStoresForTesting());
  }
  void CloseIdle() {
    bucket_ = nullptr;
    task_environment_.FastForwardBy(sqlite::DatabaseConnection::GetDestructionGracePeriodForTesting() +
                                    BucketContext::GetBackingStoreGracePeriodForTesting(/*use_sqlite=*/true) + base::Seconds(1));
    task_environment_.RunUntilIdle();
  }

  base::ScopedTempDir profiles_;
  int copies_ = 0;
  std::vector<sr::FileStatus> errors_;
  std::vector<std::string> damaged_;
  std::shared_ptr<sr::RecordFileSystem> files_;
  scoped_refptr<sr::RecordStores> stores_;
  raw_ptr<BucketContext, DanglingUntriaged> bucket_ = nullptr;
  std::unique_ptr<AlloyFileCallWatch> watch_;
};

TEST_F(AlloyRecordIndexedDbTest, IndexBlobAndLargeValuesSurviveARestart) {
  const auto bucket = Bucket("https://www.alpha.test");
  // Blink keeps larger values than this in a blob.
  const std::string large(60000, 'v'), blob(5 * 1024 * 1024 + 3, 'b');
  {
    auto small = Create(Store(bucket), u"small", "value", "blob content");
    ASSERT_TRUE(small);
    EXPECT_EQ("value|blob content", Read(*small));
    auto big = Create(Store(bucket), u"", large, blob);
    ASSERT_TRUE(big);
  }
  Restart();
  auto names = Store(bucket)->GetDatabaseNamesAndVersions();
  ASSERT_TRUE(names.has_value());
  ASSERT_EQ(2u, names->size());
  EXPECT_EQ(u"", (*names)[0]->name);
  EXPECT_EQ(1, (*names)[1]->version);
  EXPECT_EQ("value|blob content", Read(*Open(Store(bucket), u"small")));
  EXPECT_EQ(large + "|" + blob, Read(*Open(Store(bucket), u"")));
  EXPECT_GT(watch_->allowed_calls(), 0u);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, RelaxedCommitSurvivesAKill) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Create(Store(bucket), u"db", "one", "first");
  ASSERT_TRUE(database);
  auto late = Begin(*database, Mode::ReadWrite);
  ASSERT_TRUE(late->PutRecord(kStore, Number(1), IndexedDBValue("uncommitted", {})).has_value());
  late->Rollback();
  late.reset();
  ASSERT_TRUE(Put(*database, 1, "two", "second"));
  database.reset();
  bucket_ = nullptr;
  Kill();
  EXPECT_EQ("two|second", Read(*Open(Store(bucket), u"db")));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, KillDuringTheFirstUpgradeLeavesNoBrokenDatabase) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Open(Store(bucket), u"db");
  ASSERT_TRUE(database);
  auto upgrade = Begin(*database, Mode::VersionChange);
  ASSERT_TRUE(upgrade->SetDatabaseVersion(1).ok());
  const auto copy = profiles_.GetPath().AppendASCII("interrupted");
  ASSERT_TRUE(base::CopyDirectory(Path(), copy, true));
  upgrade->Rollback();
  upgrade.reset();
  database.reset();
  bucket_ = nullptr;
  factory_remote_.reset();
  context_.reset();
  ASSERT_TRUE(CloseAll());
  Reopen(copy);
  auto names = Store(bucket)->GetDatabaseNamesAndVersions();
  ASSERT_TRUE(names.has_value());
  EXPECT_TRUE(names->empty());
  auto again = Create(Store(bucket), u"db", "value", "");
  ASSERT_TRUE(again);
  EXPECT_EQ("value", Read(*again));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, DeletedDatabaseStaysGone) {
  const auto bucket = Bucket("https://alpha.test");
  {
    auto database = Create(Store(bucket), u"db", "value", "blob");
    ASSERT_TRUE(database);
    auto other = Create(Store(bucket), u"other", "kept", "");
    ASSERT_TRUE(other);
    ASSERT_TRUE(database->DeleteDatabase(Lock(), base::DoNothing()).ok());
  }
  CloseIdle();
  EXPECT_EQ(1u, Files("https://alpha.test", bucket.id).size());
  Kill();
  auto names = Store(bucket)->GetDatabaseNamesAndVersions();
  ASSERT_TRUE(names.has_value());
  ASSERT_EQ(1u, names->size());
  EXPECT_EQ(u"other", (*names)[0]->name);
}

TEST_F(AlloyRecordIndexedDbTest, IdleCloseVacuumsAndEndsTheLease) {
  const auto bucket = Bucket("https://alpha.test");
  {
    auto database = Create(Store(bucket), u"db", "value", "blob");
    ASSERT_TRUE(database);
    for (int i = 2; i < 30; ++i) ASSERT_TRUE(Put(*database, i, "x", std::string(200000, 'f')));
    auto clear = Begin(*database, Mode::ReadWrite);
    ASSERT_TRUE(clear->ClearObjectStore(kStore).ok());
    ASSERT_TRUE(Commit(std::move(clear)));
    ASSERT_TRUE(Put(*database, 1, "small", ""));
  }
  const auto before = Usage(bucket);
  factory_remote_.reset();
  CloseIdle();
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  // No log is left, and the freed pages are gone from the file.
  EXPECT_EQ(1u, Files("https://alpha.test", bucket.id).size());
  EXPECT_LE(Usage(bucket), before);
  EXPECT_LT(Usage(bucket), 400000u);
  EXPECT_EQ("small", Read(*Open(Store(bucket), u"db")));
}

TEST_F(AlloyRecordIndexedDbTest, UsageCountsTheFilesAlsoBeforeTheFirstUse) {
  const auto bucket = Bucket("https://alpha.test"), empty = Bucket("https://alpha.test", "empty");
  auto database = Create(Store(bucket), u"db", "value", std::string(300000, 'b'));
  ASSERT_TRUE(database);
  EXPECT_GT(Usage(bucket), 300000u);
  EXPECT_EQ(0u, Usage(empty));
  database.reset();
  Restart();
  EXPECT_GT(Usage(bucket), 300000u);
  EXPECT_EQ(0u, Usage(empty));
  // Asking for the size does not take the lease.
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
}

TEST_F(AlloyRecordIndexedDbTest, BucketsOfOneRecordAreOpenTogether) {
  const auto https = Bucket("https://www.alpha.test"), http = Bucket("http://alpha.test"),
             named = Bucket("https://www.alpha.test", "inbox");
  mojo::Remote<blink::mojom::IDBFactory> first, second, third;
  int64_t transaction = 1;
  Bind(https, first);
  Bind(http, second);
  Bind(named, third);
  auto a = CreateDatabase(first, u"db", transaction++);
  auto b = CreateDatabase(second, u"db", transaction++);
  auto c = CreateDatabase(third, u"db", transaction++);
  EXPECT_TRUE(a.is_connected() && b.is_connected() && c.is_connected());
  // Deleting one leaves the others.
  EXPECT_EQ(blink::mojom::QuotaStatusCode::kOk, Delete(named));
  EXPECT_TRUE(Files("https://alpha.test", named.id).empty());
  EXPECT_FALSE(Files("https://alpha.test", https.id).empty());
  EXPECT_FALSE(Files("https://alpha.test", http.id).empty());
  Restart();
  Bind(http, factory_remote_);
  EXPECT_TRUE(OpenDatabase(factory_remote_, u"db", transaction++).is_connected());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, DeletedBucketIsRemovedWithoutBeingOpened) {
  const auto bucket = Bucket("https://alpha.test");
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", "blob"));
  Restart();
  EXPECT_EQ(blink::mojom::QuotaStatusCode::kOk, Delete(bucket));
  EXPECT_TRUE(Files("https://alpha.test", bucket.id).empty());
  EXPECT_EQ(0u, Usage(bucket));
}

TEST_F(AlloyRecordIndexedDbTest, LockClosesOpenTransactionsAndKeepsWhatWasCommitted) {
  const auto bucket = Bucket("https://alpha.test");
  mojo::Remote<blink::mojom::IDBFactory> page;
  Bind(bucket, page);
  auto connection = CreateDatabase(page, u"db", 1);
  auto database = Create(Store(bucket), u"data", "committed", "blob");
  ASSERT_TRUE(database);
  auto open = Begin(*database, Mode::ReadWrite);
  ASSERT_TRUE(open->PutRecord(kStore, Number(1), IndexedDBValue("open", {})).has_value());
  open->Rollback();
  open.reset();
  database.reset();
  bucket_ = nullptr;
  // The page is still connected.
  EXPECT_TRUE(CloseAll());
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  ASSERT_EQ(sr::FileStatus::kOk, files_->Lock());
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(connection.is_connected());
  // A page that asks now gets an error and no store.
  mojo::Remote<blink::mojom::IDBFactory> late;
  EXPECT_FALSE(Bind(bucket, late));
  context_.reset();
  Reopen(Path());
  EXPECT_EQ("committed|blob", Read(*Open(Store(bucket), u"data")));
  EXPECT_TRUE(errors_.empty());
}

// None of these waits for the minutes of Chromium: no time passes in
// RunUntilIdle().
TEST_F(AlloyRecordIndexedDbTest, LockEndsTheLeaseOfDataNoPageUses) {
  const auto bucket = Bucket("https://alpha.test");
  StoreAndLeave(bucket);
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(base::Seconds(2), closed.GetCallback());
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(closed.IsReady());
  EXPECT_TRUE(closed.Get());
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  EXPECT_FALSE(GetBucketContext(bucket.id));
  EXPECT_EQ(sr::FileStatus::kOk, files_->Lock());
}
TEST_F(AlloyRecordIndexedDbTest, QuitEndsTheLeaseOfDataNoPageUses) {
  const auto bucket = Bucket("https://alpha.test");
  StoreAndLeave(bucket);
  context_.reset();
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  Restart();
  EXPECT_EQ("value|blob", Read(*Open(Store(bucket), u"db")));
}
// Also the way of a record that decays.
TEST_F(AlloyRecordIndexedDbTest, DeletionEndsTheLeaseOfDataNoPageUses) {
  const auto bucket = Bucket("https://alpha.test"), other = Bucket("https://beta.test");
  StoreAndLeave(other);
  StoreAndLeave(bucket);
  const GURL url("https://alpha.test");
  sr::RecordInfo record;
  ASSERT_EQ(sr::FileStatus::kOk, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
  sr::RecordDeletion result;
  ASSERT_EQ(sr::FileStatus::kOk, files_->DeleteRecord(record.id, [] {}, &result));
  base::test::TestFuture<bool> retired;
  stores_->Retire(url, url::Origin::Create(url), retired.GetCallback());
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(retired.IsReady());
  EXPECT_TRUE(retired.Get());
  EXPECT_FALSE(GetBucketContext(bucket.id));
  EXPECT_TRUE(GetBucketContext(other.id));
}
// The owner of the profile hears of the damage and asks all stores of the site to close:
// SiteStoreLifecycleTest.DamageAsksEveryStoreOfItsSiteToCloseAtOnce.
TEST_F(AlloyRecordIndexedDbTest, DamageEndsTheLeaseOfDataNoPageUses) {
  const auto bucket = Bucket("https://alpha.test");
  StoreAndLeave(bucket);
  RecordsOf(*GetBucketContext(bucket.id))->ReportDamage();
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  const GURL url("https://alpha.test");
  base::test::TestFuture<bool> closed;
  stores_->Retire(url, url::Origin::Create(url), closed.GetCallback());
  task_environment_.RunUntilIdle();
  ASSERT_TRUE(closed.IsReady());
  EXPECT_TRUE(closed.Get());
  EXPECT_FALSE(GetBucketContext(bucket.id));
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
}
TEST_F(AlloyRecordIndexedDbTest, NothingComesBackAfterTheSiteWasDeleted) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Create(Store(bucket), u"db", "value", "blob");
  ASSERT_TRUE(database);
  sr::RecordInfo record;
  const GURL url("https://alpha.test");
  ASSERT_EQ(sr::FileStatus::kOk, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
  base::UnguessableToken ticket;
  ASSERT_EQ(sr::FileStatus::kOk, files_->RetireRecordWithSettings(record.id, {}, &ticket));
  // A writer that has not heard of it yet can only fail.
  EXPECT_FALSE(Put(*database, 1, "late", ""));
  EXPECT_FALSE(Put(*database, 2, "late", "blob"));
  database.reset();
  // A page of the site that is still closing.
  mojo::Remote<blink::mojom::IDBFactory> late;
  EXPECT_EQ(blink::mojom::QuotaStatusCode::kOk, Delete(bucket));
  EXPECT_FALSE(Bind(bucket, late));
  base::test::TestFuture<bool> retired;
  stores_->Retire(url, url::Origin::Create(url), retired.GetCallback());
  EXPECT_TRUE(retired.Get());
  sr::RecordDeletion result;
  ASSERT_EQ(sr::FileStatus::kOk, files_->FinishRecordDeletion(ticket, &result));
  EXPECT_FALSE(Bind(bucket, late));
  EXPECT_EQ(sr::FileStatus::kNotFound, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
  Restart();
  EXPECT_EQ(sr::FileStatus::kNotFound, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, RetirementClosesAConnectedPage) {
  const auto bucket = Bucket("https://alpha.test"), other = Bucket("https://beta.test");
  mojo::Remote<blink::mojom::IDBFactory> page, other_page;
  Bind(bucket, page);
  Bind(other, other_page);
  auto connection = CreateDatabase(page, u"db", 1);
  auto other_connection = CreateDatabase(other_page, u"db", 2);
  const GURL url("https://alpha.test");
  sr::RecordInfo record;
  ASSERT_EQ(sr::FileStatus::kOk, files_->ResolveRecord(url, url::Origin::Create(url), false, &record));
  sr::RecordDeletion result;
  ASSERT_EQ(sr::FileStatus::kOk, files_->DeleteRecord(record.id, [] {}, &result));
  base::test::TestFuture<bool> retired;
  stores_->Retire(url, url::Origin::Create(url), retired.GetCallback());
  EXPECT_TRUE(retired.Get());
  task_environment_.RunUntilIdle();
  EXPECT_FALSE(connection.is_connected());
  EXPECT_TRUE(other_connection.is_connected());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, OtherKeysStayInMemory) {
  const auto alpha = url::Origin::Create(GURL("https://alpha.test"));
  using Ancestor = blink::mojom::AncestorChainBit;
  for (const auto& key : {
           blink::StorageKey::CreateWithNonce(alpha, base::UnguessableToken::Create()),
           blink::StorageKey::Create(alpha, net::SchemefulSite(GURL("https://beta.test")), Ancestor::kCrossSite),
           blink::StorageKey::Create(alpha, net::SchemefulSite(alpha), Ancestor::kCrossSite)}) {
    const auto bucket = GetOrCreateBucket(storage::BucketInitParams(key, "frame"));
    mojo::Remote<blink::mojom::IDBFactory> page;
    auto* native = Bind(bucket, page);
    ASSERT_TRUE(native);
    EXPECT_TRUE(native->in_memory());
    EXPECT_TRUE(CreateDatabase(page, u"db", 1).is_connected());
    EXPECT_FALSE(stores_->HasOpenStoresForTesting());
    EXPECT_EQ(blink::mojom::QuotaStatusCode::kOk, Delete(bucket));
  }
  std::vector<sr::RecordInfo> records;
  ASSERT_EQ(sr::FileStatus::kOk, files_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
}

TEST_F(AlloyRecordIndexedDbTest, SessionOnlySiteStaysInMemory) {
  const GURL url("https://alpha.test");
  special_storage_policy_->AddSessionOnly(url);
  const auto bucket = Bucket("https://alpha.test");
  auto* native = Bind(bucket, factory_remote_);
  ASSERT_TRUE(native);
  EXPECT_TRUE(native->in_memory());
  EXPECT_TRUE(CreateDatabase(factory_remote_, u"db", 1).is_connected());
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  EXPECT_TRUE(Files("https://alpha.test", bucket.id).empty());
  EXPECT_EQ(blink::mojom::QuotaStatusCode::kOk, Delete(bucket));
}

TEST_F(AlloyRecordIndexedDbTest, SiteThatBecameSessionOnlyLosesItsDataBeforeAPageCanReadIt) {
  const GURL url("https://alpha.test");
  const auto bucket = Bucket("https://alpha.test"), other = Bucket("https://beta.test");
  ASSERT_TRUE(Create(Store(bucket), u"db", "old", "blob"));
  ASSERT_TRUE(Create(Store(other), u"db", "other", ""));
  Restart();
  special_storage_policy_->AddSessionOnly(url);
  auto* native = Bind(bucket, factory_remote_);
  ASSERT_TRUE(native);
  EXPECT_TRUE(native->in_memory());
  EXPECT_TRUE(Files("https://alpha.test", bucket.id).empty());
  // The page finds no database and makes a new one.
  EXPECT_TRUE(CreateDatabase(factory_remote_, u"db", 1).is_connected());
  EXPECT_TRUE(Files("https://alpha.test", bucket.id).empty());
  special_storage_policy_->RemoveSessionOnly(url);
  Restart();
  auto names = Store(bucket)->GetDatabaseNamesAndVersions();
  ASSERT_TRUE(names.has_value());
  EXPECT_TRUE(names->empty());
  EXPECT_EQ("other", Read(*Open(Store(other), u"db")));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, OpenDataOfASiteThatBecameSessionOnlyGoesWithTheSession) {
  const GURL url("https://alpha.test");
  const auto bucket = Bucket("https://alpha.test"), closed = Bucket("https://alpha.test", "closed");
  ASSERT_TRUE(Create(Store(closed), u"db", "value", ""));
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", "blob"));
  special_storage_policy_->AddSessionOnly(url);
  // What the native policy observer sends when the setting changes.
  std::vector<storage::mojom::StoragePolicyUpdatePtr> updates;
  updates.push_back(storage::mojom::StoragePolicyUpdate::New(url::Origin::Create(url), /*purge_on_shutdown=*/true));
  context_->ApplyPolicyUpdates(std::move(updates));
  EXPECT_FALSE(Files("https://alpha.test", bucket.id).empty());
  bucket_ = nullptr;
  factory_remote_.reset();
  // The native end of a session, before the profile locks.
  IndexedDBContextImpl::Shutdown(std::move(context_));
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(Files("https://alpha.test", bucket.id).empty());
  EXPECT_TRUE(Files("https://alpha.test", closed.id).empty());
  EXPECT_TRUE(CloseAll());
}

TEST_F(AlloyRecordIndexedDbTest, UnreadableDatabaseIsAnErrorAndStaysUnchanged) {
  const auto bucket = Bucket("https://alpha.test");
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", "blob"));
  factory_remote_.reset();
  CloseIdle();
  const auto name = base::NumberToString(bucket.id.value()) + "/" + DatabaseNameToFileName(u"db").value();
  std::shared_ptr<sr::RecordFile> file;
  ASSERT_EQ(sr::FileStatus::kOk, files_->OpenFile(Record("https://alpha.test"), kPurpose, name,
                                                  sr::RecordOpen::kOpen, &file));
  const std::vector<uint8_t> garbage(8192, 0x5a);
  ASSERT_EQ(sr::FileStatus::kOk, file->Write(0, garbage));
  ASSERT_EQ(sr::FileStatus::kOk, file->Sync());
  sr::RecordFileInfo before, after;
  ASSERT_EQ(sr::FileStatus::kOk, file->GetInfo(&before));
  EXPECT_FALSE(Open(Store(bucket), u"db"));
  EXPECT_FALSE(Store(bucket)->GetDatabaseNamesAndVersions().has_value());
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
  file.reset();
  bucket_ = nullptr;
  Restart();
  ASSERT_EQ(sr::FileStatus::kOk, files_->OpenFile(Record("https://alpha.test"), kPurpose, name,
                                                  sr::RecordOpen::kOpen, &file));
  ASSERT_EQ(sr::FileStatus::kOk, file->GetInfo(&after));
  EXPECT_EQ(before.length, after.length);
  EXPECT_EQ(before.identity, after.identity);
  std::vector<uint8_t> content(garbage.size());
  size_t read = 0;
  ASSERT_EQ(sr::FileStatus::kOk, file->Read(0, content, &read));
  EXPECT_EQ(garbage, content);
  file.reset();
}

TEST_F(AlloyRecordIndexedDbTest, DamageIsAnErrorAlsoAfterAFullDisk) {
  const auto bucket = Bucket("https://alpha.test");
  auto* store = Store(bucket);
  auto open = Create(store, u"open", "value", "");
  ASSERT_TRUE(open && Create(store, u"damaged", "value", ""));
  task_environment_.FastForwardBy(sqlite::DatabaseConnection::GetDestructionGracePeriodForTesting() +
                                  base::Seconds(1));
  task_environment_.RunUntilIdle();
  files_->SetFreeSpaceForTesting([] { return sr::DiskSpace{.bytes = 1024}; });
  EXPECT_FALSE(Put(*open, 1, "refused", ""));
  EXPECT_TRUE(errors_.empty());
  files_->SetFreeSpaceForTesting({});
  // Both databases have the same lease, and so the same files below them.
  const auto name = base::NumberToString(bucket.id.value()) + "/" + DatabaseNameToFileName(u"damaged").value();
  std::shared_ptr<sr::RecordFile> file;
  ASSERT_EQ(sr::FileStatus::kOk, files_->OpenFile(Record("https://alpha.test"), kPurpose, name,
                                                  sr::RecordOpen::kOpen, &file));
  ASSERT_EQ(sr::FileStatus::kOk, file->Write(0, std::vector<uint8_t>(8192, 0x5a)));
  file.reset();
  // Another site, which goes on.
  const auto other = Bucket("https://beta.test");
  mojo::Remote<blink::mojom::IDBFactory> page;
  auto* beside = Bind(other, page);
  ASSERT_TRUE(beside);
  auto* second = Opened(*beside);
  EXPECT_FALSE(Open(store, u"damaged"));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
  // One damaged database closes its site, with the databases that are whole.
  EXPECT_EQ("error", Read(*open));
  EXPECT_TRUE(Create(second, u"other", "value", ""));
  EXPECT_TRUE(files_->unlocked());
}

TEST_F(AlloyRecordIndexedDbTest, DamagedCiphertextIsAnErrorAndStaysUnchanged) {
  const auto bucket = Bucket("https://alpha.test");
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", std::string(40000, 'b')));
  Restart();
  // Every file of the record except the catalogue that opens the profile.
  std::map<base::FilePath, std::string> before;
  base::FileEnumerator(Path(), true, base::FileEnumerator::FILES).ForEach([&](const base::FilePath& path) {
    std::string content;
    ASSERT_TRUE(base::ReadFileToString(path, &content));
    before[path] = content;
  });
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  factory_remote_.reset();
  context_.reset();
  ASSERT_TRUE(CloseAll());
  CloseProfile();
  size_t reported = 0;
  for (auto& [path, content] : before) {
    std::string damaged = content;
    damaged[damaged.size() / 2] ^= 1;
    ASSERT_TRUE(base::WriteFile(path, damaged));
    errors_.clear();
    damaged_.clear();
    const auto opened = sr::RecordFileSystem::Open(Path(), ProfileKey(), &files_);
    if (opened == sr::FileStatus::kOk) {
      StartContext();
      auto* store = Store(bucket);
      auto database = store ? Open(store, u"db") : nullptr;
      // Either this object does not belong to the database, or there is an error.
      if (!database || Read(*database) != "value|" + std::string(40000, 'b')) {
        task_environment_.RunUntilIdle();
        EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_) << path;
        EXPECT_TRUE(errors_.empty()) << path;
        ++reported;
      }
      database.reset();
      bucket_ = nullptr;
      factory_remote_.reset();
      context_.reset();
      CloseAll();
    }
    CloseProfile();
    ASSERT_FALSE(HasFailure()) << path << " opened " << static_cast<int>(opened);
    // Nothing was repaired, replaced or removed.
    std::string after;
    ASSERT_TRUE(base::ReadFileToString(path, &after)) << path;
    EXPECT_EQ(damaged, after) << path;
    ASSERT_TRUE(base::WriteFile(path, content));
  }
  EXPECT_GT(reported, 0u);
  errors_.clear();
  Reopen(Path());
  EXPECT_EQ("value|" + std::string(40000, 'b'), Read(*Open(Store(bucket), u"db")));
}

TEST_F(AlloyRecordIndexedDbTest, BlobInASeparateFileIsAnErrorAndNoFileIsAskedFor) {
  const auto bucket = Bucket("https://alpha.test");
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", "blob"));
  factory_remote_.reset();
  CloseIdle();
  const GURL url("https://alpha.test");
  base::test::TestFuture<sr::FileStatus, scoped_refptr<sr::RecordShard>> opened;
  stores_->Open(url, url::Origin::Create(url), kPurpose, sr::RecordStores::Admission::kExisting,
                base::DoNothing(), opened.GetCallback());
  auto [status, shard] = opened.Take();
  ASSERT_EQ(sr::FileStatus::kOk, status);
  {
    // How Chromium marks a blob that it has moved from LevelDB.
    sql::Database raw(shard->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
    ASSERT_TRUE(raw.Open(base::FilePath(base::NumberToString(bucket.id.value()))
                             .Append(DatabaseNameToFileName(u"db"))));
    ASSERT_TRUE(raw.Execute("UPDATE blobs SET bytes=NULL"));
  }
  shard.reset();
  EXPECT_EQ("error", Read(*Open(Store(bucket), u"db")));
  task_environment_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, DatabaseThatCannotBeRemovedKeepsItsLog) {
  Bucket("https://alpha.test");
  const GURL url("https://alpha.test");
  base::test::TestFuture<sr::FileStatus, scoped_refptr<sr::RecordShard>> opened;
  stores_->Open(url, url::Origin::Create(url), kPurpose, sr::RecordStores::Admission::kExisting,
                base::DoNothing(), opened.GetCallback());
  auto [status, shard] = opened.Take();
  ASSERT_EQ(sr::FileStatus::kOk, status);
  auto databases = base::MakeRefCounted<AlloyRecordDatabases>(shard, storage::BucketId(77));
  ASSERT_TRUE(databases->CreateDirectory());
  const auto add = [&](const base::FilePath& path) {
    std::shared_ptr<sr::RecordFile> file;
    ASSERT_EQ(sr::FileStatus::kOk, files_->OpenFile(shard->capability(), kPurpose, path.value(),
                                                    sr::RecordOpen::kCreateOrTruncate, &file));
    ASSERT_EQ(sr::FileStatus::kOk, file->Close());
  };
  // Its name is taken by a directory in use, so removing it fails, and nothing else does.
  const auto path = databases->directory().Append("db"), wal = databases->directory().Append("db-wal");
  ASSERT_EQ(sr::FileStatus::kOk, files_->CreateDirectory(shard->capability(), kPurpose, path.value()));
  add(path.Append("inside"));
  add(wal);
  EXPECT_FALSE(databases->DeleteDatabase(path));
  EXPECT_EQ(true, databases->Exists(wal));
  ASSERT_EQ(sr::FileStatus::kOk, files_->Remove(shard->capability(), kPurpose, path.value(), true));
  EXPECT_TRUE(databases->DeleteDatabase(path));
  EXPECT_EQ(false, databases->Exists(wal));
  errors_.clear();
  databases.reset();
  shard.reset();
}

// A page that asks while the profile is being locked must not hear "not found": it would
// take its data for deleted, and deleteDatabase() would report success.
TEST_F(AlloyRecordIndexedDbTest, WhatCannotBeReadIsNotMissing) {
  const auto bucket = Bucket("https://alpha.test"), empty = Bucket("https://alpha.test", "empty");
  ASSERT_TRUE(Create(Store(bucket), u"db", "value", ""));
  factory_remote_.reset();
  CloseIdle();
  // A store that has not opened any of its databases yet.
  auto* store = Store(bucket);
  const auto exists = [&](const char16_t* name) { return store->DatabaseExists(name); };
  ASSERT_TRUE(exists(u"db").has_value() && exists(u"other").has_value());
  EXPECT_TRUE(*exists(u"db"));
  EXPECT_FALSE(*exists(u"other"));
  mojo::Remote<blink::mojom::IDBFactory> page;
  auto* unopened = Bind(empty, page);
  ASSERT_TRUE(unopened);
  EXPECT_TRUE(OpenExisting(*unopened).first.IsNotFound());
  ASSERT_EQ(sr::FileStatus::kOk, files_->Lock());
  EXPECT_FALSE(exists(u"db").has_value());
  EXPECT_FALSE(exists(u"other").has_value());
  EXPECT_FALSE(store->GetDatabaseNamesAndVersions().has_value());
  const auto [status, error] = OpenExisting(*unopened);
  EXPECT_FALSE(status.ok());
  EXPECT_FALSE(status.IsNotFound());
  EXPECT_NE(blink::mojom::IDBException::kNoError, error.code());
  // A lock is expected. It is not a fault of the profile.
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, FullDiskFailsTheTransactionAndLosesNothing) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Create(Store(bucket), u"db", "value", "blob");
  ASSERT_TRUE(database);
  files_->SetFreeSpaceForTesting([] { return sr::DiskSpace{.bytes = 1024}; });
  EXPECT_FALSE(Put(*database, 1, "refused", ""));
  EXPECT_FALSE(Put(*database, 2, "refused", std::string(100000, 'b')));
  database.reset();
  CloseIdle();
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(files_->unlocked());
  files_->SetFreeSpaceForTesting({});
  database = Open(Store(bucket), u"db");
  ASSERT_TRUE(database);
  EXPECT_EQ("value|blob", Read(*database));
  EXPECT_TRUE(Put(*database, 1, "after", ""));
  database.reset();
  Restart();
  EXPECT_EQ("after", Read(*Open(Store(bucket), u"db")));
}

TEST_F(AlloyRecordIndexedDbTest, LockKeepsTheFreshWritesOfManyDatabases) {
  const char* const sites[] = {"https://alpha.test", "http://alpha.test", "https://beta.test",
                               "https://gamma.co.uk", "http://localhost"};
  std::vector<storage::BucketInfo> buckets;
  std::vector<mojo::Remote<blink::mojom::IDBFactory>> pages(std::size(sites));
  std::vector<std::unique_ptr<BackingStore::Database>> open;
  for (size_t i = 0; i < std::size(sites); ++i) {
    buckets.push_back(Bucket(sites[i]));
    for (const char16_t* name : {u"a", u"b", u"c"})
      open.push_back(Create(Store(buckets.back()), name, sites[i], "blob"));
    pages[i] = std::move(factory_remote_);
  }
  bucket_ = nullptr;
  open.clear();
  EXPECT_TRUE(CloseAll());
  context_.reset();
  ASSERT_EQ(sr::FileStatus::kOk, files_->Lock());
  Reopen(Path());
  for (size_t i = 0; i < std::size(sites); ++i)
    for (const char16_t* name : {u"a", u"b", u"c"})
      EXPECT_EQ(std::string(sites[i]) + "|blob", Read(*Open(Store(buckets[i]), name)));
  EXPECT_TRUE(errors_.empty());
}

// Every publication of a lock waits for all others, and there is one limit. Only what
// a page has stored may cost one of its own; what the browser notes down for itself
// must not add one for each site.
TEST_F(AlloyRecordIndexedDbTest, ALockPublishesTheSameNumberOfTimesForAnyNumberOfSites) {
  const auto publications_of_a_lock = [&](int first, int count) {
    auto policy = base::MakeRefCounted<storage::MockSpecialStoragePolicy>();
    auto buckets = std::make_unique<storage::QuotaDatabase>(base::FilePath());
    buckets->SetAlloyBucketRecords(MakeAlloyRecordBuckets(stores_, policy));
    // Loading removes databases without a listed bucket, so it comes first.
    EXPECT_TRUE(buckets->GetAllBuckets().has_value());
    std::vector<mojo::Remote<blink::mojom::IDBFactory>> pages(count);
    std::vector<std::unique_ptr<BackingStore::Database>> open;
    std::vector<mojo::Remote<blink::mojom::Blob>> blobs;
    for (int i = 0; i < count; ++i) {
      const auto url = "https://site" + base::NumberToString(first + i) + ".test";
      const auto bucket = Bucket(url.c_str());
      open.push_back(Create(Store(bucket), u"db", "value", "blob"));
      blobs.push_back(OpenBlob(*open.back()));
      EXPECT_EQ("blob", ReadBlob(blobs.back()));
      pages[i] = std::move(factory_remote_);
      const auto listed = buckets->UpdateOrCreateBucket(
          storage::BucketInitParams::ForDefaultBucket(Key(url.c_str())), 0);
      EXPECT_TRUE(listed.has_value());
      EXPECT_EQ(storage::QuotaError::kNone,
                buckets->SetBucketLastAccessTime(listed->id, base::Time::Now() + base::Hours(1)));
    }
    bucket_ = nullptr;
    task_environment_.RunUntilIdle();
    std::atomic<int> publications = 0;
    files_->SetFaultForTesting([&](sr::PublishFence fence, const base::FilePath&) {
      if (fence == sr::PublishFence::kRootRenamed) ++publications;
      return sr::FileStatus::kOk;
    });
    blobs.clear();
    open.clear();
    pages.clear();
    task_environment_.RunUntilIdle();
    context_.reset();
    buckets.reset();
    EXPECT_TRUE(CloseAll());
    files_->SetFaultForTesting({});
    EXPECT_EQ(sr::FileStatus::kOk, files_->Lock());
    Reopen(Path());
    for (int i = 0; i < count; ++i) {
      const auto url = "https://site" + base::NumberToString(first + i) + ".test";
      EXPECT_EQ("value|blob", Read(*Open(Store(Bucket(url.c_str())), u"db")));
    }
    return publications.load();
  };
  EXPECT_EQ(publications_of_a_lock(0, 1), publications_of_a_lock(1, 6));
  EXPECT_TRUE(errors_.empty());
}

// The page may still read a blob whose record another page has deleted.
TEST_F(AlloyRecordIndexedDbTest, AnOpenBlobOutlivesItsRecordAndNothingElse) {
  const auto bucket = Bucket("https://alpha.test");
  const std::string content(300000, 'b');
  auto database = Create(Store(bucket), u"db", "value", content);
  ASSERT_TRUE(database);
  auto blob = OpenBlob(*database);
  // A transaction that is rolled back changes nothing about that.
  {
    auto undone = Begin(*database, Mode::ReadWrite);
    ASSERT_TRUE(undone->ClearObjectStore(kStore).ok());
    undone->Rollback();
  }
  auto clear = Begin(*database, Mode::ReadWrite);
  ASSERT_TRUE(clear->ClearObjectStore(kStore).ok());
  ASSERT_TRUE(Commit(std::move(clear)));
  EXPECT_EQ(content, ReadBlob(blob));
  const auto rows = [&](base::cstring_view sql) {
    base::test::TestFuture<sr::FileStatus, scoped_refptr<sr::RecordShard>> opened;
    const GURL url("https://alpha.test");
    stores_->Open(url, url::Origin::Create(url), kPurpose, sr::RecordStores::Admission::kExisting,
                  base::DoNothing(), opened.GetCallback());
    auto [status, shard] = opened.Take();
    EXPECT_EQ(sr::FileStatus::kOk, status);
    sql::Database raw(shard->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
    EXPECT_TRUE(raw.Open(base::FilePath(base::NumberToString(bucket.id.value()))
                             .Append(DatabaseNameToFileName(u"db"))));
    sql::Statement count(raw.GetUniqueStatement(sql));
    EXPECT_TRUE(count.Step());
    return count.ColumnInt(0);
  };
  // Its content goes with the next write, once nobody reads it any more.
  blob.reset();
  task_environment_.RunUntilIdle();
  EXPECT_TRUE(Put(*database, 2, "next", ""));
  database.reset();
  factory_remote_.reset();
  CloseIdle();
  EXPECT_EQ(1, rows("SELECT count(*) FROM records"));
  EXPECT_EQ(0, rows("SELECT count(*) FROM blobs"));
  EXPECT_EQ(0, rows("SELECT count(*) FROM blob_references"));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, StoppedCheckpointKeepsEveryCommit) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Create(Store(bucket), u"db", "value", std::string(300000, 'b'));
  ASSERT_TRUE(database);
  // Closing by request of the record stops the copying of the log.
  database.reset();
  bucket_ = nullptr;
  EXPECT_TRUE(CloseAll());
  EXPECT_EQ(2u, Files("https://alpha.test", bucket.id).size());
  context_.reset();
  Reopen(Path());
  database = Open(Store(bucket), u"db");
  ASSERT_TRUE(database);
  EXPECT_EQ("value|" + std::string(300000, 'b'), Read(*database));
  // The next idle close finishes it.
  database.reset();
  factory_remote_.reset();
  CloseIdle();
  EXPECT_EQ(1u, Files("https://alpha.test", bucket.id).size());
  EXPECT_EQ("value|" + std::string(300000, 'b'), Read(*Open(Store(bucket), u"db")));
  EXPECT_TRUE(errors_.empty());
}

TEST_F(AlloyRecordIndexedDbTest, VacuumNeedsNoFileOutsideTheRecord) {
  const auto bucket = Bucket("https://alpha.test");
  auto database = Create(Store(bucket), u"db", "value", "blob");
  ASSERT_TRUE(database);
  for (int i = 2; i < 30; ++i) ASSERT_TRUE(Put(*database, i, "x", std::string(200000, 'f')));
  auto clear = Begin(*database, Mode::ReadWrite);
  ASSERT_TRUE(clear->ClearObjectStore(kStore).ok());
  ASSERT_TRUE(Commit(std::move(clear)));
  ASSERT_TRUE(Put(*database, 1, "small", ""));
  const auto before = Usage(bucket);
  Store(bucket)->RunIdleTasks(/*long_idle=*/false);
  Store(bucket)->RunIdleTasks(/*long_idle=*/true);
  EXPECT_EQ("small", Read(*database));
  EXPECT_LE(Store(bucket)->EstimateSize(false), before);
  database.reset();
  Kill();
  EXPECT_EQ("small", Read(*Open(Store(bucket), u"db")));
}

}  // namespace content::indexed_db
