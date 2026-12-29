// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/site_pref_store.h"
#include "brave/alloy/site_records/site_pref_store_io.h"

#include <atomic>
#include <map>
#include <set>

#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/json/json_writer.h"
#include "base/process/launch.h"
#include "base/test/multiprocess_test.h"
#include "base/test/task_environment.h"
#include "base/test/bind.h"
#include "base/test/test_future.h"
#include "components/content_settings/core/browser/host_content_settings_map.h"
#include "components/content_settings/core/common/content_settings.h"
#include "components/content_settings/core/common/content_settings_types.h"
#include "components/pref_registry/pref_registry_syncable.h"
#include "components/prefs/pref_service.h"
#include "components/prefs/pref_service_factory.h"
#include "components/prefs/scoped_user_pref_update.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "testing/multiprocess_func_list.h"
#include "url/gurl.h"

namespace alloy::site_records {
namespace {
constexpr char kZoom[] = "partition.per_host_zoom_levels";
constexpr char kPermission[] = "profile.content_settings.exceptions.notifications";
SecretKey SettingsKey() {
  ObjectId bytes;
  bytes.fill(0x72);
  return SecretKey(bytes);
}

class SitePrefStoreTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    path_ = temp_.GetPath().AppendASCII("profile");
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Create(path_, SettingsKey(), {}, &files_));
    Open();
  }
  void TearDown() override { CloseNative(); }
  void CloseNative() {
    if (map_) { map_->ShutdownOnUIThread(); map_.reset(); }
    prefs_.reset();
    store_.reset();
    tasks_.RunUntilIdle();  // Quiesce the asynchronous native writer before raw fixture access.
  }
  void Open() {
    store_ = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating(
        [](std::vector<FileStatus>* errors, FileStatus status) { errors->push_back(status); }, &errors_));
    ASSERT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, store_->ReadPrefs());
    auto registry = base::MakeRefCounted<user_prefs::PrefRegistrySyncable>();
    HostContentSettingsMap::RegisterProfilePrefs(registry.get());
    registry->RegisterDictionaryPref(kZoom);
    registry->RegisterDictionaryPref(SitePrefStore::kEmbedList);
    registry->RegisterStringPref("appearance.theme", "system");
    PrefServiceFactory factory;
    factory.set_user_prefs(store_);
    prefs_ = factory.Create(registry);
    map_ = base::MakeRefCounted<HostContentSettingsMap>(prefs_.get(), false, false, false, false);
  }
  void Reopen() {
    CloseNative();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, SettingsKey(), &files_));
    Open();
  }
  void Permission(const GURL& site, ContentSetting value) {
    map_->SetContentSettingDefaultScope(site, site, ContentSettingsType::NOTIFICATIONS, value);
  }
  ContentSetting Permission(const GURL& site) {
    return map_->GetContentSetting(site, site, ContentSettingsType::NOTIFICATIONS);
  }
  void Zoom(const std::string& host, double level) {
    ScopedDictPrefUpdate update(prefs_.get(), kZoom);
    auto* partition = update->FindDict("x");
    if (!partition) partition = &update->Set("x", base::DictValue())->GetDict();
    base::DictValue zoom;
    zoom.Set("zoom_level", level);
    partition->Set(host, std::move(zoom));
  }
  base::DictValue Shard(const GURL& site) {
    RecordInfo record;
    if (files_->ResolveRecord(site, url::Origin::Create(site), false, &record) != FileStatus::kOk) return {};
    auto shard = base::MakeRefCounted<RecordPrefStore>(files_,
        files_->Capability(record.id, StorePurpose::kSiteSettings), StorePurpose::kSiteSettings,
        "preferences", base::BindRepeating([](FileStatus) {}));
    EXPECT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, shard->ReadPrefs());
    const base::Value* value = nullptr;
    if (!shard->GetValue("values", &value)) return {};
    return value->GetDict().Clone();
  }
  std::string Text(const base::DictValue& value) {
    std::string text;
    EXPECT_TRUE(base::JSONWriter::Write(value, &text));
    return text;
  }
  void Populate() {
    Permission(a_, CONTENT_SETTING_ALLOW);
    Permission(b_, CONTENT_SETTING_BLOCK);
    Zoom("one.alpha.test", 1.25);
    Zoom("beta.test", 2.5);
    ASSERT_EQ(FileStatus::kOk, store_->SetConsideredFirstParty(a_, b_, true));
    ASSERT_EQ(FileStatus::kOk, store_->SetConsideredFirstParty(a_, c_, true));
    prefs_->SetString("appearance.theme", "dark");
    ASSERT_EQ(FileStatus::kOk, store_->Flush());
  }
  void CiphertextScan() {
    base::CommandLine command(base::FilePath("/usr/bin/timeout"));
    for (const auto* arg : {"--kill-after=5", "30", "rg", "-a", "-F", "-i", "-l",
                            "-e", "alpha.test", "-e", "beta.test", "-e", "gamma.test"}) {
      command.AppendArg(arg);
    }
    command.AppendArgPath(path_);
    std::string output;
    int exit = -1;
    ASSERT_TRUE(base::GetAppOutputWithExitCode(command, &output, &exit));
    EXPECT_EQ(1, exit) << output;
  }
  base::test::TaskEnvironment tasks_;
  base::ScopedTempDir temp_;
  base::FilePath path_;
  const GURL a_{"https://one.alpha.test/"}, b_{"https://beta.test/"}, c_{"https://gamma.test/"};
  std::shared_ptr<RecordFileSystem> files_;
  scoped_refptr<SitePrefStore> store_;
  std::unique_ptr<PrefService> prefs_;
  scoped_refptr<HostContentSettingsMap> map_;
  std::vector<FileStatus> errors_;
};

