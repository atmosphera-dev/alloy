// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/site_pref_store.h"

#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/test/task_environment.h"
#include "base/threading/thread_restrictions.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/thread_pool.h"
#include "brave/alloy/site_records/record_value_store.h"

#include <algorithm>
#include <atomic>
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"
#include "url/url_util.h"

namespace alloy::site_records {
namespace {
SecretKey AsyncKey() { ObjectId key; key.fill(0x27); return SecretKey(key); }
url::Origin BoundaryManagedOrigin(size_t serialized_length) {
  // Two legal DNS labels plus .test; https:// contributes eight bytes.
  return url::Origin::Create(GURL("https://" + std::string(63, 'a') + "." +
      std::string(serialized_length - 8 - 63 - 1 - 5, 'b') + ".test"));
}
url::Origin NearMaximumManagedOrigin() {
  // 253-byte hostname, with every label within the 63-byte DNS limit.
  return url::Origin::Create(GURL("https://" + std::string(63, 'a') + "." +
      std::string(63, 'b') + "." + std::string(63, 'c') + "." +
      std::string(56, 'd') + ".test"));
}

TEST(ManagedOriginDatabaseTest, BoundaryPreservesLegacyAndBoundsLongNames) {
  const auto short_origin = url::Origin::Create(GURL("https://alpha.test"));
  EXPECT_EQ(base::FilePath("/managed-" + base::HexEncode(short_origin.Serialize())),
            ManagedOriginDatabasePath(short_origin));
  for (size_t length : {123u, 124u}) {
    const auto origin = BoundaryManagedOrigin(length);
    ASSERT_FALSE(origin.opaque()); ASSERT_EQ(length, origin.Serialize().size());
    const auto path = ManagedOriginDatabasePath(origin);
    EXPECT_EQ(path, ManagedOriginDatabasePath(origin));
    EXPECT_LE(path.BaseName().value().size(), 255u);
    EXPECT_EQ(base::FilePath("/"), path.DirName());
    const base::FilePath legacy("/managed-" + base::HexEncode(origin.Serialize()));
    if (length == 123) EXPECT_EQ(legacy, path);
    else EXPECT_NE(legacy, path);
  }
}

TEST(ManagedOriginDatabaseTest, MaximumHostnameIsBoundedAndOriginPartsStayDistinct) {
  const auto origin = NearMaximumManagedOrigin();
  ASSERT_FALSE(origin.opaque()); ASSERT_EQ(253u, origin.host().size());
  const auto path = ManagedOriginDatabasePath(origin);
  EXPECT_LE(path.BaseName().value().size(), 255u);
  EXPECT_EQ(path, ManagedOriginDatabasePath(origin));
  EXPECT_EQ(base::FilePath("/"), path.DirName());
  EXPECT_EQ(path.BaseName().value().size(),
            ManagedOriginDatabasePath(BoundaryManagedOrigin(124)).BaseName().value().size());
  const std::vector<url::Origin> variants = {
      url::Origin::Create(GURL("http://" + origin.host())),
      url::Origin::Create(GURL("https://" + origin.host() + ":8443")),
      url::Origin::Create(GURL("https://z" + origin.host().substr(1)))};
  for (const auto& variant : variants) {
    ASSERT_FALSE(variant.opaque());
    EXPECT_NE(path, ManagedOriginDatabasePath(variant));
    EXPECT_LE(ManagedOriginDatabasePath(variant).BaseName().value().size(), 255u);
  }
}

class SitePrefStoreAsyncTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir()); path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path_, AsyncKey(), {}, &files_));
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
  }
  void Initialize() {
    bool called = false;
    { base::ScopedDisallowBlocking restricted;
      store_->InitializeAsync(base::BindLambdaForTesting([&](FileStatus status) {
        EXPECT_EQ(FileStatus::kOk, status); called = true;
      }));
      tasks_.RunUntilIdle();
    }
    ASSERT_TRUE(called);
  }
  void ColdRead(const GURL& outer, const GURL& embedded, bool expected) {
    store_.reset(); tasks_.RunUntilIdle();
    ASSERT_EQ(FileStatus::kOk, files_->Lock()); files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
    Initialize(); EXPECT_EQ(expected, store_->IsConsideredFirstParty(outer, embedded));
  }
  void ManagedValue(const url::Origin& origin, const std::string& expected, bool write) {
    auto binding = store_->BindManagedOrigin(origin); ASSERT_TRUE(binding);
    bool read = false;
    ASSERT_TRUE(binding->runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
      EXPECT_TRUE(binding->admitted.Run());
      auto native = binding->create.Run();
      if (!native) binding->error.Run(value_store::ValueStore::Status(
          value_store::ValueStore::READ_ONLY, "Managed configuration backend unavailable"));
      ASSERT_TRUE(native);
      if (write) {
        auto result = native->Set(value_store::ValueStore::DEFAULTS, "policy", base::Value(expected));
        if (!result.status().ok()) binding->error.Run(result.status());
        ASSERT_TRUE(result.status().ok());
      }
      auto result = native->Get("policy");
      if (!result.status().ok()) binding->error.Run(result.status());
      ASSERT_TRUE(result.status().ok());
      const auto* value = result.settings().FindString("policy");
      ASSERT_TRUE(value); EXPECT_EQ(expected, *value); read = true;
      // This local owner is destroyed on the binding FIFO, also on assertion failure.
    })));
    tasks_.RunUntilIdle(); EXPECT_TRUE(read);
    EXPECT_EQ(FileStatus::kOk, store_->last_status());
  }
  void SharedPreferenceRemainsWritable(const std::string& expected) {
    EXPECT_EQ(FileStatus::kOk, store_->last_status()); EXPECT_FALSE(store_->ReadOnly());
    store_->SetValue("appearance.theme", base::Value(expected), 0);
    ASSERT_EQ(FileStatus::kOk, store_->Flush());
    const base::Value* value = nullptr;
    ASSERT_TRUE(store_->GetValue("appearance.theme", &value));
    EXPECT_EQ(expected, value->GetString()); EXPECT_EQ(FileStatus::kOk, store_->last_status());
  }
  // Opens the store with its files on `io_` and gives alpha, beta and gamma a record.
  void OpenOnOwnSequence() {
    io_ = base::ThreadPool::CreateSequencedTaskRunner({base::MayBlock()});
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}), io_);
    Initialize();
    for (const auto& site : {a_, b_, c_})
      ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {GURL("https://listed.test/")}));
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(b_, {a_, c_}));
  }
  // Returns when all files work ordered so far is done. This sequence has not heard of it.
  void FilesOnly() {
    base::WaitableEvent done;
    io_->PostTask(FROM_HERE, base::BindLambdaForTesting([&] { done.Signal(); }));
    done.Wait();
  }
  bool KeyActive(const GURL& site) {
    RecordInfo record;
    return files_->ResolveRecord(site, url::Origin::Create(site), false, &record) == FileStatus::kOk;
  }
  std::vector<std::string> Domains() {
    std::vector<RecordInfo> records; std::vector<std::string> domains;
    EXPECT_EQ(FileStatus::kOk, files_->ListRecords(&records));
    for (const auto& record : records) domains.push_back(record.domain);
    return domains;
  }
  base::test::TaskEnvironment tasks_;
  scoped_refptr<base::SequencedTaskRunner> io_;
  base::ScopedTempDir temp_;
  base::FilePath path_;
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<SitePrefStore> store_;
  const GURL a_{"https://alpha.test/"}, b_{"https://beta.test/"}, c_{"https://gamma.test/"};
};

TEST_F(SitePrefStoreAsyncTest, ManagedOrigin124BytesDoesNotPoisonSharedPreferences) {
  Initialize();
  const auto origin = BoundaryManagedOrigin(124);
  ASSERT_FALSE(origin.opaque()); ASSERT_EQ(124u, origin.Serialize().size());
  SharedPreferenceRemainsWritable("before");
  ManagedValue(origin, "long-origin-policy", true);
  ManagedValue(url::Origin::Create(a_), "unrelated-policy", true);
  ManagedValue(origin, "long-origin-policy", false);
  SharedPreferenceRemainsWritable("after");
  ColdRead(a_, b_, false);
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &value)); EXPECT_EQ("after", value->GetString());
  ManagedValue(origin, "long-origin-policy", false);
  ManagedValue(url::Origin::Create(a_), "unrelated-policy", false);
  SharedPreferenceRemainsWritable("after-reopen");
}

