// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "content/browser/dom_storage/alloy_record_local_storage.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/test/run_until.h"
#include "base/test/test_future.h"
#include "brave/alloy/site_records/embedded_state.h"
#include "brave/alloy/site_records/record_stores.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "brave/alloy/site_records/site_pref_store.h"
#include "brave/alloy/site_records/site_profile_configuration.h"
#include "chrome/browser/content_settings/cookie_settings_factory.h"
#include "chrome/browser/content_settings/host_content_settings_map_factory.h"
#include "chrome/browser/extensions/extension_special_storage_policy.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "chrome/test/base/testing_profile.h"
#include "components/content_settings/core/browser/cookie_settings.h"
#include "components/content_settings/core/browser/host_content_settings_map.h"
#include "components/services/storage/public/mojom/local_storage_control.mojom.h"
#include "content/browser/alloy_embedded_state.h"
#include "content/browser/alloy_record_stores.h"
#include "content/browser/dom_storage/dom_storage_context_wrapper.h"
#include "content/browser/storage_partition_impl.h"
#include "content/public/browser/browsing_data_filter_builder.h"
#include "content/public/browser/storage_partition_config.h"
#include "content/public/test/browser_task_environment.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "sql/database.h"
#include "sql/statement.h"
#include "sql/test/test_helpers.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"
#include "third_party/blink/public/mojom/dom_storage/storage_area.mojom.h"
#include "third_party/blink/public/mojom/storage_key/ancestor_chain_bit.mojom.h"

namespace alloy::site_records {
namespace {

using content::AlloyRecordLocalStorage;
using Bytes = std::vector<uint8_t>;
using Values = std::map<std::string, std::string>;
constexpr auto kPurpose = StorePurpose::kDomStorage;
constexpr auto kLimit = base::Seconds(2);

Bytes ToBytes(std::string_view text) { return {text.begin(), text.end()}; }
std::string ToText(const Bytes& bytes) { return {bytes.begin(), bytes.end()}; }
SecretKey TestKey() {
  ObjectId bytes;
  bytes.fill(0x2d);
  return SecretKey(bytes);
}
url::Origin Site(std::string_view url) { return url::Origin::Create(GURL(url)); }
blink::StorageKey Key(std::string_view url) { return blink::StorageKey::CreateFirstParty(Site(url)); }

// What a document does: it adds an observer when it is committed, and reads the
// whole map before its script gets the first value.
class Page final : public blink::mojom::StorageAreaObserver {
 public:
  template <typename Binder>
  explicit Page(Binder bind) {
    bind(area_.BindNewPipeAndPassReceiver());
    area_->AddObserver(observer_.BindNewPipeAndPassRemote());
  }
  void Load(base::OnceCallback<void(Values)> done) {
    observer_.reset();
    area_->GetAll(observer_.BindNewPipeAndPassRemote(), base::BindOnce(
        [](base::OnceCallback<void(Values)> done, std::vector<blink::mojom::KeyValuePtr> data) {
          Values values;
          for (const auto& entry : data) values[ToText(entry->key)] = ToText(entry->value);
          std::move(done).Run(std::move(values));
        }, std::move(done)));
  }
  Values Read() {
    base::test::TestFuture<Values> values;
    Load(values.GetCallback());
    return values.Take();
  }
  // Like setItem(): it does not wait for the browser.
  void Send(const std::string& key, const std::string& value) {
    area_->Put(ToBytes(key), ToBytes(value), std::nullopt, nullptr, base::DoNothing());
  }
  bool Set(const std::string& key, const std::string& value) {
    base::test::TestFuture<bool> saved;
    area_->Put(ToBytes(key), ToBytes(value), std::nullopt, nullptr, saved.GetCallback());
    return saved.Get();
  }
  bool connected() const { return area_.is_connected(); }
  void FlushPipe() { area_.FlushForTesting(); }
  const std::vector<std::string>& events() const { return events_; }

  void KeyChanged(const Bytes& key, const Bytes& value, const std::optional<Bytes>&,
                  blink::mojom::StorageAreaSourcePtr) override {
    events_.push_back(ToText(key) + "=" + ToText(value));
  }
  void KeyChangeFailed(const Bytes& key, blink::mojom::StorageAreaSourcePtr) override {
    events_.push_back(ToText(key) + " refused");
  }
  void KeyDeleted(const Bytes& key, const std::optional<Bytes>&,
                  blink::mojom::StorageAreaSourcePtr) override {
    events_.push_back(ToText(key) + " deleted");
  }
  void AllDeleted(bool, blink::mojom::StorageAreaSourcePtr) override { events_.push_back("all deleted"); }
  void ShouldSendOldValueOnMutations(bool) override {}