TEST_F(SitePrefStoreTest, NativePermissionsZoomAndEmbedListColdReopenInOwningShards) {
  Populate();
  const auto first = Shard(a_), second = Shard(b_);
  EXPECT_NE(std::string::npos, Text(first).find("one.alpha.test"));
  // Beta in the first shard is the explicit outer-site embed list, not a
  // second copy of Beta's native permission or zoom dictionary.
  ASSERT_TRUE(first.FindDict(kPermission));
  EXPECT_EQ(1u, first.FindDict(kPermission)->size());
  EXPECT_EQ(1u, second.FindDict(kPermission)->size());
  EXPECT_EQ(nullptr, first.Find("appearance.theme"));
  EXPECT_EQ(nullptr, second.Find(SitePrefStore::kEmbedList));
  Reopen();
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
  EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(b_));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, c_));
  EXPECT_FALSE(store_->IsConsideredFirstParty(b_, a_));
  const auto* zooms = prefs_->GetDict(kZoom).FindDict("x");
  ASSERT_TRUE(zooms);
  EXPECT_EQ(1.25, zooms->FindDict("one.alpha.test")->FindDouble("zoom_level"));
  EXPECT_EQ(2.5, zooms->FindDict("beta.test")->FindDouble("zoom_level"));
  EXPECT_EQ("dark", prefs_->GetString("appearance.theme"));
}

TEST_F(SitePrefStoreTest, DeletionRevokesNativePermissionAndGeneratedReferencesBeforeCallback) {
  Populate();
  bool callback = false;
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, store_->DeleteSite(b_, [&] {
    callback = true;
    EXPECT_EQ(CONTENT_SETTING_ASK, Permission(b_));
    EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
    EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
    EXPECT_TRUE(store_->IsConsideredFirstParty(a_, c_));
    EXPECT_FALSE(store_->RecordWorkingStateAdmitted("beta.test"));
    EXPECT_TRUE(store_->RecordWorkingStateAdmitted("alpha.test"));
    EXPECT_EQ(std::string::npos, Text(Shard(a_)).find("beta.test"));
    RecordInfo record;
    // R13 keeps admission closed throughout live teardown, even for lookup.
    EXPECT_EQ(FileStatus::kBusy, files_->ResolveRecord(b_, url::Origin::Create(b_), false, &record));
    std::vector<RecordInfo> records;
    ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records));
    for (const auto& live : records) EXPECT_NE("beta.test", live.domain);
  }, &deletion));
  EXPECT_TRUE(callback);
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("beta.test"));
  RecordInfo absent;
  EXPECT_EQ(FileStatus::kNotFound, files_->ResolveRecord(b_, url::Origin::Create(b_), false, &absent));
  Reopen();
  EXPECT_EQ(CONTENT_SETTING_ASK, Permission(b_));
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, c_));
  EXPECT_EQ("dark", prefs_->GetString("appearance.theme"));
  const auto* zooms = prefs_->GetDict(kZoom).FindDict("x");
  ASSERT_TRUE(zooms);
  EXPECT_EQ(nullptr, zooms->Find("beta.test"));
  ASSERT_TRUE(zooms->Find("one.alpha.test"));
}

TEST_F(SitePrefStoreTest, NativeRetirementPublicationKeepsReentrantDeletionQueued) {
  Populate();
  bool published = false;
  bool nested_teardown = false;
  base::test::TestFuture<FileStatus, RecordDeletion> outer, nested;
  store_->DeleteSiteWithTeardownAsync(b_, base::BindLambdaForTesting(
      [&](SitePrefStore::Completion done) {
        store_->DeferNativeRetirementNotification(base::BindLambdaForTesting([&] {
          EXPECT_FALSE(store_->RecordWorkingStateAdmitted("beta.test"));
          EXPECT_EQ(FileStatus::kBusy, store_->Flush());
          // The durable filesystem deletion has finished, but native publication
          // is still in progress. Even an independently recreated record must
          // not start another coordinator teardown from this nested loop.
          RecordInfo replacement;
          ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(
              b_, url::Origin::Create(b_), true, &replacement));
          store_->DeleteSiteWithTeardownAsync(b_, base::BindLambdaForTesting(
              [&](SitePrefStore::Completion resumed) {
                nested_teardown = true;
                EXPECT_TRUE(published);
                std::move(resumed).Run(FileStatus::kOk);
              }), nested.GetCallback());
          tasks_.RunUntilIdle();
          EXPECT_FALSE(nested_teardown);
          EXPECT_FALSE(nested.IsReady());
        }));
        store_->DeferNativeRetirementNotification(base::BindLambdaForTesting([&] {
          published = true;
        }));
        std::move(done).Run(FileStatus::kOk);
      }), outer.GetCallback());
  ASSERT_TRUE(outer.Wait());
  EXPECT_EQ(FileStatus::kOk, outer.Get<0>());
  ASSERT_TRUE(nested.Wait());
  EXPECT_EQ(FileStatus::kOk, nested.Get<0>());
  EXPECT_TRUE(published);
  EXPECT_TRUE(nested_teardown);
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("beta.test"));
}