TEST_F(SitePrefStoreAsyncTest, ManagedLongOriginsKeepSchemePortAndHostSeparateAfterReopen) {
  Initialize();
  const auto origin = NearMaximumManagedOrigin();
  ASSERT_FALSE(origin.opaque()); ASSERT_EQ(253u, origin.host().size());
  const std::vector<url::Origin> origins = {origin,
      url::Origin::Create(GURL("http://" + origin.host())),
      url::Origin::Create(GURL("https://" + origin.host() + ":8443")),
      url::Origin::Create(GURL("https://z" + origin.host().substr(1))),
      BoundaryManagedOrigin(123)};
  for (size_t i = 0; i < origins.size(); ++i) {
    ASSERT_FALSE(origins[i].opaque());
    ManagedValue(origins[i], "policy-" + base::NumberToString(i), true);
  }
  for (size_t i = 0; i < origins.size(); ++i)
    ManagedValue(origins[i], "policy-" + base::NumberToString(i), false);
  SharedPreferenceRemainsWritable("long-origins");
  ColdRead(a_, b_, false);
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &value)); EXPECT_EQ("long-origins", value->GetString());
  for (size_t i = 0; i < origins.size(); ++i)
    ManagedValue(origins[i], "policy-" + base::NumberToString(i), false);
  SharedPreferenceRemainsWritable("long-origins-reopened");
}

TEST_F(SitePrefStoreAsyncTest, ManagedShortOriginReusesExistingLegacyDatabase) {
  Initialize();
  const auto origin = url::Origin::Create(a_);
  {
    auto binding = store_->BindManagedOrigin(origin); ASSERT_TRUE(binding);
    bool seeded = false;
    ASSERT_TRUE(binding->runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
      RecordInfo record;
      ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, origin, false, &record));
      std::unique_ptr<value_store::LeveldbValueStore> native;
      // Deliberately bypass the helper to seed the pre-change on-disk identity.
      ASSERT_EQ(FileStatus::kOk, CreateRecordValueStore(files_,
          files_->Capability(record.id, StorePurpose::kSiteSettings), StorePurpose::kSiteSettings,
          base::FilePath("/managed-" + base::HexEncode(origin.Serialize())), &native));
      auto result = native->Set(value_store::ValueStore::DEFAULTS, "policy", base::Value("legacy"));
      if (!result.status().ok()) binding->error.Run(result.status());
      ASSERT_TRUE(result.status().ok()); seeded = true;
    })));
    tasks_.RunUntilIdle(); ASSERT_TRUE(seeded);
  }
  ManagedValue(origin, "legacy", false);
  ColdRead(a_, b_, false);
  ManagedValue(origin, "legacy", false);
  SharedPreferenceRemainsWritable("legacy-preserved");
}

TEST_F(SitePrefStoreAsyncTest, RecordListInitializesWithoutBlockingOrCreatingSiteRecords) {
  bool replied = false;
  { base::ScopedDisallowBlocking restricted;
    store_->ListRecordsAsync(base::BindLambdaForTesting(
        [&](FileStatus status, std::vector<RecordInfo> records) {
          EXPECT_EQ(FileStatus::kOk, status); EXPECT_TRUE(records.empty()); replied = true;
        }));
    EXPECT_FALSE(replied);
    tasks_.RunUntilIdle();
  }
  EXPECT_TRUE(replied);
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records)); EXPECT_TRUE(records.empty());
}

TEST_F(SitePrefStoreAsyncTest, RecordListFollowsQueuedWritesAndExcludesProfileConfiguration) {
  Initialize();
  store_->SetValue("appearance.theme", base::Value("dark"), 0);
  bool replied = false;
  { base::ScopedDisallowBlocking restricted;
    store_->SetFirstPartyEmbedsAsync(a_, {b_}, base::BindLambdaForTesting([](FileStatus status) {
      EXPECT_EQ(FileStatus::kOk, status);
    }));
    store_->ListRecordsAsync(base::BindLambdaForTesting(
        [&](FileStatus status, std::vector<RecordInfo> records) {
          EXPECT_EQ(FileStatus::kOk, status); ASSERT_EQ(1u, records.size());
          EXPECT_EQ("alpha.test", records[0].domain); replied = true;
        }));
    EXPECT_FALSE(replied); tasks_.RunUntilIdle();
  }
  EXPECT_TRUE(replied);
}

TEST_F(SitePrefStoreAsyncTest, RecordSizeFollowsQueuedWritesAndCreatesNothing) {
  Initialize();
  std::vector<std::string> answers;
  const auto ask = [&](const GURL& site) {
    store_->GetRecordSizeAsync(site, {}, base::BindLambdaForTesting(
        [&](FileStatus status, std::string domain, uint64_t bytes) {
          EXPECT_EQ(status == FileStatus::kOk, bytes > 0);
          answers.push_back(status == FileStatus::kOk ? domain : status == FileStatus::kNotFound ? "none" : "failed");
        }));
  };
  ask(a_);
  store_->SetFirstPartyEmbedsAsync(a_, {b_}, base::DoNothing());
  ask(a_); ask(b_); ask(GURL("about:blank"));
  EXPECT_TRUE(answers.empty());
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<std::string>{"none", "alpha.test", "none", "failed"}), answers);
  EXPECT_EQ(FileStatus::kOk, store_->last_status());
}

TEST_F(SitePrefStoreAsyncTest, QuestionsAboutADamagedSiteAreAnsweredForThatSiteOnly) {
  std::vector<FileStatus> errors;
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
      [&](FileStatus status) { errors.push_back(status); }));
  Initialize();
  for (const auto& site : {a_, b_})
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {c_}));
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  files_->ReportDamage(record.id);
  std::vector<FileStatus> sizes;
  for (const auto& site : {a_, b_})
    store_->GetRecordSizeAsync(site, {}, base::BindLambdaForTesting(
        [&](FileStatus status, std::string, uint64_t) { sizes.push_back(status); }));
  store_->RecordVisitAsync(a_, 1);
  store_->RecordVisitAsync(b_, 1);
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector<FileStatus>{FileStatus::kIntegrity, FileStatus::kOk}), sizes);
  EXPECT_FALSE(store_->BindManagedOrigin(url::Origin::Create(a_)));
  EXPECT_TRUE(store_->BindManagedOrigin(url::Origin::Create(b_)));
  SharedPreferenceRemainsWritable("dark");
  EXPECT_TRUE(errors.empty());
}

TEST_F(SitePrefStoreAsyncTest, ADamagedManagedDatabaseIsTheDamageOfItsSite) {
  std::vector<FileStatus> errors;
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
      [&](FileStatus status) { errors.push_back(status); }));
  Initialize();
  const auto origin = url::Origin::Create(a_);
  ManagedValue(origin, "policy", true);
  auto binding = store_->BindManagedOrigin(origin); ASSERT_TRUE(binding);
  tasks_.RunUntilIdle();
  // It holds something else than a database.
  binding->error.Run(value_store::ValueStore::Status(value_store::ValueStore::CORRUPTION, "nonsense"));
  tasks_.RunUntilIdle();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, origin, false, &record));
  EXPECT_TRUE(record.damaged);
  EXPECT_FALSE(binding->admitted.Run());
  // What still fails because of that is no new fault.
  binding->error.Run(value_store::ValueStore::Status(value_store::ValueStore::OTHER_ERROR, "closed"));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(errors.empty());
  ManagedValue(url::Origin::Create(b_), "other", true);
  auto other = store_->BindManagedOrigin(url::Origin::Create(b_)); ASSERT_TRUE(other);
  tasks_.RunUntilIdle();
  // An I/O error of a healthy site is one of the disk.
  other->error.Run(value_store::ValueStore::Status(value_store::ValueStore::OTHER_ERROR, "disk"));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<FileStatus>{FileStatus::kIo}, errors);
}