 private:
  mojo::Remote<blink::mojom::StorageArea> area_;
  mojo::Receiver<blink::mojom::StorageAreaObserver> observer_{this};
  std::vector<std::string> events_;
};

class RecordLocalStorageTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path(), TestKey(), {}, &files_));
    NewStores();
  }
  void TearDown() override {
    pages_.clear();
    storages_.clear();
    tasks_.RunUntilIdle();
    EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  }
  base::FilePath path() const { return temp_.GetPath().AppendASCII("profile"); }
  void NewStores() {
    stores_ = base::MakeRefCounted<RecordStores>(files_, base::BindPostTaskToCurrentDefault(
        base::BindLambdaForTesting([this](FileStatus status) { errors_.push_back(status); })));
    files_->SetDamageObserver([post = base::BindPostTaskToCurrentDefault(base::BindLambdaForTesting(
        [this](const std::string& domain) { damaged_.push_back(domain); }))](const std::string& domain) {
      post.Run(domain);
    });
  }
  // The service that a context keeps for one site.
  AlloyRecordLocalStorage& Storage(std::string_view url) {
    storages_.push_back(std::make_unique<Owner>(
        base::MakeRefCounted<AlloyRecordLocalStorage>(stores_, Site(url))));
    return *storages_.back()->storage;
  }
  std::unique_ptr<Page> Open(AlloyRecordLocalStorage& storage, std::string_view url) {
    return std::make_unique<Page>([&](auto receiver) { storage.Bind(Key(url), std::move(receiver)); });
  }
  bool CloseAll() {
    base::test::TestFuture<bool> closed;
    stores_->CloseAll(kLimit, closed.GetCallback());
    return closed.Get();
  }
  // Lock and unlock, as the profile does it after its contexts are gone.
  void Relock() {
    storages_.clear();
    ASSERT_TRUE(CloseAll());
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    stores_ = nullptr;
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
    NewStores();
  }
  bool HasDatabase(std::string_view url) {
    return stores_->HasFile(GURL(url), Site(url), kPurpose, AlloyRecordLocalStorage::kFileName) ==
           FileStatus::kOk;
  }
  scoped_refptr<RecordShard> Shard(std::string_view url) {
    base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> result;
    stores_->Open(GURL(url), Site(url), kPurpose, RecordStores::Admission::kCreate,
                  base::DoNothing(), result.GetCallback());
    EXPECT_EQ(FileStatus::kOk, result.Get<0>());
    return std::get<1>(result.Take());
  }
  std::string Contents(std::string_view url) {
    auto shard = Shard(url);
    std::shared_ptr<RecordFile> file;
    EXPECT_EQ(FileStatus::kOk, shard->files().OpenFile(shard->capability(), kPurpose,
        AlloyRecordLocalStorage::kFileName, RecordOpen::kOpen, &file));
    RecordFileInfo info;
    EXPECT_EQ(FileStatus::kOk, file->GetInfo(&info));
    std::string bytes(info.length, 0);
    size_t read = 0;
    EXPECT_EQ(FileStatus::kOk, file->Read(0, base::as_writable_byte_span(bytes), &read));
    EXPECT_EQ(bytes.size(), read);
    return bytes;
  }
  bool Delete(AlloyRecordLocalStorage& storage, std::string_view url) {
    base::test::TestFuture<bool> deleted;
    storage.Delete(Key(url), deleted.GetCallback());
    return deleted.Get();
  }
  // It has a value, but was closed without keeping the name of its log.
  void MakeDatabaseThatNeedsANewName() {
    EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
    storages_.clear();
    auto shard = Shard(kA);
    sql::Database db(shard->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
    ASSERT_TRUE(db.Open(base::FilePath(AlloyRecordLocalStorage::kFileName)));
    ASSERT_TRUE(db.Execute("UPDATE maps SET last_accessed=1"));
  }
  void FillDisk() {
    files_->SetFreeSpaceForTesting([] { return DiskSpace{.bytes = 1}; });
  }

  struct Owner {
    explicit Owner(scoped_refptr<AlloyRecordLocalStorage> storage) : storage(std::move(storage)) {}
    ~Owner() { storage->End(); }
    scoped_refptr<AlloyRecordLocalStorage> storage;
  };
  content::BrowserTaskEnvironment tasks_{base::test::TaskEnvironment::TimeSource::MOCK_TIME};
  base::ScopedTempDir temp_;
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<RecordStores> stores_;
  std::vector<std::unique_ptr<Owner>> storages_;
  std::vector<std::unique_ptr<Page>> pages_;
  std::vector<FileStatus> errors_;
  std::vector<std::string> damaged_;
  static constexpr char kA[] = "https://alpha.test/", kB[] = "https://beta.test/";
};

TEST_F(RecordLocalStorageTest, ValuesSurviveALock) {
  auto page = Open(Storage(kA), kA);
  EXPECT_EQ(Values(), page->Read());
  EXPECT_TRUE(page->Set("k", "one"));
  page.reset();
  Relock();
  EXPECT_EQ((Values{{"k", "one"}}), Open(Storage(kA), kA)->Read());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordLocalStorageTest, ADocumentThatNeverUsesItOpensNothing) {
  auto page = Open(Storage(kA), kA);
  page->FlushPipe();
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  EXPECT_EQ(FileStatus::kNotFound,
            stores_->HasFile(GURL(kA), Site(kA), kPurpose, AlloyRecordLocalStorage::kFileName));
}