TEST_F(SitePrefStoreTest, UnlistedCrossSitePermissionIsVolatileAndNeverCreatesAnEmbeddedRecord) {
  base::DictValue settings;
  base::DictValue decision;
  decision.Set("setting", static_cast<int>(CONTENT_SETTING_ALLOW));
  settings.Set("https://beta.test:443,https://one.alpha.test:443", std::move(decision));
  store_->SetValue(kPermission, base::Value(std::move(settings)), 0);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  std::vector<RecordInfo> records;
  ASSERT_EQ(FileStatus::kOk, files_->ListRecords(&records));
  EXPECT_TRUE(records.empty());
  Reopen();
  EXPECT_TRUE(prefs_->GetDict(kPermission).empty());
}

TEST_F(SitePrefStoreTest, ListedPatternPairDependencyIsRemovedFromAnotherOwnersRecord) {
  Populate();
  ASSERT_EQ(FileStatus::kOk, store_->SetConsideredFirstParty(b_, a_, true));
  const char* name = "profile.content_settings.exceptions.storage_access";
  base::DictValue settings;
  base::DictValue decision;
  decision.Set("setting", 1);
  settings.Set("https://one.alpha.test:443,https://beta.test:443", std::move(decision));
  store_->SetValue(name, base::Value(std::move(settings)), 0);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  ASSERT_TRUE(Shard(a_).FindDict(name));
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, store_->DeleteSite(b_, {}, &deletion));
  EXPECT_EQ(nullptr, Shard(a_).Find(name));
  EXPECT_EQ(std::string::npos, Text(Shard(a_)).find("beta.test"));
  Reopen();
  const base::Value* value = nullptr;
  // The native provider only writes a dictionary that has something to store,
  // so neither a grant nor an empty leftover may exist.
  EXPECT_FALSE(store_->GetValue(name, &value));
  EXPECT_TRUE(prefs_->GetDict(name).empty());
}

TEST_F(SitePrefStoreTest, FailedRootPublicationCannotAcknowledgePartialDependencyCleanup) {
  Populate();
  files_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootWritten ? FileStatus::kIo : FileStatus::kOk;
  });
  bool callback = false;
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kCommitUncertain, store_->DeleteSite(b_, [&] { callback = true; }, &deletion));
  EXPECT_FALSE(callback);
  EXPECT_FALSE(files_->unlocked());
  files_->SetFaultForTesting({});
  CloseNative();
  files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, SettingsKey(), &files_));
  Open();
  EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(b_));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
}

TEST_F(SitePrefStoreTest, PostRenameFailureReopensOnlyTheCleanDeletedGeneration) {
  Populate();
  files_->SetFaultForTesting([](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootRenamed ? FileStatus::kIo : FileStatus::kOk;
  });
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kCommitUncertain, store_->DeleteSite(b_, {}, &deletion));
  EXPECT_FALSE(files_->unlocked());
  files_->SetFaultForTesting({});
  CloseNative();
  files_.reset();
  ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, SettingsKey(), &files_));
  Open();
  EXPECT_EQ(CONTENT_SETTING_ASK, Permission(b_));
  EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_EQ(std::string::npos, Text(Shard(a_)).find("beta.test"));
}

TEST_F(SitePrefStoreTest, InvalidBatchCannotPublishAnEarlierValidReplacement) {
  Populate();
  RecordInfo record;
  ASSERT_EQ(FileStatus::kOk, files_->ResolveRecord(a_, url::Origin::Create(a_), false, &record));
  const auto cap = files_->Capability(record.id, StorePurpose::kSiteSettings);
  constexpr std::string_view bytes = "should-not-publish";
  const SettingsReplacement replacements[] = {
      {cap, StorePurpose::kSiteSettings, "uncommitted", base::as_byte_span(bytes)},
      {cap, StorePurpose::kCookies, "wrong-purpose", base::as_byte_span(bytes)}};
  EXPECT_EQ(FileStatus::kInvalid, files_->ReplaceSettings(replacements));
  ASSERT_EQ(FileStatus::kOk, files_->Sync());
  RecordFileInfo info;
  EXPECT_EQ(FileStatus::kNotFound, files_->Stat(cap, StorePurpose::kSiteSettings, "uncommitted", &info));
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
}

TEST_F(SitePrefStoreTest, SeparateProcessReadsNativeSettingsAndNoPlaintextDomains) {
  Populate();
  CiphertextScan();
  CloseNative();
  ASSERT_EQ(FileStatus::kOk, files_->Lock());
  files_.reset();
  auto command = base::GetMultiProcessTestChildBaseCommandLine();
  command.AppendSwitchPath("record-profile", path_);
  auto child = base::SpawnMultiProcessTestChild("AlloyNativeSettingsChild", command, {});
  ASSERT_TRUE(child.IsValid());
  int exit = -1;
  const bool stopped = base::WaitForMultiprocessTestChildExit(child, base::Seconds(30), &exit);
  if (!stopped) base::TerminateMultiProcessTestChild(child, 99, true);
  ASSERT_TRUE(stopped);
  ASSERT_EQ(0, exit);
  CiphertextScan();
}