TEST_F(SitePrefStoreAsyncTest, RecordSizeIsCancelledWhenADeletionCameAfterTheFirstPart) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  const auto since = store_->admission();
  std::vector<FileStatus> answers;
  const auto ask = [&](base::UnguessableToken part) {
    store_->GetRecordSizeAsync(a_, part, base::BindLambdaForTesting(
        [&](FileStatus status, std::string domain, uint64_t bytes) {
          EXPECT_EQ(status == FileStatus::kOk, domain == "alpha.test" && bytes > 0);
          answers.push_back(status);
        }));
    tasks_.RunUntilIdle();
  };
  ask(since);
  RecordDeletion deleted;
  ASSERT_EQ(FileStatus::kOk, store_->DeleteSite(a_, [] {}, &deleted));
  ask(since);
  // The site is back: its size does not belong to what was counted before.
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  ask(since);
  ask(store_->admission());
  EXPECT_EQ((std::vector{FileStatus::kOk, FileStatus::kCancelled, FileStatus::kCancelled, FileStatus::kOk}), answers);
}

TEST_F(SitePrefStoreAsyncTest, RecordListNeverReturnsTheOldOrReplacementUnlockCatalogue) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  auto old = store_;
  bool cancelled = false;
  old->ListRecordsAsync(base::BindLambdaForTesting(
      [&](FileStatus status, std::vector<RecordInfo> records) {
        EXPECT_EQ(FileStatus::kCancelled, status); EXPECT_TRUE(records.empty()); cancelled = true;
      }));
  // This backend fence is after enumeration. Do not pump UI: the old catalogue
  // has actually been read, but its reply must still refuse a replaced unlock.
  base::WaitableEvent read;
  old->CommitPendingWrite({}, base::BindLambdaForTesting([&] { read.Signal(); }));
  ASSERT_TRUE(read.TimedWait(base::Seconds(5))); EXPECT_FALSE(cancelled);
  ASSERT_EQ(FileStatus::kOk, files_->Lock()); files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
  Initialize(); EXPECT_TRUE(cancelled);
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreAsyncTest, RecordListWaitsForThePerRecordRetirementBarrier) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  SitePrefStore::Completion resume;
  bool replied = false;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) {
        resume = std::move(next);
        store_->ListRecordsAsync(base::BindLambdaForTesting(
            [&](FileStatus status, std::vector<RecordInfo> records) {
              EXPECT_EQ(FileStatus::kOk, status); EXPECT_TRUE(records.empty()); replied = true;
            }));
      }), base::BindLambdaForTesting([](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kOk, status);
      }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume); EXPECT_FALSE(replied);
  std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllHoldsWritesThroughNativeBarriersAndCallbackEnumeration) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  store_->SetValue("appearance.theme", base::Value("dark"), 0);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  RecordInfo original;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &original));
  SitePrefStore::Completion resume;
  int barriers = 0;
  bool deleted = false, enumerated = false, cancelled = false, duplicate = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion next) {
        ++barriers;
        EXPECT_EQ(FileStatus::kDenied, files_->EndSiteDeletion({})); // No caller-owned fence.
        RecordInfo refused;
        EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(b_, url::Origin::Create(b_), true, &refused));
        store_->SetValue("appearance.theme", base::Value("refused"), 0);
        if (barriers == 1) resume = std::move(next);
        else std::move(next).Run(FileStatus::kOk);
      }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kOk, status); deleted = true;
        RecordInfo refused;
        EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(b_, url::Origin::Create(b_), true, &refused));
        store_->ListRecordsAsync(base::BindLambdaForTesting(
            [&](FileStatus result, std::vector<RecordInfo> records) {
              EXPECT_EQ(FileStatus::kOk, result); EXPECT_TRUE(records.empty()); enumerated = true;
            }));
      }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume); EXPECT_FALSE(deleted);
  store_->SetFirstPartyEmbedsAsync(b_, {a_}, base::BindLambdaForTesting([&](FileStatus status) {
    EXPECT_EQ(FileStatus::kCancelled, status); cancelled = true;
  }));
  store_->DeleteAllSitesWithTeardownAsync({}, base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { EXPECT_EQ(FileStatus::kBusy, status); duplicate = true; }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(cancelled); EXPECT_TRUE(duplicate);
  std::move(resume).Run(FileStatus::kOk);
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted); EXPECT_TRUE(enumerated); EXPECT_EQ(3, barriers);  // Two sites, then every site.
  const base::Value* theme = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &theme)); EXPECT_EQ("dark", theme->GetString());
  RecordInfo fresh;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &fresh));
  EXPECT_NE(original.generation, fresh.generation);
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllNativeMutableUpdatesUseOnlyDisposableScratch) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  ASSERT_TRUE(view->BeginConstruction(base::BindOnce([] {}))); view->ConstructionFinished();
  store_->SetValue("appearance.theme", base::Value("accepted"), 0);
  bool completed = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion done) {
        EXPECT_TRUE(view->ReadOnly());
        base::Value* value = nullptr;
        ASSERT_TRUE(view->GetMutableValue("appearance.theme", &value));
        *value = base::Value("refused"); view->ReportValueChanged("appearance.theme", 0);
        // PrefService installs a default before retrying a missing mutable key.
        view->SetValueSilently("retirement.default", base::Value(base::Value::Type::DICT), 0);
        ASSERT_TRUE(view->GetMutableValue("retirement.default", &value));
        value->GetDict().Set("refused", true); view->ReportValueChanged("retirement.default", 0);
        std::move(done).Run(FileStatus::kOk);
      }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kOk, status); completed = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(completed);
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &value)); EXPECT_EQ("accepted", value->GetString());
  EXPECT_FALSE(store_->GetValue("retirement.default", &value));
  view->FinishTeardown();
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllObserverReentryCannotRunBetweenRecordRetirements) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  struct Observer final : PrefStore::Observer {
    void OnInitializationCompleted(bool) override {}
    void OnPrefValueChanged(std::string_view) override {
      ++publications;
      EXPECT_EQ(FileStatus::kBusy, store->Flush());
      store->ListRecordsAsync(base::BindLambdaForTesting(
          [this](FileStatus status, std::vector<RecordInfo> records) {
            EXPECT_TRUE(status == FileStatus::kOk || status == FileStatus::kCancelled);
            EXPECT_TRUE(records.empty()); ++reads;
          }));
    }
    SitePrefStore* store;
    int publications = 0, reads = 0;
  } observer;
  observer.store = store_.get(); store_->AddObserver(&observer);
  bool completed = false;
  store_->DeleteAllSitesWithTeardownAsync({}, base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { EXPECT_EQ(FileStatus::kOk, status); completed = true; }));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(completed); EXPECT_GT(observer.publications, 0);
  EXPECT_EQ(observer.publications, observer.reads);
  store_->RemoveObserver(&observer);
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllOldGenerationCannotRetireAReplacementUnlock) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  SitePrefStore::Completion resume;
  bool cancelled = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion next) { resume = std::move(next); }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kCancelled, status); cancelled = true;
      }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume);
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  std::shared_ptr<RecordFileSystem> fresh;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &fresh));
  RecordInfo replacement;
  ASSERT_EQ(FileStatus::kOk, fresh->ResolveRecord(a_, url::Origin::Create(a_), true, &replacement));
  const std::string marker = "replacement-unlock-survives-delete-all";
  ASSERT_EQ(FileStatus::kOk, fresh->SetRecordMetadata(replacement.id, base::as_byte_span(marker)));
  std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle(); EXPECT_TRUE(cancelled);
  ASSERT_EQ(FileStatus::kOk, fresh->Lock()); fresh.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &fresh));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fresh->ListRecords(&records)); ASSERT_EQ(1u, records.size());
  EXPECT_EQ(replacement.generation, records[0].generation);
  EXPECT_EQ((std::vector<uint8_t>(marker.begin(), marker.end())), records[0].metadata);
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllFailedBarrierNeverAcknowledgesSuccessOrReopensWrites) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  bool replied = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion done) { std::move(done).Run(FileStatus::kIo); }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kIo, status); replied = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  RecordInfo refused;
  EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(b_, url::Origin::Create(b_), true, &refused));
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllRefusedNativeBarrierFailsClosedWithOtherRecordsRemaining) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  bool replied = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion done) { std::move(done).Run(FileStatus::kBusy); }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kIo, status); replied = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  EXPECT_EQ(FileStatus::kIo, store_->last_status()); EXPECT_TRUE(store_->ReadOnly());
  store_->SetValue("appearance.theme", base::Value("must-not-appear-persisted"), 0);
  const base::Value* value = nullptr;
  EXPECT_FALSE(store_->GetValue("appearance.theme", &value));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records)); EXPECT_EQ(1u, records.size());
}