TEST_F(RecordLocalStorageTest, ChangesSentBeforeThePipeClosesAreSavedByALock) {
  auto page = Open(Storage(kA), kA);
  page->Read();
  storages_.clear();
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(base::TimeDelta::Max(), closed.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(closed.IsReady());
  for (int i = 0; i < 50; ++i) page->Send("k", base::NumberToString(i));
  page.reset();
  EXPECT_TRUE(closed.Get());
  Relock();
  EXPECT_EQ((Values{{"k", "49"}}), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, ChangesSentWhileTheDatabaseOpensAreSaved) {
  auto page = Open(Storage(kA), kA);
  page->Send("k", "early");
  page.reset();
  // The lock waits as soon as the first change has asked for the database.
  ASSERT_TRUE(base::test::RunUntil([&] { return stores_->HasOpenStoresForTesting(); }));
  storages_.clear();
  EXPECT_TRUE(CloseAll());
  Relock();
  EXPECT_EQ((Values{{"k", "early"}}), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, AFirstUseWhileTheProfileClosesIsSaved) {
  auto page = Open(Storage(kA), kA);
  page->FlushPipe();
  storages_.clear();
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(kLimit, closed.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(closed.IsReady());
  page->Send("k", "last");
  page.reset();
  EXPECT_TRUE(closed.Get());
  Relock();
  EXPECT_EQ((Values{{"k", "last"}}), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, APageThatComesWhileTheProfileClosesGetsNoStorage) {
  auto old_page = Open(Storage(kA), kA);
  old_page->FlushPipe();
  base::test::TestFuture<bool> closed;
  stores_->CloseAll(base::TimeDelta::Max(), closed.GetCallback());
  auto page = Open(Storage(kA), kA);
  page->Send("k", "late");
  ASSERT_TRUE(base::test::RunUntil([&] { return !page->connected(); }));
  old_page.reset();
  EXPECT_TRUE(closed.Get());
  EXPECT_FALSE(HasDatabase(kA));
}

TEST_F(RecordLocalStorageTest, APageThatNeverClosesDoesNotLoseWhatWasRead) {
  auto page = Open(Storage(kA), kA);
  EXPECT_TRUE(page->Set("k", "read"));
  storages_.clear();
  EXPECT_FALSE(CloseAll());
  EXPECT_EQ(FileStatus::kOk, files_->Lock());
  page.reset();
  tasks_.RunUntilIdle();
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  files_.reset(); stores_ = nullptr;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
  NewStores();
  EXPECT_EQ((Values{{"k", "read"}}), Open(Storage(kA), kA)->Read());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordLocalStorageTest, TabsShareValuesAndHearOfChanges) {
  auto& storage = Storage(kA);
  auto one = Open(storage, kA), two = Open(storage, kA);
  one->Read(); two->Read();
  EXPECT_TRUE(one->Set("k", "v"));
  two->FlushPipe();
  EXPECT_EQ(std::vector<std::string>{"k=v"}, two->events());
  EXPECT_EQ((Values{{"k", "v"}}), two->Read());
}

TEST_F(RecordLocalStorageTest, OriginsOfASiteShareADatabaseButNoValues) {
  auto& storage = Storage(kA);
  const std::vector<std::string> urls = {kA, "http://alpha.test/", "https://www.alpha.test/", "https://alpha.test:81/"};
  for (const auto& url : urls) EXPECT_TRUE(Open(storage, url)->Set("k", url));
  Relock();
  auto& again = Storage(urls[2]);
  for (const auto& url : urls) EXPECT_EQ((Values{{"k", url}}), Open(again, url)->Read()) << url;
}

TEST_F(RecordLocalStorageTest, ANewContextWaitsForTheChangesOfTheOldOne) {
  auto old_page = Open(Storage(kA), kA);
  old_page->Read();
  storages_.clear();
  auto page = Open(Storage(kA), kA);
  base::test::TestFuture<Values> values;
  page->Load(values.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_FALSE(values.IsReady());
  old_page->Send("k", "last");
  old_page.reset();
  EXPECT_EQ((Values{{"k", "last"}}), values.Get());
}

TEST_F(RecordLocalStorageTest, AnUnusedDatabaseClosesAndOpensAgain) {
  auto& storage = Storage(kA);
  auto page = Open(storage, kA);
  EXPECT_TRUE(page->Set("k", "v"));
  tasks_.FastForwardBy(AlloyRecordLocalStorage::kIdleTime * 2);
  EXPECT_TRUE(stores_->HasOpenStoresForTesting());
  page.reset();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(stores_->HasOpenStoresForTesting());
  tasks_.FastForwardBy(AlloyRecordLocalStorage::kIdleTime);
  EXPECT_FALSE(stores_->HasOpenStoresForTesting());
  EXPECT_EQ((Values{{"k", "v"}}), Open(storage, kA)->Read());
}

TEST_F(RecordLocalStorageTest, OnlySomeUnusedDatabasesStayOpen) {
  for (size_t i = 0; i < AlloyRecordLocalStorage::kIdleStores + 1; ++i) {
    const auto url = "https://site" + base::NumberToString(i) + ".test/";
    EXPECT_TRUE(Open(Storage(url), url)->Set("k", "v"));
    tasks_.RunUntilIdle();
  }
  // The last one had no place left, so it is closed without waiting for the clock.
  const auto last = "https://site" + base::NumberToString(AlloyRecordLocalStorage::kIdleStores) + ".test/";
  base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> result;
  stores_->Open(GURL(last), Site(last), kPurpose, RecordStores::Admission::kExisting,
                base::DoNothing(), result.GetCallback());
  tasks_.RunUntilIdle();
  EXPECT_TRUE(result.IsReady());
}

TEST_F(RecordLocalStorageTest, ADamagedDatabaseIsNeitherAnsweredNorReplaced) {
  const std::string garbage(8192, 'x');
  {
    auto shard = Shard(kA);
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, shard->files().OpenFile(shard->capability(), kPurpose,
        AlloyRecordLocalStorage::kFileName, RecordOpen::kOpenOrCreate, &file));
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(garbage)));
    ASSERT_EQ(FileStatus::kOk, file->Sync());
  }
  auto page = Open(Storage(kA), kA);
  base::test::TestFuture<Values> values;
  page->Load(values.GetCallback());
  page->Send("k", "v");
  ASSERT_TRUE(base::test::RunUntil([&] { return !damaged_.empty(); }));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
  EXPECT_FALSE(values.IsReady());
  EXPECT_TRUE(page->connected());
  // Another site goes on.
  auto other = Open(Storage(kB), kB);
  EXPECT_TRUE(other->Set("k", "v"));
  EXPECT_EQ((Values{{"k", "v"}}), other->Read());
  // The site or the profile closes now. It does not wait for this page.
  other.reset();
  Relock();
  EXPECT_EQ(garbage, Contents(kA));
}

// The database answers that it could not do it, and reports why. Whoever asked hears of
// it once.
TEST_F(RecordLocalStorageTest, AnOperationThatMeetsDamageIsAnsweredOnce) {
  for (const bool remove : {true, false}) {
    const std::string url = remove ? kA : kB;
    auto& storage = Storage(url);
    auto page = Open(storage, url);
    EXPECT_TRUE(page->Set("k", "v"));
    RecordInfo record;
    ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(GURL(url), Site(url), false, &record));
    files_->ReportDamage(record.id);
    if (remove) {
      EXPECT_FALSE(Delete(storage, url));
    } else {
      base::test::TestFuture<AlloyRecordLocalStorage::Usage> usage;
      storage.GetUsage(usage.GetCallback());
      EXPECT_TRUE(usage.Wait());
    }
    tasks_.RunUntilIdle();
    EXPECT_EQ(record.domain, damaged_.back());
  }
  EXPECT_TRUE(errors_.empty());
}

// Clearing data is no page that somebody ends. It hears that the values are still there.
TEST_F(RecordLocalStorageTest, NoOperationWaitsForADamagedDatabase) {
  EXPECT_TRUE(Open(Storage(kB), kB)->Set("k", "v"));
  {
    // A database that had been open would have a log, and be read from that.
    auto shard = Shard(kA);
    std::shared_ptr<RecordFile> file;
    ASSERT_EQ(FileStatus::kOk, shard->files().OpenFile(shard->capability(), kPurpose,
        AlloyRecordLocalStorage::kFileName, RecordOpen::kOpenOrCreate, &file));
    ASSERT_EQ(FileStatus::kOk, file->Write(0, base::as_byte_span(std::string(8192, 'x'))));
    ASSERT_EQ(FileStatus::kOk, file->Sync());
  }
  auto& storage = Storage(kA);
  auto page = Open(storage, kA);
  base::test::TestFuture<Values> values;
  page->Load(values.GetCallback());
  // The first meets the damage, the second finds it.
  for (int i = 0; i < 2; ++i) {
    base::test::TestFuture<AlloyRecordLocalStorage::Usage> usage;
    storage.GetUsage(usage.GetCallback());
    EXPECT_FALSE(usage.Take());
    EXPECT_FALSE(Delete(storage, kA));
  }
  EXPECT_FALSE(values.IsReady());
  EXPECT_TRUE(Delete(Storage(kB), kB));
  EXPECT_EQ(std::vector<std::string>{"alpha.test"}, damaged_);
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordLocalStorageTest, AMapThatCannotBeReadIsNotAnswered) {
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  storages_.clear();
  {
    auto shard = Shard(kA);
    sql::Database db(shard->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
    ASSERT_TRUE(db.Open(base::FilePath(AlloyRecordLocalStorage::kFileName)));
    ASSERT_TRUE(db.Execute("ALTER TABLE map_entries RENAME TO lost"));
  }
  const auto before = Contents(kA);
  auto page = Open(Storage(kA), kA);
  base::test::TestFuture<Values> values;
  page->Load(values.GetCallback());
  page->Send("k", "other");
  ASSERT_TRUE(base::test::RunUntil([&] { return !damaged_.empty(); }));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(values.IsReady());
  Relock();
  EXPECT_EQ(before, Contents(kA));
}

TEST_F(RecordLocalStorageTest, AFullDiskRefusesNewValuesAndLosesNone) {
  auto& storage = Storage(kA);
  auto page = Open(storage, kA);
  EXPECT_TRUE(page->Set("before", "v"));
  page.reset();
  tasks_.RunUntilIdle();
  page = Open(storage, kA);
  page->Read();
  FillDisk();
  // Accepted before anyone knows that the disk is full.
  EXPECT_TRUE(page->Set("during", "v"));
  tasks_.FastForwardBy(base::Minutes(5));
  EXPECT_FALSE(page->Set("refused", "v"));
  page->FlushPipe();
  EXPECT_EQ("refused refused", page->events().back());
  EXPECT_EQ((Values{{"before", "v"}, {"during", "v"}}), page->Read());
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(files_->unlocked());
  files_->SetFreeSpaceForTesting({});
  tasks_.FastForwardBy(base::Hours(1));
  EXPECT_TRUE(page->Set("after", "v"));
  page.reset();
  Relock();
  EXPECT_EQ((Values{{"after", "v"}, {"before", "v"}, {"during", "v"}}), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, AFullDiskHasNoRoomForANewDatabaseButReadsAnOldOne) {
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  Shard(kB);
  Relock();
  FillDisk();
  EXPECT_EQ((Values{{"k", "v"}}), Open(Storage(kA), kA)->Read());
  auto page = Open(Storage(kB), kB);
  EXPECT_EQ(Values(), page->Read());
  EXPECT_FALSE(page->Set("k", "v"));
  EXPECT_EQ(Values(), page->Read());
  EXPECT_TRUE(errors_.empty());
  page.reset();
  storages_.clear();
  tasks_.RunUntilIdle();
  files_->SetFreeSpaceForTesting({});
  EXPECT_TRUE(Open(Storage(kB), kB)->Set("k", "v"));
}

TEST_F(RecordLocalStorageTest, AFullDiskNeverMakesAnExistingDatabaseLookEmpty) {
  MakeDatabaseThatNeedsANewName();
  FillDisk();
  auto page = Open(Storage(kA), kA);
  base::test::TestFuture<Values> values;
  page->Load(values.GetCallback());
  page->Send("l", "sent");
  tasks_.FastForwardBy(3 * AlloyRecordLocalStorage::kRetryTime);
  // No answer, and no error: nothing is damaged.
  EXPECT_FALSE(values.IsReady());
  EXPECT_TRUE(page->connected());
  EXPECT_TRUE(errors_.empty());
  EXPECT_TRUE(files_->unlocked());
  // The same page gets its values once there is room.
  files_->SetFreeSpaceForTesting({});
  tasks_.FastForwardBy(AlloyRecordLocalStorage::kRetryTime);
  EXPECT_EQ((Values{{"k", "v"}}), values.Get());
  page.reset();
  Relock();
  EXPECT_EQ((Values{{"k", "v"}, {"l", "sent"}}), Open(Storage(kA), kA)->Read());
  EXPECT_TRUE(errors_.empty());
}

TEST_F(RecordLocalStorageTest, ALockDoesNotWaitForRoomToOpenADatabase) {
  for (const bool room : {false, true}) {
    SCOPED_TRACE(room);
    MakeDatabaseThatNeedsANewName();
    FillDisk();
    auto page = Open(Storage(kA), kA);
    page->Send("l", "sent");
    page->FlushPipe();
    tasks_.RunUntilIdle();
    if (room) files_->SetFreeSpaceForTesting({});
    page.reset();
    Relock();
    files_->SetFreeSpaceForTesting({});
    EXPECT_TRUE(errors_.empty());
    // The lock tries once more, for what the page has sent.
    Values expected{{"k", "v"}};
    if (room) expected["l"] = "sent";
    EXPECT_EQ(expected, Open(Storage(kA), kA)->Read());
    storages_.clear();
    tasks_.RunUntilIdle();
  }
}

TEST_F(RecordLocalStorageTest, ASiteWaitingForRoomCanBeDeleted) {
  MakeDatabaseThatNeedsANewName();
  FillDisk();
  auto page = Open(Storage(kA), kA);
  page->Send("l", "sent");
  page->FlushPipe();
  tasks_.RunUntilIdle();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(GURL(kA), Site(kA), false, &record));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
  base::test::TestFuture<bool> retired;
  stores_->Retire(GURL(kA), Site(kA), retired.GetCallback());
  EXPECT_TRUE(retired.Get());
  EXPECT_TRUE(errors_.empty());
  files_->SetFreeSpaceForTesting({});
  storages_.clear();
  EXPECT_EQ(Values(), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, ADeletedSiteStaysEmptyWhilePagesStillWrite) {
  auto one = Open(Storage(kA), kA), two = Open(*storages_.back()->storage, kA);
  auto other = Open(Storage(kB), kB);
  EXPECT_TRUE(one->Set("k", "old"));
  EXPECT_TRUE(two->Set("l", "old"));
  EXPECT_TRUE(other->Set("k", "kept"));
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(GURL(kA), Site(kA), false, &record));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
  one->Send("k", "late");
  storages_.erase(storages_.begin());
  base::test::TestFuture<bool> retired;
  stores_->Retire(GURL(kA), Site(kA), retired.GetCallback());
  two->Send("l", "late");
  EXPECT_TRUE(retired.Get());
  two->Send("l", "later");
  tasks_.RunUntilIdle();
  EXPECT_FALSE(HasDatabase(kA));
  EXPECT_EQ(Values(), Open(Storage(kA), kA)->Read());
  EXPECT_TRUE(errors_.empty());
  other.reset();
  Relock();
  EXPECT_EQ(Values(), Open(Storage(kA), kA)->Read());
  EXPECT_EQ((Values{{"k", "kept"}}), Open(Storage(kB), kB)->Read());
}

TEST_F(RecordLocalStorageTest, UsageAndDeletionWorkWithoutAPage) {
  const std::string www = "https://www.alpha.test/";
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  EXPECT_TRUE(Open(*storages_.back()->storage, www)->Set("k", "v"));
  Relock();
  auto& storage = Storage(kA);
  base::test::TestFuture<AlloyRecordLocalStorage::Usage> usage;
  storage.GetUsage(usage.GetCallback());
  ASSERT_TRUE(usage.Get());
  EXPECT_EQ(2u, usage.Get()->size());
  EXPECT_TRUE(Delete(storage, kA));
  EXPECT_EQ(Values(), Open(storage, kA)->Read());
  EXPECT_EQ((Values{{"k", "v"}}), Open(storage, www)->Read());
  // A site without a database does not get one.
  EXPECT_TRUE(Delete(Storage(kB), kB));
  EXPECT_FALSE(HasDatabase(kB));
}

TEST_F(RecordLocalStorageTest, ADeletedKeyLeavesNoValueInTheDatabase) {
  for (bool loaded : {false, true}) {
    SCOPED_TRACE(loaded);
    auto& storage = Storage(kA);
    auto page = Open(storage, kA);
    EXPECT_TRUE(page->Set("k", "v"));
    if (!loaded) {
      page.reset();
      tasks_.RunUntilIdle();
      tasks_.FastForwardBy(AlloyRecordLocalStorage::kIdleTime);
    }
    EXPECT_TRUE(Delete(storage, kA));
    page.reset();
    storages_.clear();
    auto shard = Shard(kA);
    sql::Database db(shard->Options(sql::DatabaseOptions().set_wal_mode(true)), sql::test::kTestTag);
    ASSERT_TRUE(db.Open(base::FilePath(AlloyRecordLocalStorage::kFileName)));
    sql::Statement rows(db.GetUniqueStatement("SELECT COUNT(*) FROM map_entries"));
    ASSERT_TRUE(rows.Step());
    EXPECT_EQ(0, rows.ColumnInt(0));
  }
}

TEST_F(RecordLocalStorageTest, ADeletionThatAFullDiskRefusesDoesNotCountAsDone) {
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  Relock();
  FillDisk();
  auto& storage = Storage(kA);
  EXPECT_FALSE(Delete(storage, kA));
  EXPECT_EQ((Values{{"k", "v"}}), Open(storage, kA)->Read());
  EXPECT_TRUE(errors_.empty());
  files_->SetFreeSpaceForTesting({});
  EXPECT_TRUE(Delete(storage, kA));
  EXPECT_EQ(Values(), Open(storage, kA)->Read());
}

TEST_F(RecordLocalStorageTest, ALockedRecordStillHasItsValues) {
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  storages_.clear();
  ASSERT_TRUE(CloseAll());
  for (const bool locked : {false, true}) {
    SCOPED_TRACE(locked);
    if (locked) ASSERT_EQ(FileStatus::kOk, files_->Lock());
    auto& storage = Storage(kA);
    EXPECT_FALSE(Delete(storage, kA));
    base::test::TestFuture<AlloyRecordLocalStorage::Usage> usage;
    storage.GetUsage(usage.GetCallback());
    EXPECT_FALSE(usage.Get());
  }
  EXPECT_TRUE(errors_.empty());
  storages_.clear();
  tasks_.RunUntilIdle();
  stores_ = nullptr;
  files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path(), TestKey(), &files_));
  NewStores();
  EXPECT_EQ((Values{{"k", "v"}}), Open(Storage(kA), kA)->Read());
}

TEST_F(RecordLocalStorageTest, ASiteThatIsBeingDeletedHasNothingLeft) {
  EXPECT_TRUE(Open(Storage(kA), kA)->Set("k", "v"));
  storages_.clear();
  tasks_.RunUntilIdle();
  RecordInfo record;
  base::UnguessableToken ticket;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(GURL(kA), Site(kA), false, &record));
  ASSERT_EQ(FileStatus::kOk, files_->RetireRecordWithSettings(record.id, {}, &ticket));
  EXPECT_TRUE(Delete(Storage(kA), kA));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &deletion));
  EXPECT_TRUE(Delete(Storage(kA), kA));
}