TEST_F(SitePrefStoreTest, AuthenticatedWrongOwnerCannotBecomeProfileConfiguration) {
  CloseNative();
  auto raw = base::MakeRefCounted<RecordPrefStore>(files_,
      files_->ProfileCapability(StorePurpose::kProfileSettings), StorePurpose::kProfileSettings,
      "preferences", base::BindRepeating([](FileStatus) {}));
  ASSERT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, raw->ReadPrefs());
  base::DictValue decision;
  decision.Set("setting", 1);
  base::DictValue grants;
  grants.Set("https://beta.test:443,*", std::move(decision));
  base::DictValue values;
  values.Set(kPermission, std::move(grants));
  raw->SetValue("values", base::Value(std::move(values)), 0);
  ASSERT_EQ(FileStatus::kOk, raw->Flush());
  raw.reset();
  auto rejected = base::MakeRefCounted<SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
  EXPECT_EQ(PersistentPrefStore::PREF_READ_ERROR_FILE_OTHER, rejected->ReadPrefs());
  EXPECT_EQ(FileStatus::kIntegrity, rejected->last_status());
  EXPECT_TRUE(rejected->GetValues().empty());
  EXPECT_EQ(FileStatus::kIntegrity, rejected->Flush());
  raw = base::MakeRefCounted<RecordPrefStore>(files_,
      files_->ProfileCapability(StorePurpose::kProfileSettings), StorePurpose::kProfileSettings,
      "preferences", base::BindRepeating([](FileStatus) {}));
  ASSERT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, raw->ReadPrefs());
  const base::Value* original = nullptr;
  ASSERT_TRUE(raw->GetValue("values", &original));
  EXPECT_TRUE(original->GetDict().FindDict(kPermission));
}

// Damage in the record of one site. The settings of all others are read and saved.
class SitePrefStoreDamageTest : public SitePrefStoreTest {
 protected:
  static constexpr char kPair[] = "profile.content_settings.exceptions.storage_access";
  RecordInfo Record(const GURL& site) {
    RecordInfo record;
    EXPECT_EQ(FileStatus::kOk, files_->ResolveRecord(site, url::Origin::Create(site), false, &record));
    return record;
  }
  base::FilePath DirectoryOf(const GURL& site) {
    return path_.AppendASCII(ObjectName(Record(site).directory));
  }
  static std::map<base::FilePath, std::string> Content(const base::FilePath& directory) {
    std::map<base::FilePath, std::string> files;
    base::FileEnumerator scan(directory, false, base::FileEnumerator::FILES);
    for (auto path = scan.Next(); !path.empty(); path = scan.Next())
      EXPECT_TRUE(base::ReadFileToString(path, &files[path]));
    return files;
  }
  static void Damage(const base::FilePath& directory) {
    for (auto [path, bytes] : Content(directory)) {
      bytes[bytes.size() / 2] ^= 1;
      ASSERT_TRUE(base::WriteFile(path, bytes));
    }
  }
  static void PutBack(const std::map<base::FilePath, std::string>& files) {
    for (const auto& [path, bytes] : files) ASSERT_TRUE(base::WriteFile(path, bytes));
  }
  void Lock() {
    CloseNative();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
  }
  void Unlock() {
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, SettingsKey(), &files_));
    Open();
  }
  // Damage in a file of a site that only a publication finds. The file has a change that only
  // the publication brings to it. For that it reads what the file holds, and nobody else does.
  struct HiddenDamage {
    std::shared_ptr<RecordFile> file;
    std::set<base::FilePath> content;
  };
  void Hide(const GURL& site, HiddenDamage* hidden) {
    ASSERT_EQ(FileStatus::kOk, files_->OpenFile(files_->Capability(Record(site).id, StorePurpose::kCookies),
        StorePurpose::kCookies, "other", RecordOpen::kOpenOrCreate, &hidden->file));
    ASSERT_EQ(FileStatus::kOk, hidden->file->Write(0, base::as_byte_span(std::string_view("saved"))));
    ASSERT_EQ(FileStatus::kOk, hidden->file->Sync());
    files_->SetReadFaultForTesting([&](const base::FilePath& path) { hidden->content.insert(path); return 0; });
    std::vector<uint8_t> bytes(5);
    size_t read = 0;
    ASSERT_EQ(FileStatus::kOk, hidden->file->Read(0, bytes, &read));
    files_->SetReadFaultForTesting({});
    ASSERT_FALSE(hidden->content.empty());
    ASSERT_EQ(FileStatus::kOk, hidden->file->AppendBuffered(base::as_byte_span(std::string_view(" and more"))));
  }
  void Break(const HiddenDamage& hidden) {
    files_->SetReadFaultForTesting([content = hidden.content](const base::FilePath& path) {
      return content.contains(path) ? EIO : 0;
    });
  }
  // The part that writes, for changes that have to be in one save, as they are when an
  // earlier one is still running. The one before it hands over each change at once.
  scoped_refptr<internal::SitePrefStore> OpenWriter() {
    CloseNative();
    auto writer = base::MakeRefCounted<internal::SitePrefStore>(files_, base::BindRepeating([](FileStatus) {}));
    EXPECT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, writer->ReadPrefs());
    return writer;
  }
  static base::Value List() {
    return base::Value(base::DictValue().Set("alpha.test", base::ListValue().Append("beta.test")));
  }
  static base::Value Pair() {
    return base::Value(base::DictValue().Set("https://beta.test:443,https://one.alpha.test:443",
                                             base::DictValue().Set("setting", 1)));
  }
  // Replaces the settings of a site by something that the file layer finds nothing
  // wrong with.
  void WriteRaw(const GURL& site, base::DictValue values) {
    auto raw = base::MakeRefCounted<RecordPrefStore>(files_,
        files_->Capability(Record(site).id, StorePurpose::kSiteSettings), StorePurpose::kSiteSettings,
        "preferences", base::BindRepeating([](FileStatus) {}));
    ASSERT_EQ(PersistentPrefStore::PREF_READ_ERROR_NONE, raw->ReadPrefs());
    raw->SetValue("values", base::Value(std::move(values)), 0);
    ASSERT_EQ(FileStatus::kOk, raw->Flush());
  }
  // A rule for `b_` below `a_`, kept in the record of `b_`. That it is one to keep says
  // only the list in the record of `a_`.
  void AddPair() {
    store_->SetValue(kPair, Pair(), 0);
    ASSERT_EQ(FileStatus::kOk, store_->Flush());
    ASSERT_TRUE(Shard(b_).FindDict(kPair));
  }
};