TEST_F(SitePrefStoreAsyncTest, RecordListReturnsCommittedVisitsWithoutRefreshingThem) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  store_->RecordVisitAsync(a_, 123456789);
  bool replied = false;
  store_->ListRecordsAsync(base::BindLambdaForTesting(
      [&](FileStatus status, std::vector<RecordInfo> records) {
        EXPECT_EQ(FileStatus::kOk, status); ASSERT_EQ(1u, records.size());
        EXPECT_EQ("alpha.test", records[0].domain); EXPECT_EQ(123456789, records[0].last_visit_us); replied = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records)); ASSERT_EQ(1u, records.size());
  EXPECT_EQ(123456789, records[0].last_visit_us);
}

TEST_F(SitePrefStoreAsyncTest, DeleteAllManagedNativeWritersAreRefusedWithoutFailingTheProfile) {
  Initialize();
  auto binding = store_->BindManagedOrigin(url::Origin::Create(a_)); ASSERT_TRUE(binding);
  std::unique_ptr<value_store::ValueStore> native;
  ASSERT_TRUE(binding->runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    native = binding->create.Run(); ASSERT_TRUE(native);
    auto result = native->Set(value_store::ValueStore::DEFAULTS, "policy", base::Value("old"));
    ASSERT_TRUE(result.status().ok());
  })));
  tasks_.RunUntilIdle(); ASSERT_TRUE(native);
  // Create a second record so the managed store can be fenced before its own
  // retirement, regardless of opaque catalogue iteration order.
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  base::UnguessableToken fence;
  ASSERT_EQ(FileStatus::kOk, files_->BeginSiteDeletion(&fence));
  bool refused = false;
  ASSERT_TRUE(binding->runner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
    EXPECT_FALSE(binding->admitted.Run());
    auto result = native->Set(value_store::ValueStore::DEFAULTS, "late", base::Value("refused"));
    EXPECT_EQ(value_store::ValueStore::READ_ONLY, result.status().code);
    binding->error.Run(result.status()); refused = true;
    native.reset();
  })));
  tasks_.RunUntilIdle(); EXPECT_TRUE(refused);
  EXPECT_EQ(FileStatus::kOk, store_->last_status()); EXPECT_TRUE(files_->unlocked());
  std::vector<RecordInfo> records; ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records));
  for (const auto& record : records) {
    RecordDeletion deleted;
    ASSERT_EQ(FileStatus::kOk, files_->DeleteRecord(record.id, [] {}, &deleted));
  }
  ASSERT_EQ(FileStatus::kOk, files_->EndSiteDeletion(fence));
}

TEST_F(SitePrefStoreAsyncTest, EmptyDeleteAllCompletesAsynchronouslyAndReleasesItsFence) {
  bool called = false;
  store_->DeleteAllSitesWithTeardownAsync({}, base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { EXPECT_EQ(FileStatus::kOk, status); called = true; }));
  EXPECT_FALSE(called); tasks_.RunUntilIdle(); EXPECT_TRUE(called);
  RecordInfo fresh;
  EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &fresh));
}

// What Alloy holds of sites without a record goes last, once no record is left and before
// any can be made. Also when there was none.
TEST_F(SitePrefStoreAsyncTest, DeleteAllCleansEverySiteAfterTheLastRecord) {
  url::ScopedSchemeRegistryForTests schemes;
  url::AddStandardScheme("app", url::SCHEME_WITH_HOST);
  Initialize();
  const auto create = [&] {
    RecordInfo record;
    return files_->ResolveRecord(a_, url::Origin::Create(a_), true, &record);
  };
  const auto app = url::Origin::Create(GURL("app://ui"));
  for (const int sites : {0, 2}) {
    SCOPED_TRACE(sites);
    if (sites) for (const auto& site : {a_, c_}) ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {b_}));
    std::vector<std::string> order;
    SitePrefStore::Completion resume;
    store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
        [&](const net::AlloyNetworkRecordTarget& target, SitePrefStore::Completion done) {
          const bool every = target.Match([](const std::string&) { return false; }, [] { return true; });
          order.push_back(every ? "every site" : "one site");
          if (every) { EXPECT_TRUE(Domains().empty()); resume = std::move(done); }
          else std::move(done).Run(FileStatus::kOk);
        }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
          EXPECT_EQ(FileStatus::kOk, status); order.push_back("answer");
        }));
    tasks_.RunUntilIdle();
    std::vector<std::string> expected(sites, "one site"); expected.push_back("every site");
    EXPECT_EQ(expected, order); ASSERT_TRUE(resume);
    EXPECT_EQ(FileStatus::kBusy, create());
    EXPECT_FALSE(store_->WorkingStateAdmitted(url::Origin::Create(a_)));
    EXPECT_TRUE(store_->WorkingStateAdmitted(app));
    std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle();
    expected.push_back("answer"); EXPECT_EQ(expected, order);
    EXPECT_TRUE(store_->WorkingStateAdmitted(url::Origin::Create(a_)));
    EXPECT_EQ(FileStatus::kOk, create());
  }
}

// However the last step ends, the call says so and the fence opens.
TEST_F(SitePrefStoreAsyncTest, ATroubledLastStepOfDeleteAllIsReportedAndOpensTheFence) {
  for (const auto trouble : {FileStatus::kIo, FileStatus::kBusy, FileStatus::kCancelled}) {
    SCOPED_TRACE(static_cast<int>(trouble));
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
    Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
    std::vector<FileStatus> answers;
    store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
        [&](const net::AlloyNetworkRecordTarget& target, SitePrefStore::Completion done) {
          std::move(done).Run(target.Match([](const std::string&) { return FileStatus::kOk; },
                                           [&] { return trouble; }));
        }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
    tasks_.RunUntilIdle();
    const bool cancelled = trouble == FileStatus::kCancelled;
    EXPECT_EQ(std::vector{cancelled ? FileStatus::kCancelled : FileStatus::kIo}, answers);
    EXPECT_EQ(cancelled ? FileStatus::kOk : FileStatus::kIo, store_->last_status());
    RecordInfo record;
    EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(c_, url::Origin::Create(c_), true, &record));
  }
}

TEST_F(SitePrefStoreAsyncTest, ALockDuringTheLastStepOfDeleteAllCancelsIt) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  SitePrefStore::Completion resume;
  std::vector<FileStatus> answers;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget& target, SitePrefStore::Completion done) {
        if (target.Match([](const std::string&) { return false; }, [] { return true; })) resume = std::move(done);
        else std::move(done).Run(FileStatus::kOk);
      }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume);
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{FileStatus::kCancelled}, answers);
  store_.reset(); files_.reset(); tasks_.RunUntilIdle();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
  RecordInfo record;
  EXPECT_EQ(FileStatus::kNotFound, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &record));
}

TEST_F(SitePrefStoreAsyncTest, RestrictedOwnerInitializesPublishesAndFlushesOnTheIoSequence) {
  Initialize();
  int replies = 0;
  { base::ScopedDisallowBlocking restricted;
    store_->SetFirstPartyEmbedsAsync(a_, {b_}, base::BindLambdaForTesting([&](FileStatus status) {
      EXPECT_EQ(FileStatus::kOk, status); ++replies;
    }));
    store_->SetValue("appearance.theme", base::Value("dark"), 0);
    store_->CommitPendingWrite(base::BindLambdaForTesting([&] { ++replies; }));
    store_->GetFirstPartyEmbedsAsync(a_, base::BindLambdaForTesting(
        [&](FileStatus status, std::vector<std::string> entries) {
          EXPECT_EQ(FileStatus::kOk, status);
          EXPECT_EQ((std::vector<std::string>{"beta.test"}), entries); ++replies;
        }));
    EXPECT_EQ(0, replies);
    tasks_.RunUntilIdle();
  }
  EXPECT_EQ(3, replies);
  ColdRead(a_, b_, true);
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &value)); EXPECT_EQ("dark", value->GetString());
}

TEST_F(SitePrefStoreAsyncTest, NativePendingReadReportsIncompleteWithoutBlockingTheOwner) {
  { base::ScopedDisallowBlocking restricted;
    store_->ReadPrefsAsync(nullptr);
    EXPECT_TRUE(store_->HasReadErrorDelegate());
    EXPECT_FALSE(store_->IsInitializationComplete());
    EXPECT_EQ(PersistentPrefStore::PREF_READ_ERROR_ASYNCHRONOUS_TASK_INCOMPLETE, store_->ReadPrefs());
    tasks_.RunUntilIdle();
    EXPECT_TRUE(store_->IsInitializationComplete());
    EXPECT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, store_->GetReadError());
  }
}