// The routes from a storage partition: what reaches a record, and what does not.
class RecordLocalStorageRoutingTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(temp_.GetPath().AppendASCII("profile"), TestKey(), {}, &files_));
    prefs_ = base::MakeRefCounted<SitePrefStore>(files_, base::DoNothing());
    ASSERT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, prefs_->ReadPrefs());
    configuration_ = MakeSiteProfileConfiguration(files_->ProfileCapability(StorePurpose::kProfileSettings),
        prefs_->CreateNativeView(), prefs_, {});
    stores_ = base::MakeRefCounted<RecordStores>(files_, base::DoNothing());
    SetRecordStores(*configuration_, stores_);
    encrypted_ = std::make_unique<TestingProfile>();
    ASSERT_TRUE(configuration_->BeginConstruction());
    configuration_->SetTeardownHandler(base::DoNothing());
    configuration_->Attach(*encrypted_);
    configuration_->ConstructionFinished();
  }
  void TearDown() override {
    content::ShutdownAlloyEmbeddedState(*encrypted_);
    task_environment()->RunUntilIdle();
    EXPECT_FALSE(stores_->HasOpenStoresForTesting());
    encrypted_.reset();
    configuration_.reset();
    stores_ = nullptr;
    prefs_ = nullptr;
    task_environment()->RunUntilIdle();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  static content::StoragePartitionImpl& Default(content::BrowserContext& context) {
    return *static_cast<content::StoragePartitionImpl*>(context.GetDefaultStoragePartition());
  }
  // Whether a record takes this pipe.
  static bool Taken(content::StoragePartitionImpl& partition, const blink::StorageKey& key) {
    mojo::Remote<blink::mojom::StorageArea> area;
    auto receiver = area.BindNewPipeAndPassReceiver();
    const bool taken = content::BindAlloyRecordLocalStorage(partition, key, receiver);
    EXPECT_NE(taken, receiver.is_valid());
    return taken;
  }
  std::unique_ptr<Page> Open(std::string_view url) {
    return std::make_unique<Page>([&](auto receiver) {
      EXPECT_TRUE(content::BindAlloyRecordLocalStorage(Default(*encrypted_), Key(url), receiver));
    });
  }
  base::ScopedTempDir temp_;
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<SitePrefStore> prefs_;
  scoped_refptr<RecordStores> stores_;
  std::unique_ptr<NativeProfileConfiguration> configuration_;
  std::unique_ptr<TestingProfile> encrypted_;
};