TEST_F(SitePrefStoreDamageTest, TheOthersAreReadAndSavedBesideASiteDamagedFromTheStart) {
  Populate();
  const auto directory = DirectoryOf(a_);
  Lock();
  const auto whole = Content(directory);
  Damage(directory);
  const auto broken = Content(directory);
  Unlock();
  EXPECT_TRUE(Record(a_).damaged);
  EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(b_));
  EXPECT_EQ("dark", prefs_->GetString("appearance.theme"));
  EXPECT_FALSE(store_->RecordWorkingStateAdmitted("alpha.test"));
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("beta.test"));
  Permission(b_, CONTENT_SETTING_ALLOW);
  prefs_->SetString("appearance.theme", "light");
  EXPECT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_EQ(FileStatus::kOk, store_->last_status());
  // A value for the damaged site refuses nobody, and is not saved.
  Permission(a_, CONTENT_SETTING_BLOCK);
  Zoom("beta.test", 3.5);
  EXPECT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_EQ(FileStatus::kIntegrity, store_->SetFirstPartyEmbeds(a_, {c_}));
  EXPECT_EQ(FileStatus::kOk, store_->last_status());
  EXPECT_TRUE(errors_.empty());
  EXPECT_EQ(broken, Content(directory));
  Lock();
  PutBack(whole);
  Unlock();
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(b_));
  EXPECT_EQ(3.5, prefs_->GetDict(kZoom).FindDict("x")->FindDict("beta.test")->FindDouble("zoom_level"));
  EXPECT_EQ("light", prefs_->GetString("appearance.theme"));
}

// Whatever finds the damage first: a save that has to write the site itself, one that
// does not, or somebody else.
TEST_F(SitePrefStoreDamageTest, TheOthersAreSavedWhenASiteIsDamagedMeanwhile) {
  Populate();
  const auto directory = DirectoryOf(a_);
  const auto whole = Content(directory);
  Damage(directory);
  Permission(a_, CONTENT_SETTING_BLOCK);
  Permission(b_, CONTENT_SETTING_ALLOW);
  EXPECT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_TRUE(Record(a_).damaged);
  EXPECT_EQ(FileStatus::kOk, files_->failure());
  // What was read before stays in effect until the end of the session.
  EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(a_));
  prefs_->SetString("appearance.theme", "light");
  EXPECT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_TRUE(errors_.empty());
  Lock();
  PutBack(whole);
  Unlock();
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(b_));
  EXPECT_EQ("light", prefs_->GetString("appearance.theme"));
}

TEST_F(SitePrefStoreDamageTest, ARuleForTwoSitesOutlivesTheDamageOfTheOther) {
  Populate();
  AddPair();
  const auto directory = DirectoryOf(a_);
  Lock();
  const auto whole = Content(directory);
  Damage(directory);
  Unlock();
  EXPECT_TRUE(Record(a_).damaged);
  // The healthy site is not taken for a damaged one, and saving it keeps the rule.
  EXPECT_FALSE(Record(b_).damaged);
  Zoom("beta.test", 3.5);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_TRUE(Shard(b_).FindDict(kPair));
  Lock();
  PutBack(whole);
  Unlock();
  EXPECT_FALSE(Record(b_).damaged);
  EXPECT_TRUE(Shard(b_).FindDict(kPair));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
}