TEST_F(SitePrefStoreAsyncTest, NativeShutdownDoneDoesNotDependOnPumpingTheOwner) {
  Initialize();
  auto owner = base::SequencedTaskRunner::GetCurrentDefault();
  base::WaitableEvent done;
  std::atomic<bool> on_worker{false};
  bool replied = false;
  { base::ScopedDisallowBlocking restricted;
    store_->SetValue("appearance.theme", base::Value("dark"), 0);
    store_->CommitPendingWrite(base::BindLambdaForTesting([&] { replied = true; }),
        base::BindLambdaForTesting([&] {
          on_worker = !owner->RunsTasksInCurrentSequence(); done.Signal();
        }));
  }
  // Deliberately do not pump UI: this is PersistentPrefStore's shutdown contract.
  ASSERT_TRUE(done.TimedWait(base::Seconds(5)));
  EXPECT_TRUE(on_worker); EXPECT_FALSE(replied);
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  ColdRead(a_, b_, false);
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &value)); EXPECT_EQ("dark", value->GetString());
}

TEST_F(SitePrefStoreAsyncTest, CompletionAfterActualPublicationAndLockIsCancelled) {
  Initialize();
  // Allocate and acknowledge the owner record before arming the root fence.
  // Otherwise ResolveRecord's earlier catalogue publication can trigger lock
  // before the settings transaction being tested has committed.
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  auto owner = base::SequencedTaskRunner::GetCurrentDefault();
  bool locked = false, replied = false;
  files_->SetFaultForTesting([&, owner](PublishFence fence, const base::FilePath&) {
    if (fence == PublishFence::kRootDirectorySynced) {
      owner->PostTask(FROM_HERE, base::BindLambdaForTesting([&] {
        EXPECT_EQ(FileStatus::kOk, files_->Lock()); locked = true;
      }));
    }
    return FileStatus::kOk;
  });
  store_->SetFirstPartyEmbedsAsync(a_, {c_}, base::BindLambdaForTesting([&](FileStatus status) {
    EXPECT_TRUE(locked); EXPECT_EQ(FileStatus::kCancelled, status); replied = true;
  }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  files_->SetFaultForTesting({});
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
  ColdRead(a_, c_, true);
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreAsyncTest, DeleteRetiresTheOldQueuedAdmissionBeforeFreshOperations) {
  Initialize();
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  bool teardown = false, deleted = false, stale = false, fresh = false;
  { base::ScopedDisallowBlocking restricted;
    store_->DeleteSiteAsync(a_, base::BindLambdaForTesting([&] {
      teardown = true;
      EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
      store_->SetFirstPartyEmbedsAsync(c_, {b_}, base::BindLambdaForTesting([&](FileStatus status) {
        EXPECT_EQ(FileStatus::kOk, status); fresh = true;
      }));
    }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
      EXPECT_TRUE(teardown); EXPECT_EQ(FileStatus::kOk, status); deleted = true;
    }));
    store_->SetFirstPartyEmbedsAsync(a_, {c_}, base::BindLambdaForTesting([&](FileStatus status) {
      EXPECT_EQ(FileStatus::kCancelled, status); stale = true;
    }));
    tasks_.RunUntilIdle();
  }
  EXPECT_TRUE(deleted); EXPECT_TRUE(stale); EXPECT_TRUE(fresh);
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, c_));
  ColdRead(c_, b_, true);
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, c_));
}

TEST_F(SitePrefStoreAsyncTest, WhatWaitsForOtherSitesOutlivesADeletion) {
  Initialize();
  const GURL d("https://delta.test/");
  for (const auto& site : {a_, b_, c_}) ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {d}));
  std::vector<std::pair<std::string, FileStatus>> answers;
  const auto answer = [&](std::string name) {
    return base::BindLambdaForTesting([&answers, name](FileStatus status) { answers.emplace_back(name, status); });
  };
  const auto remove = [&](const GURL& site) {
    store_->DeleteSiteAsync(site, base::DoNothing(), base::BindOnce(
        [](SitePrefStore::Completion done, FileStatus status, RecordDeletion) {
          std::move(done).Run(status);
        }, SitePrefStore::Completion(answer(std::string(site.host())))));
  };
  std::vector<std::string> embeds, listed, sized;
  remove(a_); remove(b_);
  store_->SetFirstPartyEmbedsAsync(c_, {GURL("https://other.test/")}, answer("set"));
  store_->GetFirstPartyEmbedsAsync(c_, base::BindLambdaForTesting(
      [&](FileStatus status, std::vector<std::string> domains) { answers.emplace_back("get", status); embeds = domains; }));
  store_->RecordVisitAsync(d, 1234567);
  store_->ListRecordsAsync(base::BindLambdaForTesting([&](FileStatus status, std::vector<RecordInfo> records) {
    answers.emplace_back("list", status);
    for (const auto& record : records) listed.push_back(record.domain);
  }));
  store_->GetRecordSizeAsync(c_, store_->admission(), base::BindLambdaForTesting(
      [&](FileStatus status, std::string domain, uint64_t) { answers.emplace_back("size", status); sized = {domain}; }));
  EXPECT_TRUE(answers.empty());
  tasks_.RunUntilIdle();
  const auto ok = FileStatus::kOk;
  EXPECT_EQ((std::vector<std::pair<std::string, FileStatus>>{{"alpha.test", ok}, {"beta.test", ok}, {"set", ok},
      {"get", ok}, {"list", ok}, {"size", ok}}), answers);
  std::ranges::sort(listed);
  EXPECT_EQ((std::vector<std::string>{"delta.test", "gamma.test"}), listed);
  EXPECT_EQ((std::vector<std::string>{"other.test"}), embeds);
  EXPECT_EQ((std::vector<std::string>{"gamma.test"}), sized);
}

TEST_F(SitePrefStoreAsyncTest, ADeletionOfAllSitesOutlivesTheDeletionBeforeIt) {
  Initialize();
  for (const auto& site : {a_, b_, c_}) ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {}));
  for (const auto& site : {a_, b_, c_}) store_->RecordVisitAsync(site, 1234567);
  tasks_.RunUntilIdle(); ASSERT_EQ(3u, Domains().size());
  std::vector<FileStatus> answers;
  store_->DeleteSiteAsync(a_, base::DoNothing(), base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion done) { std::move(done).Run(FileStatus::kOk); }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector{FileStatus::kOk, FileStatus::kOk}), answers);
  EXPECT_TRUE(Domains().empty());
}

TEST_F(SitePrefStoreAsyncTest, WhatWaitsForADeletedSiteDoesNotReachItsNextRecord) {
  Initialize();
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  RecordInfo next;
  std::vector<FileStatus> answers;
  const auto answer = [&](FileStatus status) { answers.push_back(status); };
  store_->DeleteSiteAsync(a_, base::DoNothing(), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
    answers.push_back(status);
    // The site is visited again before anything that waits has its turn.
    EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &next));
  }));
  store_->DeleteSiteAsync(a_, base::BindLambdaForTesting([&] { ADD_FAILURE() << "took the next record"; }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
  store_->SetFirstPartyEmbedsAsync(a_, {c_}, base::BindLambdaForTesting(answer));
  store_->SetFirstPartyEmbedsAsync(c_, {b_, a_}, base::BindLambdaForTesting(answer));
  store_->PublishPreferredAppsAsync(store_->preferred_version(), {}, base::BindLambdaForTesting(
      [&](FileStatus status, SitePrefStore::PreferredVersion) { answers.push_back(status); }));
  tasks_.RunUntilIdle();
  const auto no = FileStatus::kCancelled;
  // App choices are refused as outdated, for a reason of their own.
  EXPECT_EQ((std::vector{FileStatus::kOk, no, no, no, FileStatus::kBusy}), answers);
  RecordInfo left;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &left));
  EXPECT_EQ(next.generation, left.generation);
  EXPECT_FALSE(store_->IsConsideredFirstParty(c_, a_)); EXPECT_TRUE(store_->IsConsideredFirstParty(c_, b_));
}