TEST_F(RecordLocalStorageRoutingTest, OnlyFirstPartyKeysOfTheDefaultEncryptedPartitionReachARecord) {
  const auto alpha = Site("https://alpha.test");
  const net::SchemefulSite alpha_site(alpha), beta_site(Site("https://beta.test"));
  using Ancestor = blink::mojom::AncestorChainBit;
  auto& partition = Default(*encrypted_);
  EXPECT_TRUE(Taken(partition, Key("https://alpha.test")));
  EXPECT_TRUE(Taken(partition, Key("http://127.0.0.1:81")));
  EXPECT_FALSE(Taken(partition, blink::StorageKey::CreateWithNonce(alpha, base::UnguessableToken::Create())));
  EXPECT_FALSE(Taken(partition, blink::StorageKey::Create(alpha, beta_site, Ancestor::kCrossSite)));
  EXPECT_FALSE(Taken(partition, blink::StorageKey::Create(alpha, alpha_site, Ancestor::kCrossSite)));
  EXPECT_FALSE(Taken(partition, blink::StorageKey::CreateFirstParty(url::Origin())));
  EXPECT_FALSE(Taken(partition, Key("file:///page")));
  EXPECT_FALSE(Taken(*static_cast<content::StoragePartitionImpl*>(encrypted_->GetStoragePartition(
      content::StoragePartitionConfig::Create(encrypted_.get(), "guest", "part", false))), Key("https://alpha.test")));
  TestingProfile memory, stateless;
  RequestContextPolicy::AttachMemory(memory);
  RequestContextPolicy::AttachStateless(stateless, NetworkState::kKeep);
  EXPECT_FALSE(Taken(Default(memory), Key("https://alpha.test")));
  EXPECT_FALSE(Taken(Default(stateless), Key("https://alpha.test")));
  EXPECT_FALSE(Taken(Default(*profile()), Key("https://alpha.test")));
}