// The list of a site that is damaged by then is not saved, so neither is a rule of another
// one that rests on it. Otherwise the healthy site would be the one that does not fit,
// once the files of the damaged one are whole again.
TEST_F(SitePrefStoreDamageTest, ARuleIsNotKeptForAListThatWasNeverSaved) {
  // The save finds the damage where it writes the list, or in another change of the site.
  for (const bool in_list : {true, false}) {
    SCOPED_TRACE(in_list);
    Populate();
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {}));
    ASSERT_FALSE(store_->IsConsideredFirstParty(a_, b_));
    const auto directory = DirectoryOf(a_);
    HiddenDamage hidden;
    if (!in_list) Hide(a_, &hidden);
    const auto whole = Content(directory);
    auto writer = OpenWriter();
    writer->SetValue(SitePrefStore::kEmbedList, List(), 0);
    writer->SetValue(kPair, Pair(), 0);
    ASSERT_TRUE(writer->IsConsideredFirstParty(a_, b_));
    if (in_list) Damage(directory);
    else Break(hidden);
    EXPECT_EQ(FileStatus::kOk, writer->Flush());
    files_->SetReadFaultForTesting({});
    writer = nullptr;
    EXPECT_TRUE(Record(a_).damaged);
    EXPECT_FALSE(Record(b_).damaged);
    EXPECT_FALSE(Shard(b_).FindDict(kPair));
    hidden.file.reset();
    Lock();
    PutBack(whole);
    Unlock();
    EXPECT_FALSE(Record(a_).damaged);
    EXPECT_FALSE(Record(b_).damaged);
    EXPECT_FALSE(store_->IsConsideredFirstParty(a_, b_));
    EXPECT_TRUE(errors_.empty());
  }
}

// What the outer site has stored counts, also when it was damaged only after that.
TEST_F(SitePrefStoreDamageTest, ARuleIsKeptForAListThatWasSavedBeforeTheDamage) {
  Populate();
  const auto directory = DirectoryOf(a_);
  const auto whole = Content(directory);
  Damage(directory);
  files_->ReportDamage(Record(a_).id);
  store_->SetValue(kPair, Pair(), 0);
  EXPECT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_TRUE(Shard(b_).FindDict(kPair));
  Lock();
  PutBack(whole);
  Unlock();
  EXPECT_FALSE(Record(b_).damaged);
  EXPECT_TRUE(Shard(b_).FindDict(kPair));
  EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
}

// A typed call is about what is on the disk when it answers, so what it leaves to put right
// after a site was closed cannot wait for the next save.
TEST_F(SitePrefStoreDamageTest, TheCorrectionEndsBeforeATypedCallAnswers) {
  for (const bool deletion : {false, true}) {
    SCOPED_TRACE(deletion);
    Populate();
    Zoom("gamma.test", 1.5);
    ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {}));
    HiddenDamage hidden;
    Hide(a_, &hidden);
    auto writer = OpenWriter();
    writer->SetValue(kPair, Pair(), 0);
    base::UnguessableToken ticket;
    if (deletion) {
      writer->SetValue(SitePrefStore::kEmbedList, List(), 0);
      Break(hidden);
      EXPECT_EQ(FileStatus::kOk, writer->RetireSite(c_, &ticket));
      EXPECT_FALSE(ticket.is_empty());
    } else {
      Break(hidden);
      EXPECT_EQ(FileStatus::kIntegrity, writer->SetFirstPartyEmbeds(a_, {b_}));
    }
    // Before anything else has a turn.
    files_->SetReadFaultForTesting({});
    EXPECT_TRUE(Record(a_).damaged);
    EXPECT_FALSE(Shard(b_).FindDict(kPair));
    EXPECT_EQ(FileStatus::kOk, writer->last_status());
    if (deletion) {
      RecordDeletion result;
      EXPECT_EQ(FileStatus::kOk, files_->FinishRecordDeletion(ticket, &result));
      RecordInfo record;
      EXPECT_EQ(FileStatus::kNotFound, files_->ResolveRecord(c_, url::Origin::Create(c_), false, &record));
    }
    writer = nullptr;
    hidden.file.reset();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    Unlock();
    EXPECT_FALSE(Record(a_).damaged);
    EXPECT_FALSE(Record(b_).damaged);
  }
}

// The part that writes has both to tell: the ticket of the deletion, and its own end.
TEST_F(SitePrefStoreDamageTest, ADeletionGoesOnWhenItsCorrectionFails) {
  Populate();
  Zoom("gamma.test", 1.5);
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {}));
  HiddenDamage hidden;
  Hide(a_, &hidden);
  auto writer = OpenWriter();
  writer->SetValue(SitePrefStore::kEmbedList, List(), 0);
  writer->SetValue(kPair, Pair(), 0);
  int roots = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootWritten && ++roots == 2 ? FileStatus::kIo : FileStatus::kOk;
  });
  Break(hidden);
  base::UnguessableToken ticket;
  EXPECT_EQ(FileStatus::kOk, writer->RetireSite(c_, &ticket));
  EXPECT_FALSE(ticket.is_empty());
  EXPECT_EQ(FileStatus::kCommitUncertain, writer->last_status());
  hidden.file.reset();
}