TEST_F(SitePrefStoreAsyncTest, AWaitingDeletionDoesNotReachAProfileThatWasOpenedAgain) {
  Initialize();
  for (const auto& site : {a_, b_}) ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(site, {c_}));
  SitePrefStore::Completion resume;
  std::vector<FileStatus> answers;
  const auto answer = [&](FileStatus status, RecordDeletion) { answers.push_back(status); };
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) { resume = std::move(next); }), base::BindLambdaForTesting(answer));
  store_->DeleteSiteAsync(b_, base::BindLambdaForTesting([&] { ADD_FAILURE() << "ran after the lock"; }),
      base::BindLambdaForTesting(answer));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume); ASSERT_TRUE(answers.empty());
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  std::shared_ptr<RecordFileSystem> fresh;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &fresh));
  std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector{FileStatus::kCancelled, FileStatus::kCancelled}), answers);
  RecordInfo record;
  EXPECT_EQ(FileStatus::kOk, fresh->ResolveRecord(b_, url::Origin::Create(b_), false, &record));
}

TEST_F(SitePrefStoreAsyncTest, PendingInitializationAndEveryQueuedWriteRefuseALockedGeneration) {
  int cancelled = 0;
  store_->InitializeAsync(base::BindLambdaForTesting([&](FileStatus status) {
    EXPECT_EQ(FileStatus::kCancelled, status); ++cancelled;
  }));
  store_->SetFirstPartyEmbedsAsync(a_, {b_}, base::BindLambdaForTesting([&](FileStatus status) {
    EXPECT_EQ(FileStatus::kCancelled, status); ++cancelled;
  }));
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  { base::ScopedDisallowBlocking restricted; tasks_.RunUntilIdle(); }
  EXPECT_EQ(2, cancelled);
  ColdRead(a_, b_, false);
}

TEST_F(SitePrefStoreAsyncTest, OldReplyAfterFreshUnlockCannotAcquireTheReplacementProjection) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  auto old = store_;
  bool cancelled = false;
  old->GetFirstPartyEmbedsAsync(a_, base::BindLambdaForTesting(
      [&](FileStatus status, std::vector<std::string> entries) {
        EXPECT_EQ(FileStatus::kCancelled, status); EXPECT_TRUE(entries.empty()); cancelled = true;
      }));
  ASSERT_EQ(FileStatus::kOk, files_->Lock()); files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
  Initialize();
  EXPECT_TRUE(cancelled);
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_FALSE(old->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreAsyncTest, ShutdownCheckpointDuringRetirementPrunesOldReferencesAndKeepsOtherEdits) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  bool deleted = false;
  base::WaitableEvent done;
  { base::ScopedDisallowBlocking restricted;
    base::DictValue pending;
    base::ListValue first; first.Append("beta.test");
    base::ListValue other; other.Append("beta.test");
    pending.Set("alpha.test", std::move(first)); pending.Set("gamma.test", std::move(other));
    store_->SetValue(SitePrefStore::kEmbedList, base::Value(std::move(pending)), 0);
    store_->DeleteSiteAsync(a_, base::BindLambdaForTesting([&] {
      EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
      EXPECT_TRUE(store_->IsConsideredFirstParty(c_, b_));
    }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
      EXPECT_EQ(FileStatus::kOk, status); deleted = true;
    }));
    store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { done.Signal(); }));
  }
  ASSERT_TRUE(done.TimedWait(base::Seconds(5)));  // No owner pumping before this fence.
  RecordInfo record;
  EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted);
  ColdRead(c_, b_, true);
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreAsyncTest, DelayedDeleteFinishCannotUnlinkAFreshlyUnlockedRecordGeneration) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  base::WaitableEvent retired;
  bool cancelled = false, teardown = false;
  store_->DeleteSiteAsync(a_, base::BindLambdaForTesting([&] { teardown = true; }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kCancelled, status); cancelled = true;
      }));
  store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { retired.Signal(); }));
  ASSERT_TRUE(retired.TimedWait(base::Seconds(5)));  // Retirement is durable; UI is still stopped.
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  std::shared_ptr<RecordFileSystem> fresh;
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &fresh));
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, fresh->ResolveRecord(a_, url::Origin::Create(a_), true, &record));
  constexpr std::string_view marker = "fresh-generation-metadata";
  ASSERT_EQ(FileStatus::kOk, fresh->SetRecordMetadata(record.id, base::as_byte_span(marker)));
  tasks_.RunUntilIdle(); EXPECT_TRUE(teardown); EXPECT_TRUE(cancelled);
  // Cold-open the new coordinator: an in-memory catalogue alone cannot prove
  // that the old finish did not unlink its replacement's physical directory.
  ASSERT_EQ(FileStatus::kOk, fresh->Lock()); fresh.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &fresh));
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, fresh->ListRecords(&records)); ASSERT_EQ(1u, records.size());
  EXPECT_EQ(record.generation, records[0].generation);
  EXPECT_EQ((std::vector<uint8_t>(marker.begin(), marker.end())), records[0].metadata);
}

TEST_F(SitePrefStoreAsyncTest, AsyncNativeBarrierWaitsAfterDurableKeyRetirement) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  RecordInfo original;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &original));
  const auto old = files_->Capability(original.id, StorePurpose::kSiteSettings);
  ASSERT_TRUE(old.active());
  SitePrefStore::Completion resume;
  bool deleted = false, fresh = false;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) {
        EXPECT_FALSE(old.active());
        EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
        resume = std::move(next);
        store_->SetFirstPartyEmbedsAsync(c_, {b_}, base::BindLambdaForTesting([&](FileStatus status) {
          EXPECT_EQ(FileStatus::kOk, status); fresh = true;
        }));
      }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kOk, status); deleted = true;
      }));
  tasks_.RunUntilIdle();
  ASSERT_TRUE(resume); EXPECT_FALSE(deleted); EXPECT_FALSE(fresh);
  RecordInfo refused;
  EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &refused));
  std::move(resume).Run(FileStatus::kOk);
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted); EXPECT_TRUE(fresh);
  ColdRead(c_, b_, true); EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
}

// Native owners can hold something of a site that never showed a page, so its deletion
// goes the same way as with a record, and it gets no record meanwhile.
TEST_F(SitePrefStoreAsyncTest, ASiteWithoutARecordIsDeletedTheSameWay) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {a_, b_}));
  const auto record_of = [&](const GURL& site, bool create) {
    RecordInfo record;
    return files_->ResolveRecord(site, url::Origin::Create(site), create, &record);
  };
  ASSERT_EQ(FileStatus::kNotFound, record_of(a_, false));
  SitePrefStore::Completion resume;
  std::vector<FileStatus> answers;
  const auto answer = base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { answers.push_back(status); });
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) { resume = std::move(next); }), answer);
  tasks_.RunUntilIdle();
  ASSERT_TRUE(resume); EXPECT_TRUE(answers.empty());
  EXPECT_EQ(FileStatus::kBusy, record_of(a_, true)); EXPECT_EQ(FileStatus::kOk, record_of(c_, false));
  EXPECT_FALSE(store_->RecordWorkingStateAdmitted("alpha.test"));
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("gamma.test"));
  EXPECT_FALSE(store_->IsConsideredFirstParty(c_, a_)); EXPECT_TRUE(store_->IsConsideredFirstParty(c_, b_));
  std::move(resume).Run(FileStatus::kOk); tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{FileStatus::kOk}, answers);
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("alpha.test"));
  ColdRead(c_, b_, true); EXPECT_FALSE(store_->IsConsideredFirstParty(c_, a_));
  EXPECT_EQ(FileStatus::kNotFound, record_of(a_, false)); EXPECT_EQ(FileStatus::kOk, record_of(a_, true));
  // With a record it is not this kind of deletion.
  base::UnguessableToken ticket;
  EXPECT_EQ(FileStatus::kExists, files_->RetireSiteWithoutRecord(a_, url::Origin::Create(a_), {}, &ticket));
  EXPECT_TRUE(ticket.is_empty()); EXPECT_EQ(FileStatus::kOk, record_of(a_, false));
}

TEST_F(SitePrefStoreAsyncTest, AFailedDeletionOfASiteWithoutARecordIsReported) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
  std::vector<FileStatus> answers;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindOnce([](SitePrefStore::Completion done) {
    std::move(done).Run(FileStatus::kIo);
  }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answers.push_back(status); }));
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector{FileStatus::kIo}, answers); EXPECT_EQ(FileStatus::kIo, store_->last_status());
}