TEST_F(RecordLocalStorageRoutingTest, ClearingFollowsTheFilterAndTheKey) {
  const std::vector<std::string> urls = {"https://alpha.test/", "https://www.alpha.test/", "https://beta.test/", "https://gamma.test/"};
  for (const auto& url : urls) EXPECT_TRUE(Open(url)->Set("k", "v"));
  const auto left = [&] {
    std::string found;
    for (const auto& url : urls) found += Open(url)->Read().empty() ? '-' : '+';
    return found;
  };
  auto& partition = Default(*encrypted_);
  const auto clear = [&](content::BrowsingDataFilterBuilder* filter) {
    base::test::TestFuture<void> cleared;
    partition.ClearData(content::StoragePartition::REMOVE_DATA_MASK_LOCAL_STORAGE, filter, {}, nullptr,
                        false, base::Time(), base::Time::Max(), cleared.GetCallback());
    EXPECT_TRUE(cleared.Wait());
  };
  EXPECT_EQ("++++", left());
  auto origin = content::BrowsingDataFilterBuilder::Create(content::BrowsingDataFilterBuilder::Mode::kDelete);
  origin->AddOrigin(Site(urls[1]));
  clear(origin.get());
  EXPECT_EQ("+-++", left());
  base::test::TestFuture<void> deleted;
  partition.GetDOMStorageContext()->DeleteLocalStorage(Key(urls[2]), deleted.GetCallback());
  EXPECT_TRUE(deleted.Wait());
  EXPECT_EQ("+--+", left());
  auto rest = content::BrowsingDataFilterBuilder::Create(content::BrowsingDataFilterBuilder::Mode::kPreserve);
  rest->AddRegisterableDomain("gamma.test");
  clear(rest.get());
  EXPECT_EQ("---+", left());
  clear(nullptr);
  EXPECT_EQ("----", left());
}