// The key is gone by then. The profile closes for the error, and says so itself.
TEST_F(SitePrefStoreDamageTest, AnErrorOfTheCorrectionIsNoFailedDeletion) {
  Populate();
  Zoom("gamma.test", 1.5);
  ASSERT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(a_, {}));
  store_->SetValue(kPair, Pair(), 0);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  ASSERT_FALSE(Shard(b_).FindDict(kPair));
  HiddenDamage hidden;
  Hide(a_, &hidden);
  // Without a report, so that the deletion is the first to save it.
  base::Value* list = nullptr;
  ASSERT_TRUE(store_->GetMutableValue(SitePrefStore::kEmbedList, &list));
  *list = List();
  std::atomic<int> roots = 0;
  files_->SetFaultForTesting([&](PublishFence fence, const base::FilePath&) {
    return fence == PublishFence::kRootWritten && ++roots == 2 ? FileStatus::kIo : FileStatus::kOk;
  });
  Break(hidden);
  RecordDeletion deletion;
  EXPECT_EQ(FileStatus::kOk, store_->DeleteSite(c_, {}, &deletion));
  EXPECT_EQ(2, roots);
  EXPECT_EQ(std::vector<FileStatus>{FileStatus::kCommitUncertain}, errors_);
  EXPECT_EQ(FileStatus::kCommitUncertain, store_->last_status());
  hidden.file.reset();
  CloseNative();
  files_->SetFaultForTesting({});
  EXPECT_NE(FileStatus::kOk, files_->Lock());
  files_.reset();
  Unlock();
  RecordInfo record;
  EXPECT_EQ(FileStatus::kNotFound, files_->ResolveRecord(c_, url::Origin::Create(c_), false, &record));
}

// OK means that the list is on the disk. It cannot get there when the save finds the site
// damaged, in its settings or in another change of it.
TEST_F(SitePrefStoreDamageTest, ASetterAnswersForASiteThatIsClosedMeanwhile) {
  using Setter = base::RepeatingCallback<FileStatus()>;
  const Setter setters[] = {
      base::BindLambdaForTesting([&] { return store_->SetFirstPartyEmbeds(a_, {b_}); }),
      base::BindLambdaForTesting([&] { return store_->SetFirstPartyEmbeds(a_, {}); }),
      base::BindLambdaForTesting([&] { return store_->SetConsideredFirstParty(a_, GURL("https://delta.test/"), true); }),
      base::BindLambdaForTesting([&] { return store_->SetConsideredFirstParty(a_, b_, false); })};
  for (size_t i = 0; i < std::size(setters); ++i) for (const bool in_list : {true, false}) {
    SCOPED_TRACE(testing::Message() << i << in_list);
    Populate();
    const auto directory = DirectoryOf(a_);
    HiddenDamage hidden;
    if (!in_list) Hide(a_, &hidden);
    const auto whole = Content(directory);
    const base::Value* list = nullptr;
    ASSERT_TRUE(store_->GetValue(SitePrefStore::kEmbedList, &list));
    const auto before = list->Clone();
    if (in_list) Damage(directory);
    else Break(hidden);
    EXPECT_EQ(FileStatus::kIntegrity, setters[i].Run());
    files_->SetReadFaultForTesting({});
    EXPECT_TRUE(Record(a_).damaged);
    EXPECT_EQ(FileStatus::kOk, store_->last_status());
    ASSERT_TRUE(store_->GetValue(SitePrefStore::kEmbedList, &list));
    EXPECT_EQ(before, *list);
    // The others go on.
    EXPECT_EQ(FileStatus::kOk, store_->SetFirstPartyEmbeds(b_, {c_}));
    hidden.file.reset();
    Lock();
    PutBack(whole);
    Unlock();
    EXPECT_TRUE(store_->IsConsideredFirstParty(a_, b_));
    EXPECT_TRUE(store_->IsConsideredFirstParty(a_, c_));
    EXPECT_TRUE(store_->IsConsideredFirstParty(b_, c_));
    EXPECT_TRUE(errors_.empty());
  }
}

// The same for a list that is as it was, so that only something else is saved.
TEST_F(SitePrefStoreDamageTest, AnUnchangedListIsNoAnswerForAClosedSite) {
  for (const bool one : {true, false}) {
    SCOPED_TRACE(one);
    Populate();
    const auto directory = DirectoryOf(a_);
    const auto whole = Content(directory);
    auto writer = OpenWriter();
    const base::Value* zooms = nullptr;
    ASSERT_TRUE(writer->GetValue(kZoom, &zooms));
    auto changed = zooms->Clone();
    changed.GetDict().FindDict("x")->FindDict("one.alpha.test")->Set("zoom_level", 4.5);
    writer->SetValue(kZoom, std::move(changed), 0);
    Damage(directory);
    EXPECT_EQ(FileStatus::kIntegrity, one ? writer->SetConsideredFirstParty(a_, b_, true)
                                          : writer->SetFirstPartyEmbeds(a_, {b_, c_}));
    EXPECT_TRUE(Record(a_).damaged);
    EXPECT_EQ(FileStatus::kOk, writer->last_status());
    writer = nullptr;
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    PutBack(whole);
    Unlock();
    EXPECT_FALSE(Record(a_).damaged);
  }
}