// Whoever refused a deleted site admits it when its next record can be opened, and the
// deletion is answered after that.
TEST_F(SitePrefStoreAsyncTest, ADeletedSiteIsAdmittedBetweenTheEndOfItsRecordAndTheAnswer) {
  for (const bool all : {false, true}) {
    SCOPED_TRACE(all);
    if (!store_->IsInitializationComplete()) Initialize();
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
    std::vector<std::string> order;
    base::OnceClosure admitted;
    store_->SetAdmitDeletedSites(base::BindLambdaForTesting(
        [&](std::vector<std::string> domains, base::OnceClosure done) {
          std::ranges::sort(domains);
          for (const auto& domain : domains) order.push_back("admit " + domain);
          RecordInfo fresh;
          EXPECT_EQ(FileStatus::kNotFound, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &fresh));
          if (!all) EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), true, &fresh));
          admitted = std::move(done);
        }));
    const auto answer = base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
      EXPECT_EQ(FileStatus::kOk, status); order.push_back("answer");
    });
    if (all) store_->DeleteAllSitesWithTeardownAsync({}, answer);
    else store_->DeleteSiteWithTeardownAsync(a_, {}, answer);
    tasks_.RunUntilIdle();
    std::vector<std::string> expected{"admit alpha.test"};
    if (all) expected.push_back("admit gamma.test");
    EXPECT_EQ(expected, order);
    ASSERT_TRUE(admitted);
    std::move(admitted).Run(); tasks_.RunUntilIdle();
    expected.push_back("answer");
    EXPECT_EQ(expected, order);
  }
}

TEST_F(SitePrefStoreAsyncTest, ASiteWhoseDeletionDoesNotEndIsNotAdmitted) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  store_->SetAdmitDeletedSites(base::BindLambdaForTesting(
      [&](std::vector<std::string>, base::OnceClosure done) { ADD_FAILURE(); std::move(done).Run(); }));
  std::optional<FileStatus> answer;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) { std::move(next).Run(FileStatus::kCancelled); }),
      base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) { answer = status; }));
  tasks_.RunUntilIdle(); EXPECT_EQ(FileStatus::kCancelled, answer);
}

// The key of a deleted site ends on the file sequence, and this one hears of it later.
TEST_F(SitePrefStoreAsyncTest, AnEndedKeyRefusesOnlyItsOwnSite) {
  OpenOnOwnSequence();
  store_->SetValue("appearance.theme", base::Value("dark"), 0);
  bool torn_down = false;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) { torn_down = true; std::move(next).Run(FileStatus::kOk); }),
      base::DoNothing());
  FilesOnly();
  ASSERT_FALSE(KeyActive(a_)); ASSERT_FALSE(torn_down);

  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("beta.test"));
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("new.test"));
  auto view = store_->CreateNativeView();
  ASSERT_TRUE(view); EXPECT_TRUE(view->BeginConstruction(base::DoNothing()));
  view->ConstructionFinished(); view->FinishTeardown(); view = nullptr;
  EXPECT_TRUE(store_->IsConsideredFirstParty(b_, c_));
  std::vector<std::string> listed;
  EXPECT_EQ(FileStatus::kOk, store_->GetFirstPartyEmbeds(c_, &listed));
  EXPECT_EQ(std::vector<std::string>{"listed.test"}, listed);
  const base::Value* theme = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &theme)); EXPECT_EQ("dark", theme->GetString());
  EXPECT_FALSE(store_->ReadOnly()); EXPECT_EQ(FileStatus::kOk, store_->last_status());
  EXPECT_TRUE(store_->BindManagedOrigin(url::Origin::Create(b_)));

  EXPECT_FALSE(store_->RecordWorkingStateAdmitted("alpha.test"));
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, GURL("https://listed.test/")));
  EXPECT_FALSE(store_->IsConsideredFirstParty(b_, a_));
  EXPECT_EQ(FileStatus::kDenied, store_->GetFirstPartyEmbeds(a_, &listed));
  EXPECT_FALSE(store_->BindManagedOrigin(url::Origin::Create(a_)));

  tasks_.RunUntilIdle(); EXPECT_TRUE(torn_down);
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("beta.test"));
  EXPECT_FALSE(store_->IsConsideredFirstParty(b_, a_));
  // A closed profile refuses every site.
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  EXPECT_FALSE(store_->RecordWorkingStateAdmitted("beta.test"));
  EXPECT_FALSE(store_->IsConsideredFirstParty(b_, c_)); EXPECT_TRUE(store_->ReadOnly());
}

// The same moment, for settings that a page of another site changes. Most of them hold
// several sites in one value.
TEST_F(SitePrefStoreAsyncTest, AWriteBesideAnEndedKeyIsSavedWithoutTheDeletedSite) {
  for (const bool native : {false, true}) {
    SCOPED_TRACE(native ? "native view" : "store");
    if (native) {
      store_.reset(); tasks_.RunUntilIdle();
    }
    OpenOnOwnSequence();
    auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
    ASSERT_TRUE(view->BeginConstruction(base::BindOnce([] {}))); view->ConstructionFinished();
    PersistentPrefStore* writer = native ? static_cast<PersistentPrefStore*>(view.get()) : store_.get();
    const std::string theme = native ? "light" : "dark";
    bool deleted = false;
    store_->DeleteSiteAsync(a_, base::DoNothing(), base::BindLambdaForTesting(
        [&](FileStatus status, RecordDeletion) { EXPECT_EQ(FileStatus::kOk, status); deleted = true; }));
    FilesOnly();
    ASSERT_FALSE(KeyActive(a_)); ASSERT_FALSE(deleted);

    base::DictValue lists;
    lists.Set("alpha.test", base::ListValue().Append("beta.test"));
    lists.Set("beta.test", base::ListValue().Append("alpha.test").Append("new.test"));
    lists.Set("gamma.test", base::ListValue().Append("beta.test"));
    writer->SetValue(SitePrefStore::kEmbedList, base::Value(std::move(lists)), 0);
    writer->SetValue("appearance.theme", base::Value(theme), 0);
    // Saved before this sequence hears of the ended key, as if the app ended here.
    FilesOnly();
    EXPECT_FALSE(KeyActive(a_));

    tasks_.RunUntilIdle(); EXPECT_TRUE(deleted);
    EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
    EXPECT_FALSE(store_->IsConsideredFirstParty(b_, a_));
    EXPECT_TRUE(store_->IsConsideredFirstParty(b_, GURL("https://new.test/")));
    view->FinishTeardown(); view = nullptr;
    ColdRead(c_, b_, true);
    EXPECT_TRUE(store_->IsConsideredFirstParty(b_, GURL("https://new.test/")));
    EXPECT_FALSE(store_->IsConsideredFirstParty(b_, a_));
    EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
    const base::Value* saved = nullptr;
    ASSERT_TRUE(store_->GetValue("appearance.theme", &saved)); EXPECT_EQ(theme, saved->GetString());
    const auto domains = Domains();
    EXPECT_EQ(0, std::ranges::count(domains, "alpha.test"));
    EXPECT_EQ(1, std::ranges::count(domains, "gamma.test"));
  }
}

TEST_F(SitePrefStoreAsyncTest, ASaveBesideAnEndedKeySurvivesTheEndOfTheApp) {
  OpenOnOwnSequence();
  store_->DeleteSiteAsync(a_, base::DoNothing(), base::DoNothing());
  FilesOnly();
  ASSERT_FALSE(KeyActive(a_));
  base::DictValue lists;
  lists.Set("alpha.test", base::ListValue().Append("beta.test"));
  lists.Set("gamma.test", base::ListValue().Append("beta.test"));
  store_->SetValue(SitePrefStore::kEmbedList, base::Value(std::move(lists)), 0);
  FilesOnly();
  // Nobody on this sequence hears anything any more.
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  files_.reset(); store_.reset(); tasks_.RunUntilIdle();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
  Initialize();
  EXPECT_TRUE(store_->IsConsideredFirstParty(c_, b_));
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_EQ(0, std::ranges::count(Domains(), "alpha.test"));
}