TEST_F(RecordLocalStorageRoutingTest, NothingCountsAsClearedInALockedProfile) {
  EXPECT_TRUE(Open("https://alpha.test/")->Set("k", "v"));
  auto& partition = Default(*encrypted_);
  const auto clear = [](content::StoragePartitionImpl& partition) {
    base::test::TestFuture<bool> all, one;
    content::ClearAlloyRecordLocalStorage(partition, nullptr, {}, nullptr, base::Time(),
                                          base::Time::Max(), all.GetCallback());
    content::DeleteAlloyRecordLocalStorage(partition, Key("https://alpha.test/"), one.GetCallback());
    EXPECT_EQ(all.Get(), one.Get());
    return all.Get();
  };
  EXPECT_FALSE(content::HasLockedAlloyRecords(partition));
  EXPECT_TRUE(clear(partition));
  // A context without records has nothing to clear there.
  EXPECT_FALSE(content::HasLockedAlloyRecords(Default(*profile())));
  EXPECT_TRUE(clear(Default(*profile())));
  content::ShutdownAlloyEmbeddedState(*encrypted_);
  task_environment()->RunUntilIdle();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  EXPECT_TRUE(content::HasLockedAlloyRecords(partition));
  EXPECT_FALSE(clear(partition));
}

// Between the damage and the end of the pages the context still lives, but its records
// only refuse. That must not look like an empty site.
TEST_F(RecordLocalStorageRoutingTest, NothingCountsAsClearedOnFilesThatDamageHasClosed) {
  EXPECT_TRUE(Open("https://alpha.test/")->Set("k", "v"));
  auto& partition = Default(*encrypted_);
  files_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  RecordInfo record;
  const GURL other("https://beta.test/");
  ASSERT_NE(FileStatus::kOk, files_->ResolveRecord(other, url::Origin::Create(other), true, &record));
  ASSERT_FALSE(files_->unlocked());
  EXPECT_TRUE(content::HasLockedAlloyRecords(partition));
  auto one_site = content::BrowsingDataFilterBuilder::Create(content::BrowsingDataFilterBuilder::Mode::kDelete);
  one_site->AddRegisterableDomain("alpha.test");
  for (auto* filter : {static_cast<content::BrowsingDataFilterBuilder*>(nullptr), one_site.get()}) {
    base::test::TestFuture<bool> cleared;
    content::ClearAlloyRecordLocalStorage(partition, filter, {}, nullptr, base::Time(),
                                          base::Time::Max(), cleared.GetCallback());
    EXPECT_FALSE(cleared.Get()) << (filter ? "one site" : "everything");
  }
  base::test::TestFuture<bool> key;
  content::DeleteAlloyRecordLocalStorage(partition, Key("https://alpha.test/"), key.GetCallback());
  EXPECT_FALSE(key.Get());
}