TEST_F(SitePrefStoreDamageTest, NonsenseInOneShardIsTheDamageOfItsSite) {
  Populate();
  const auto good = Shard(a_);
  for (int kind = 0; kind < 3; ++kind) {
    base::DictValue values;
    if (kind == 0) values.Set(kPermission, "not a dictionary");
    // Settings of another site, and one of the whole profile.
    if (kind == 1) values = Shard(b_);
    if (kind == 2) values.Set("appearance.theme", "stolen");
    CloseNative();
    WriteRaw(a_, std::move(values));
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    Unlock();
    EXPECT_TRUE(Record(a_).damaged) << kind;
    EXPECT_FALSE(Record(b_).damaged) << kind;
    EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(b_));
    EXPECT_EQ("dark", prefs_->GetString("appearance.theme"));
    EXPECT_TRUE(errors_.empty());
    CloseNative();
    ASSERT_EQ(FileStatus::kOk, files_->Lock());
    files_.reset();
    ASSERT_EQ(FileStatus::kOk, RecordFileSystem::Open(path_, SettingsKey(), &files_));
    WriteRaw(a_, good.Clone());
    Open();
    EXPECT_FALSE(Record(a_).damaged);
  }
}

TEST_F(SitePrefStoreDamageTest, SitesAreDeletedBesideAndWithDamage) {
  Populate();
  ASSERT_EQ(FileStatus::kOk, store_->SetConsideredFirstParty(b_, a_, true));
  ASSERT_EQ(FileStatus::kOk, store_->SetConsideredFirstParty(b_, c_, true));
  Zoom("gamma.test", 1.5);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  const auto directory = DirectoryOf(a_);
  Lock();
  Damage(directory);
  Unlock();
  RecordDeletion deletion;
  ASSERT_EQ(FileStatus::kOk, store_->DeleteSite(c_, {}, &deletion));
  EXPECT_FALSE(store_->IsConsideredFirstParty(b_, c_));
  EXPECT_TRUE(base::PathExists(directory));
  ASSERT_EQ(FileStatus::kOk, store_->DeleteSite(a_, {}, &deletion));
  EXPECT_FALSE(base::PathExists(directory));
  EXPECT_EQ(std::string::npos, Text(Shard(b_)).find("alpha.test"));
  EXPECT_TRUE(errors_.empty());
  // It starts again, and its settings are saved.
  Permission(a_, CONTENT_SETTING_ALLOW);
  ASSERT_EQ(FileStatus::kOk, store_->Flush());
  EXPECT_TRUE(store_->RecordWorkingStateAdmitted("alpha.test"));
  Reopen();
  EXPECT_FALSE(Record(a_).damaged);
  EXPECT_EQ(CONTENT_SETTING_ALLOW, Permission(a_));
  EXPECT_EQ(CONTENT_SETTING_BLOCK, Permission(b_));
}

}  // namespace

MULTIPROCESS_TEST_MAIN(AlloyNativeSettingsChild) {
  base::test::TaskEnvironment tasks;
  std::shared_ptr<RecordFileSystem> files;
  const auto path = base::CommandLine::ForCurrentProcess()->GetSwitchValuePath("record-profile");
  if (RecordFileSystem::Open(path, SettingsKey(), &files) != FileStatus::kOk) return 1;
  auto store = base::MakeRefCounted<SitePrefStore>(files, base::BindRepeating([](FileStatus) {}));
  if (store->ReadPrefs() != PersistentPrefStore::PREF_READ_ERROR_NONE) return 2;
  auto registry = base::MakeRefCounted<user_prefs::PrefRegistrySyncable>();
  HostContentSettingsMap::RegisterProfilePrefs(registry.get());
  registry->RegisterDictionaryPref(kZoom);
  registry->RegisterStringPref("appearance.theme", "system");
  PrefServiceFactory factory;
  factory.set_user_prefs(store);
  auto prefs = factory.Create(registry);
  auto map = base::MakeRefCounted<HostContentSettingsMap>(prefs.get(), false, false, false, false);
  const GURL first("https://one.alpha.test/"), second("https://beta.test/");
  bool good = map->GetContentSetting(first, first, ContentSettingsType::NOTIFICATIONS) == CONTENT_SETTING_ALLOW &&
      map->GetContentSetting(second, second, ContentSettingsType::NOTIFICATIONS) == CONTENT_SETTING_BLOCK &&
      store->IsConsideredFirstParty(first, second) && prefs->GetString("appearance.theme") == "dark";
  const auto* zooms = prefs->GetDict(kZoom).FindDict("x");
  good = good && zooms && zooms->FindDict("one.alpha.test") && zooms->FindDict("beta.test") &&
      zooms->FindDict("one.alpha.test")->FindDouble("zoom_level") == 1.25 &&
      zooms->FindDict("beta.test")->FindDouble("zoom_level") == 2.5;
  map->ShutdownOnUIThread();
  map.reset();
  prefs.reset();
  good = good && store->Flush() == FileStatus::kOk;
  store.reset();
  good = good && files->Lock() == FileStatus::kOk;
  return good ? 0 : 3;
}

}  // namespace alloy::site_records