TEST_F(SitePrefStoreAsyncTest, AWriteWhileEverySiteIsDeletedIsRefusedAlsoBesideAnEndedKey) {
  OpenOnOwnSequence();
  store_->SetValue("appearance.theme", base::Value("accepted"), 0);
  bool deleted = false;
  store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
      [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion next) {
        store_->SetValue("appearance.theme", base::Value("refused"), 0);
        std::move(next).Run(FileStatus::kOk);
      }), base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) { EXPECT_EQ(FileStatus::kOk, status); deleted = true; }));
  FilesOnly();
  EXPECT_LT(KeyActive(a_) + KeyActive(b_) + KeyActive(c_), 3);
  store_->SetValue("appearance.theme", base::Value("refused"), 0);
  store_->SetValue(SitePrefStore::kEmbedList, base::Value(base::DictValue().Set(
      "new.test", base::ListValue().Append("beta.test"))), 0);
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted);
  EXPECT_TRUE(Domains().empty());
  const base::Value* theme = nullptr;
  ASSERT_TRUE(store_->GetValue("appearance.theme", &theme)); EXPECT_EQ("accepted", theme->GetString());
  EXPECT_FALSE(store_->IsConsideredFirstParty(GURL("https://new.test/"), b_));
}

TEST_F(SitePrefStoreAsyncTest, FailedNativeBarrierNeverAcknowledgesSuccessfulDeletion) {
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  RecordInfo original;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &original));
  const auto old = files_->Capability(original.id, StorePurpose::kSiteSettings);
  bool completed = false;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion done) {
        EXPECT_FALSE(old.active()); std::move(done).Run(FileStatus::kIo);
      }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kIo, status); completed = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(completed); EXPECT_FALSE(old.active());
  ColdRead(a_, b_, false);
}

// A lock flushes the settings behind whatever is queued. What it answers depends on
// that flush alone, never on the deletion that it overtook.
TEST_F(SitePrefStoreAsyncTest, AFlushBehindADeletionSavesWhatIsCurrent) {
  for (const auto native : {FileStatus::kOk, FileStatus::kCancelled}) {
    SCOPED_TRACE(static_cast<int>(native));
    std::vector<FileStatus> errors;
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
        [&](FileStatus status) { errors.push_back(status); }));
    Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
    SitePrefStore::Completion resume;
    std::vector<std::string> order;
    store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
        [&](SitePrefStore::Completion next) { resume = std::move(next); }),
        base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
          EXPECT_EQ(native, status); order.push_back("deletion");
        }));
    store_->FlushAsync(base::BindLambdaForTesting([&](FileStatus status) {
      EXPECT_EQ(FileStatus::kOk, status); order.push_back("flush");
    }));
    tasks_.RunUntilIdle(); ASSERT_TRUE(resume); EXPECT_TRUE(order.empty());
    std::move(resume).Run(native); tasks_.RunUntilIdle();
    EXPECT_EQ((std::vector<std::string>{"deletion", "flush"}), order);
    EXPECT_TRUE(errors.empty()); EXPECT_EQ(FileStatus::kOk, store_->last_status());
  }
}

TEST_F(SitePrefStoreAsyncTest, AFlushBehindADeleteAllAnswersForItselfWithSitesLeftOrNot) {
  for (const auto native : {FileStatus::kOk, FileStatus::kCancelled}) {
    for (const bool flush_first : {true, false}) {
      SCOPED_TRACE(testing::Message() << static_cast<int>(native) << flush_first);
      std::vector<FileStatus> errors;
      store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
          [&](FileStatus status) { errors.push_back(status); }));
      Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
      ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(c_, {b_}));
      SitePrefStore::Completion resume;
      int deletions = 0, flushes = 0;
      const auto flush = [&] {
        store_->FlushAsync(base::BindLambdaForTesting([&](FileStatus status) {
          EXPECT_EQ(FileStatus::kOk, status); ++flushes;
        }));
      };
      store_->DeleteAllSitesWithTeardownAsync(base::BindLambdaForTesting(
          [&](const net::AlloyNetworkRecordTarget&, SitePrefStore::Completion next) {
            if (native == FileStatus::kOk) std::move(next).Run(native);
            else resume = std::move(next);
          }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
            EXPECT_EQ(native, status); ++deletions;
          }));
      if (flush_first) flush();
      tasks_.RunUntilIdle();
      if (resume) std::move(resume).Run(native);
      tasks_.RunUntilIdle();
      if (!flush_first) { flush(); tasks_.RunUntilIdle(); }
      EXPECT_EQ(1, deletions); EXPECT_EQ(1, flushes);
      EXPECT_TRUE(errors.empty()); EXPECT_EQ(FileStatus::kOk, store_->last_status());
      // With a site left the fence stays, and a change is refused instead of being lost.
      const bool open = native == FileStatus::kOk;
      store_->SetValue("appearance.theme", base::Value("late"), 0);
      const base::Value* value = nullptr;
      EXPECT_EQ(open, store_->GetValue("appearance.theme", &value));
      RecordInfo record;
      EXPECT_EQ(open ? FileStatus::kOk : FileStatus::kBusy,
                files_->ResolveRecord(b_, url::Origin::Create(b_), true, &record));
      // As the lock does. The next unlock has a new store and no fence.
      store_.reset(); tasks_.RunUntilIdle();
      ASSERT_EQ(FileStatus::kOk, files_->Lock()); files_.reset();
      ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, AsyncKey(), &files_));
      EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(b_, url::Origin::Create(b_), true, &record));
      ASSERT_EQ(FileStatus::kOk, files_->Lock()); files_.reset();
      path_ = path_.AddExtensionASCII("next");
      ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path_, AsyncKey(), {}, &files_));
    }
  }
}

TEST_F(SitePrefStoreAsyncTest, AFlushBehindAnOvertakenDeletionStillReportsAFault) {
  std::vector<FileStatus> errors;
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
      [&](FileStatus status) { errors.push_back(status); }));
  Initialize(); ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {b_}));
  SitePrefStore::Completion resume;
  store_->DeleteSiteWithTeardownAsync(a_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion next) { resume = std::move(next); }),
      base::BindLambdaForTesting([](FileStatus, RecordDeletion) {}));
  std::optional<FileStatus> flushed;
  store_->FlushAsync(base::BindLambdaForTesting([&](FileStatus status) { flushed = status; }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(resume);
  files_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  store_->SetValue("appearance.theme", base::Value("dark"), 0);
  std::move(resume).Run(FileStatus::kCancelled); tasks_.RunUntilIdle();
  ASSERT_TRUE(flushed);
  EXPECT_NE(FileStatus::kOk, *flushed); EXPECT_FALSE(IsAdmissionRefusal(*flushed));
  EXPECT_EQ(1u, errors.size());
}

TEST_F(SitePrefStoreAsyncTest, ARequestOnDamagedFilesReportsTheDamageAndEndsNoPage) {
  std::vector<FileStatus> errors;
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
      [&](FileStatus status) { errors.push_back(status); }));
  Initialize();
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  bool teardown = false;
  ASSERT_TRUE(view->BeginConstruction(base::BindLambdaForTesting([&] { teardown = true; })));
  view->ConstructionFinished();
  // Found by someone who tells nobody, like the background cleanup.
  files_->SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  RecordInfo record;
  const auto damage = files_->ResolveRecord(b_, url::Origin::Create(b_), true, &record);
  ASSERT_FALSE(IsAdmissionRefusal(damage)); ASSERT_FALSE(files_->unlocked());
  tasks_.RunUntilIdle(); EXPECT_TRUE(errors.empty());
  EXPECT_TRUE(view->CanStartServiceConstruction());
  store_->RecordVisitAsync(a_, 1);
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<FileStatus>{damage}, errors);
  EXPECT_FALSE(teardown); EXPECT_TRUE(view->CanStartServiceConstruction());
  EXPECT_FALSE(store_->CreateNativeView());
  view->FinishTeardown(); view.reset(); store_.reset(); tasks_.RunUntilIdle();
}

TEST_F(SitePrefStoreAsyncTest, ARequestAfterALockEndsTheNativeViewsWithoutAnError) {
  std::vector<FileStatus> errors;
  store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindLambdaForTesting(
      [&](FileStatus status) { errors.push_back(status); }));
  Initialize();
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  bool teardown = false;
  ASSERT_TRUE(view->BeginConstruction(base::BindLambdaForTesting([&] { teardown = true; })));
  view->ConstructionFinished();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  store_->RecordVisitAsync(a_, 1);
  tasks_.RunUntilIdle();
  EXPECT_TRUE(errors.empty()); EXPECT_TRUE(teardown); EXPECT_FALSE(view->CanStartServiceConstruction());
  view->FinishTeardown(); view.reset(); store_.reset(); tasks_.RunUntilIdle();
}
}  // namespace
}  // namespace alloy::site_records