TEST_F(RecordLocalStorageRoutingTest, ClearingEverythingIsNotCompleteBesideADamagedSite) {
  EXPECT_TRUE(Open("https://alpha.test/")->Set("k", "v"));
  EXPECT_TRUE(Open("https://beta.test/")->Set("k", "v"));
  task_environment()->RunUntilIdle();
  RecordInfo record;
  const GURL alpha("https://alpha.test/");
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(alpha, url::Origin::Create(alpha), false, &record));
  files_->ReportDamage(record.id);
  base::test::TestFuture<bool> all;
  content::ClearAlloyRecordLocalStorage(Default(*encrypted_), nullptr, {}, nullptr, base::Time(),
                                        base::Time::Max(), all.GetCallback());
  EXPECT_FALSE(all.Get());
  EXPECT_EQ(Values(), Open("https://beta.test/")->Read());
  EXPECT_TRUE(files_->unlocked());
}

TEST_F(RecordLocalStorageRoutingTest, ASessionOnlySiteLosesItsStoredValuesAndStoresNoMore) {
  const std::string site = "https://alpha.test/", other = "https://beta.test/";
  EXPECT_TRUE(Open(site)->Set("k", "v"));
  EXPECT_TRUE(Open(other)->Set("k", "v"));
  auto* settings = HostContentSettingsMapFactory::GetForProfile(encrypted_.get());
  encrypted_->SetExtensionSpecialStoragePolicy(base::MakeRefCounted<ExtensionSpecialStoragePolicy>(
      CookieSettingsFactory::GetForProfile(encrypted_.get()).get()));
  settings->SetContentSettingDefaultScope(GURL(site), GURL(site), ContentSettingsType::COOKIES,
                                          CONTENT_SETTING_SESSION_ONLY);
  EXPECT_FALSE(Taken(Default(*encrypted_), Key(site)));
  settings->SetContentSettingDefaultScope(GURL(site), GURL(site), ContentSettingsType::COOKIES,
                                          CONTENT_SETTING_ALLOW);
  EXPECT_EQ(Values(), Open(site)->Read());
  EXPECT_EQ((Values{{"k", "v"}}), Open(other)->Read());
}

TEST_F(RecordLocalStorageRoutingTest, RetiringASiteEndsItsStorageAndGivesNoneUntilItIsDone) {
  auto page = Open("https://alpha.test/"), other = Open("https://beta.test/");
  EXPECT_TRUE(page->Set("k", "v"));
  EXPECT_TRUE(other->Set("k", "v"));
  RecordInfo record;
  const GURL site("https://alpha.test/");
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(site, url::Origin::Create(site), false, &record));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, {}, &deletion));
  auto publish = content::BeginAlloyFirstPartyRetirement(*encrypted_, *net::AlloyNetworkRecordTarget::FromPrincipal(site, url::Origin::Create(site)));
  auto refused = Open("https://alpha.test/");
  refused->Send("k", "late");
  EXPECT_TRUE(base::test::RunUntil([&] { return !page->connected() && !refused->connected(); }));
  EXPECT_TRUE(other->Set("k", "w"));
  std::move(publish).Run();
  EXPECT_EQ(Values(), Open("https://alpha.test/")->Read());
}

}  // namespace
}  // namespace alloy::site_records
