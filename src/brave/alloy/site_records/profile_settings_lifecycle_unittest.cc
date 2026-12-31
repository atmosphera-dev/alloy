// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <algorithm>
#include <thread>
#include <functional>
#include <atomic>

#include <optional>

#include "base/files/scoped_temp_dir.h"
#include "base/files/file_enumerator.h"
#include "base/files/file_util.h"
#include "base/test/bind.h"
#include "base/test/run_until.h"
#include "base/containers/span.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/synchronization/waitable_event.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "base/threading/thread_restrictions.h"
#include "brave/alloy/site_records/site_pref_store.h"
#include "chrome/browser/prefs/chrome_pref_model_associator_client.h"
#include "components/prefs/in_memory_pref_store.h"
#include "components/sync_preferences/dual_layer_user_pref_store.h"
#include "brave/alloy/site_records/native_pref_view.h"
#include "brave/alloy/site_records/record_cookie_store.h"
#include "brave/alloy/site_records/record_stores.h"
#include "brave/alloy/site_records/site_profile_configuration.h"
#include "brave/alloy/site_records/profile_filter_preferences.h"
#include "brave/components/brave_shields/core/browser/ad_block_custom_filters_provider.h"
#include "brave/components/brave_shields/core/browser/ad_block_service.h"
#include "brave/components/brave_shields/core/browser/ad_block_filters_provider_manager.h"
#include "base/test/test_future.h"
#include "components/prefs/pref_registry_simple.h"
#include "cef/include/alloy/alloy_profile.h"
#include "cef/include/cef_api_hash.h"
#include "cef/libcef/browser/alloy/profile_settings.h"
#include "cef/libcef/browser/browser_context.h"
#include "cef/libcef/browser/chrome/chrome_content_browser_client_cef.h"
#include "components/pref_registry/pref_registry_syncable.h"
#include "components/prefs/pref_service.h"
#include "components/prefs/pref_service_factory.h"
#include "components/content_settings/core/browser/host_content_settings_map.h"
#include "content/public/test/browser_task_environment.h"
#include "content/public/test/mock_render_process_host.h"
#include "chrome/test/base/testing_profile.h"
#include "chrome/browser/profiles/profile_key.h"
#include "components/keyed_service/content/browser_context_dependency_manager.h"
#include "components/keyed_service/content/browser_context_keyed_service_factory.h"
#include "components/keyed_service/content/refcounted_browser_context_keyed_service_factory.h"
#include "components/keyed_service/core/keyed_service.h"
#include "components/keyed_service/core/refcounted_keyed_service.h"
#include "components/keyed_service/core/service_creation_gate.h"
#include "components/keyed_service/core/simple_dependency_manager.h"
#include "components/keyed_service/core/simple_keyed_service_factory.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/cookies/canonical_cookie.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"
#include "url/origin.h"

namespace alloy::site_records {
namespace {
constexpr char kNativeSetting[] = "alloy.native_lock_boundary";

struct ConstructionCount { int created = 0; int destroyed = 0; };
class CountedService final : public KeyedService {
 public:
  explicit CountedService(ConstructionCount* count) : count_(count) { ++count_->created; }
  ~CountedService() override { ++count_->destroyed; }
 private:
  ConstructionCount* const count_;
};
class CountedRefService final : public RefcountedKeyedService {
 public:
  explicit CountedRefService(ConstructionCount* count)
      : RefcountedKeyedService(base::SequencedTaskRunner::GetCurrentDefault()), count_(count) { ++count_->created; }
  void ShutdownOnUIThread() override {}
 private:
  ~CountedRefService() override { ++count_->destroyed; }
  ConstructionCount* const count_;
};
class CountedBrowserFactory final : public BrowserContextKeyedServiceFactory {
 public:
  CountedBrowserFactory(const char* name, ConstructionCount* count)
      : BrowserContextKeyedServiceFactory(name, BrowserContextDependencyManager::GetInstance()), count_(count) {}
  KeyedService* Get(content::BrowserContext* context) { return GetServiceForBrowserContext(context, true); }
 private:
  bool ServiceIsNULLWhileTesting() const override { return false; }
  std::unique_ptr<KeyedService> BuildServiceInstanceForBrowserContext(content::BrowserContext*) const override {
    return std::make_unique<CountedService>(count_);
  }
  ConstructionCount* const count_;
};
class CountedRefFactory final : public RefcountedBrowserContextKeyedServiceFactory {
 public:
  explicit CountedRefFactory(ConstructionCount* count)
      : RefcountedBrowserContextKeyedServiceFactory("AlloyBoundedRefCreation", BrowserContextDependencyManager::GetInstance()), count_(count) {}
  scoped_refptr<RefcountedKeyedService> Get(content::BrowserContext* context) { return GetServiceForBrowserContext(context, true); }
 private:
  bool ServiceIsNULLWhileTesting() const override { return false; }
  scoped_refptr<RefcountedKeyedService> BuildServiceInstanceFor(content::BrowserContext*) const override {
    return base::MakeRefCounted<CountedRefService>(count_);
  }
  ConstructionCount* const count_;
};
class CountedSimpleFactory final : public SimpleKeyedServiceFactory {
 public:
  explicit CountedSimpleFactory(ConstructionCount* count)
      : SimpleKeyedServiceFactory("AlloyBoundedSimpleCreation", SimpleDependencyManager::GetInstance()), count_(count) {}
  KeyedService* Get(SimpleFactoryKey* key) { return GetServiceForKey(key, true); }
 private:
  bool ServiceIsNULLWhileTesting() const override { return false; }
  std::unique_ptr<KeyedService> BuildServiceInstanceFor(SimpleFactoryKey*) const override {
    return std::make_unique<CountedService>(count_);
  }
  ConstructionCount* const count_;
};

class LockReply final : public AlloyProfileLockCallback {
 public:
  explicit LockReply(std::function<void(alloy_site_settings_result_t)> done)
      : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result) override { done_(result); }
 private:
  const std::function<void(alloy_site_settings_result_t)> done_;
  IMPLEMENT_REFCOUNTING(LockReply);
};

class BeforeMutableStore final : public PersistentPrefStore {
 public:
  BeforeMutableStore(scoped_refptr<PersistentPrefStore> source, std::function<void()> before)
      : source_(std::move(source)), before_(std::move(before)) {}
  bool GetValue(std::string_view key, const base::Value** out) const override { return source_->GetValue(key, out); }
  base::DictValue GetValues() const override { return source_->GetValues(); }
  void AddObserver(PrefStore::Observer* observer) override { source_->AddObserver(observer); }
  void RemoveObserver(PrefStore::Observer* observer) override { source_->RemoveObserver(observer); }
  bool HasObservers() const override { return source_->HasObservers(); }
  bool IsInitializationComplete() const override { return source_->IsInitializationComplete(); }
  bool GetMutableValue(std::string_view key, base::Value** out) override {
    if (before_) { auto before = std::move(before_); before(); }
    return source_->GetMutableValue(key, out);
  }
  void SetValue(std::string_view key, base::Value value, uint32_t flags) override { source_->SetValue(key, std::move(value), flags); }
  void SetValueSilently(std::string_view key, base::Value value, uint32_t flags) override { source_->SetValueSilently(key, std::move(value), flags); }
  void ReportValueChanged(std::string_view key, uint32_t flags) override { source_->ReportValueChanged(key, flags); }
  void RemoveValue(std::string_view key, uint32_t flags) override { source_->RemoveValue(key, flags); }
  void RemoveValuesByPrefixSilently(std::string_view prefix) override { source_->RemoveValuesByPrefixSilently(prefix); }
  bool ReadOnly() const override { return source_->ReadOnly(); }
  PrefReadError GetReadError() const override { return source_->GetReadError(); }
  PrefReadError ReadPrefs() override { return source_->ReadPrefs(); }
  void ReadPrefsAsync(ReadErrorDelegate* delegate) override { source_->ReadPrefsAsync(delegate); }
  void CommitPendingWrite(base::OnceClosure reply, base::OnceClosure done) override { source_->CommitPendingWrite(std::move(reply), std::move(done)); }
  void SchedulePendingLossyWrites() override { source_->SchedulePendingLossyWrites(); }
  void OnStoreDeletionFromDisk() override { source_->OnStoreDeletionFromDisk(); }
  bool HasReadErrorDelegate() const override { return source_->HasReadErrorDelegate(); }
 private:
  ~BeforeMutableStore() override = default;
  const scoped_refptr<PersistentPrefStore> source_;
  std::function<void()> before_;
};

class ProfileSettingsLifecycleTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_NE(nullptr, cef_api_hash(CEF_API_VERSION, 0));
    ASSERT_TRUE(temp_.CreateUniqueTempDir());
    const auto path = temp_.GetPath().AppendASCII("encrypted").AsUTF8Unsafe();
    std::thread create([&] { profile_ = AlloyCreateProfile(path, "lifecycle-password"); });
    create.join();
    ASSERT_TRUE(profile_);
    OpenProjection();
  }
  void TearDown() override {
    prefs_.reset(); store_.reset(); tasks_.RunUntilIdle();
    std::thread release([&] { profile_ = nullptr; }); release.join();
    tasks_.RunUntilIdle();
  }
  void OpenProjection() {
    store_ = alloy::GetProfilePrefStore(profile_);
    ASSERT_TRUE(store_);
    bool ready = false;
    store_->InitializeAsync(base::BindLambdaForTesting([&](FileStatus status) {
      EXPECT_EQ(FileStatus::kOk, status); ready = true;
    }));
    tasks_.RunUntilIdle(); ASSERT_TRUE(ready);
    auto registry = base::MakeRefCounted<user_prefs::PrefRegistrySyncable>();
    registry->RegisterStringPref(kNativeSetting, "");
    PrefServiceFactory factory; factory.set_user_prefs(store_);
    prefs_ = factory.Create(registry);
  }
  content::BrowserTaskEnvironment tasks_;
  base::ScopedTempDir temp_;
  CefRefPtr<AlloyProfile> profile_;
  scoped_refptr<SitePrefStore> store_;
  std::unique_ptr<PrefService> prefs_;
};

TEST(ProfileAutoLockApiTest, RuntimeAdoptionPreservesCoreOnlyBlockingLockWithoutUiPumping) {
  content::BrowserTaskEnvironment tasks;
  ASSERT_NE(nullptr, cef_api_hash(CEF_API_VERSION, 0));
  base::ScopedTempDir temp; ASSERT_TRUE(temp.CreateUniqueTempDir());
  CefRefPtr<AlloyProfile> profile;
  const auto path = temp.GetPath().AppendASCII("standalone").AsUTF8Unsafe();
  std::thread create([&] { profile = AlloyCreateProfile(path, "standalone-password"); });
  create.join(); ASSERT_TRUE(profile);
  alloy::InitializeProfileAutoLock();
  base::WaitableEvent completed;
  bool locked = false;
  std::thread lock([&] { locked = profile->Lock(); completed.Signal(); });
  const bool without_pumping = completed.TimedWait(base::Seconds(5));
  // If the regression is present, drain its queued UI lock before joining so
  // the test records a failure rather than hanging the entire native suite.
  if (!without_pumping) tasks.RunUntilIdle();
  lock.join(); EXPECT_TRUE(without_pumping); ASSERT_TRUE(locked);
  EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile->GetState());
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile->UnlockWithPassword("standalone-password"); });
  unlock.join(); ASSERT_TRUE(unlocked);
  auto fresh = alloy::GetProfilePrefStore(profile); ASSERT_TRUE(fresh);
  tasks.RunUntilIdle();
  EXPECT_EQ(ALLOY_PROFILE_UNLOCKED, profile->GetState());
  EXPECT_EQ(fresh, alloy::GetProfilePrefStore(profile));
  fresh.reset();
  std::thread release([&] { profile = nullptr; }); release.join();
  tasks.RunUntilIdle();
}

void BrowserCloseOverlappingStandaloneLock(bool adopt_before_lock) {
  content::BrowserTaskEnvironment tasks;
  ASSERT_NE(nullptr, cef_api_hash(CEF_API_VERSION, 0));
  base::ScopedTempDir temp; ASSERT_TRUE(temp.CreateUniqueTempDir());
  CefRefPtr<AlloyProfile> profile;
  std::thread create([&] {
    profile = AlloyCreateProfile(temp.GetPath().AppendASCII("standalone").AsUTF8Unsafe(), "shutdown-password");
  });
  create.join(); ASSERT_TRUE(profile);
  if (adopt_before_lock) alloy::InitializeProfileAutoLock();
  base::WaitableEvent entered, release;
  alloy::SetProfileStandaloneLockHookForTesting(profile, base::BindLambdaForTesting([&] {
    entered.Signal(); release.Wait();
  }));
  bool locked = false;
  std::thread worker([&] { locked = profile->Lock(); });
  const bool started = entered.TimedWait(base::Seconds(5));
  if (!started) { release.Signal(); worker.join(); FAIL() << "standalone lock did not enter"; }
  EXPECT_EQ(ALLOY_PROFILE_TRANSITION, profile->GetState());
  // Browser close must pump this release and then acquire its own lock, rather
  // than await a UI completion that the standalone worker never sends.
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(FROM_HERE,
      base::BindLambdaForTesting([&] { release.Signal(); }), base::Milliseconds(10));
  alloy::LockProfilesForBrowserClose();
  worker.join(); EXPECT_TRUE(locked);
  EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile->GetState());
  alloy::SetProfileStandaloneLockHookForTesting(profile, {});
  profile = nullptr; tasks.RunUntilIdle();
}

TEST(ProfileAutoLockApiTest, BrowserCloseJoinsStandaloneLockWithAdoptedRuntime) {
  BrowserCloseOverlappingStandaloneLock(true);
}
TEST(ProfileAutoLockApiTest, BrowserCloseAdoptsRuntimeDuringStandaloneLock) {
  BrowserCloseOverlappingStandaloneLock(false);
}

TEST_F(ProfileSettingsLifecycleTest, FencedDualLayerWritersCannotPublishSyntheticChangesOrMirrorIntoAccount) {
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  ASSERT_TRUE(view->BeginConstruction(base::BindOnce([] {}))); view->ConstructionFinished();
  auto account = base::MakeRefCounted<InMemoryPrefStore>();
  auto dual = base::MakeRefCounted<sync_preferences::DualLayerUserPrefStore>(view, account,
      base::MakeRefCounted<ChromePrefModelAssociatorClient>());
  dual->SetValue(kNativeSetting, base::Value("accepted"), 0);
  struct Observer final : PrefStore::Observer {
    void OnInitializationCompleted(bool) override {}
    void OnPrefValueChanged(std::string_view) override { ++changes; }
    int changes = 0;
  } observer;
  dual->AddObserver(&observer);
  bool completed = false;
  store_->DeleteAllSitesWithTeardownAsync({}, base::BindLambdaForTesting(
      [&](FileStatus status, RecordDeletion) {
        EXPECT_EQ(FileStatus::kOk, status); EXPECT_TRUE(dual->ReadOnly());
        dual->SetValue(kNativeSetting, base::Value("refused"), 0);
        dual->SetValueSilently(kNativeSetting, base::Value("refused-silent"), 0);
        base::Value* scratch = nullptr;
        ASSERT_TRUE(dual->GetMutableValue(kNativeSetting, &scratch));
        *scratch = base::Value("refused-mutable"); dual->ReportValueChanged(kNativeSetting, 0);
        dual->RemoveValue(kNativeSetting, 0); dual->RemoveValuesByPrefixSilently("");
        const base::Value* value = nullptr;
        ASSERT_TRUE(dual->GetValue(kNativeSetting, &value)); EXPECT_EQ("accepted", value->GetString());
        EXPECT_FALSE(account->GetValue(kNativeSetting, &value)); EXPECT_EQ(0, observer.changes);
        dual->SetValue("new.mutable.default", base::Value(base::Value::Type::DICT), 0);
        ASSERT_TRUE(dual->GetMutableValue("new.mutable.default", &scratch));
        scratch->GetDict().Set("late", true); dual->ReportValueChanged("new.mutable.default", 0);
        EXPECT_FALSE(dual->GetValue("new.mutable.default", &value)); completed = true;
      }));
  tasks_.RunUntilIdle(); EXPECT_TRUE(completed);
  dual->RemoveObserver(&observer); dual.reset(); view->FinishTeardown();
}

TEST_F(ProfileSettingsLifecycleTest, NativeEditBeforeLockSurvivesWithoutOwnerPumpingBeforeRevocation) {
  bool locked = false;
  const auto cache = store_->GetNativeCacheForTesting();
  base::WaitableEvent revoked;
  {
    base::ScopedDisallowBlocking restricted;
    prefs_->SetString(kNativeSetting, "completed-native-value");
    ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
      EXPECT_EQ(ALLOY_SETTINGS_OK, result);
      EXPECT_FALSE(cache); locked = true;
    })));
    store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { revoked.Signal(); }));
  }
  // The I/O fence is not a key-revocation fence. Until UI/native teardown can
  // run, existing consumers retain admitted storage for their final writes.
  ASSERT_TRUE(revoked.TimedWait(base::Seconds(5)));
  EXPECT_FALSE(store_->ReadOnly()); EXPECT_FALSE(locked); EXPECT_TRUE(cache);
  EXPECT_EQ(ALLOY_PROFILE_TRANSITION, profile_->GetState());
  tasks_.RunUntilIdle();
  ASSERT_TRUE(locked); EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState());
  prefs_.reset(); store_.reset(); tasks_.RunUntilIdle();
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join(); ASSERT_TRUE(unlocked);
  OpenProjection();
  EXPECT_EQ("completed-native-value", prefs_->GetString(kNativeSetting));
}

TEST_F(ProfileSettingsLifecycleTest, KeyRevocationDuringNativeConstructionMustNotCrash) {
  prefs_->SetString(kNativeSetting, "native-private-marker");
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  const auto cache = store_->GetNativeCacheForTesting();
  std::unique_ptr<PrefService> native_prefs;
  scoped_refptr<HostContentSettingsMap> map;
  bool completed = false, torn_down = false;
  ASSERT_TRUE(view->BeginConstruction(base::BindLambdaForTesting([&] {
    ASSERT_TRUE(map); map->ShutdownOnUIThread(); map = nullptr;
    native_prefs.reset(); torn_down = true;
    view->FinishTeardown();
  })));
  auto adapter = base::MakeRefCounted<BeforeMutableStore>(view, [&] {
    EXPECT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
      EXPECT_EQ(ALLOY_SETTINGS_OK, result);
      EXPECT_TRUE(torn_down); EXPECT_FALSE(map); EXPECT_FALSE(native_prefs);
      EXPECT_FALSE(cache); EXPECT_TRUE(view->GetValues().empty());
      EXPECT_TRUE(prefs_->GetString(kNativeSetting).empty());
      EXPECT_EQ(nullptr, alloy::GetProfilePrefStore(profile_)); completed = true;
    })));
    base::WaitableEvent revoked;
    store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { revoked.Signal(); }));
    EXPECT_TRUE(revoked.TimedWait(base::Seconds(5)));
    EXPECT_FALSE(store_->ReadOnly()); EXPECT_FALSE(completed);
    const base::Value* external = nullptr;
    EXPECT_TRUE(store_->GetValue(kNativeSetting, &external));
    EXPECT_TRUE(view->CanStartServiceConstruction());
    EXPECT_EQ(nullptr, alloy::GetProfilePrefStore(profile_));
  });
  auto registry = base::MakeRefCounted<user_prefs::PrefRegistrySyncable>();
  HostContentSettingsMap::RegisterProfilePrefs(registry.get());
  PrefServiceFactory factory; factory.set_user_prefs(adapter);
  native_prefs = factory.Create(registry);
  map = base::MakeRefCounted<HostContentSettingsMap>(native_prefs.get(), false, false, false, false);
  view->ConstructionFinished();
  tasks_.RunUntilIdle();
  EXPECT_TRUE(completed); EXPECT_TRUE(torn_down);
  EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState());
  EXPECT_TRUE(store_->ReadOnly());
  EXPECT_TRUE(view->GetValues().empty());
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join(); ASSERT_TRUE(unlocked); OpenProjection();
  EXPECT_EQ("native-private-marker", prefs_->GetString(kNativeSetting));
}

TEST_F(ProfileSettingsLifecycleTest, LockCallbackWaitsForEveryNativeViewAndRejectsPreparedConstruction) {
  prefs_->SetString(kNativeSetting, "bounded-private-cache");
  auto active = store_->CreateNativeView(); auto prepared = store_->CreateNativeView();
  ASSERT_TRUE(active); ASSERT_TRUE(prepared);
  bool teardown_requested = false, completed = false;
  ASSERT_TRUE(active->BeginConstruction(base::BindLambdaForTesting([&] { teardown_requested = true; })));
  active->ConstructionFinished();
  const auto cache = store_->GetNativeCacheForTesting();
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); EXPECT_FALSE(cache);
    EXPECT_TRUE(active->GetValues().empty()); EXPECT_TRUE(prepared->GetValues().empty());
    completed = true;
  })));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(teardown_requested); EXPECT_FALSE(completed); EXPECT_TRUE(cache);
  EXPECT_EQ(ALLOY_PROFILE_TRANSITION, profile_->GetState());
  EXPECT_FALSE(prepared->BeginConstruction(base::BindOnce([] {})));
  EXPECT_FALSE(store_->CreateNativeView());
  bool joined = false;
  EXPECT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); EXPECT_FALSE(cache); joined = true;
  })));
  EXPECT_FALSE(joined);
  bool unlocked = true;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join(); EXPECT_FALSE(unlocked);
  active->FinishTeardown(); tasks_.RunUntilIdle();
  EXPECT_TRUE(completed); EXPECT_TRUE(joined); EXPECT_FALSE(cache);
  const base::Value* value = nullptr;
  EXPECT_FALSE(store_->GetValue(kNativeSetting, &value));
  EXPECT_FALSE(active->GetValue(kNativeSetting, &value));
  EXPECT_EQ(nullptr, alloy::GetProfilePrefStore(profile_));
}

TEST_F(ProfileSettingsLifecycleTest, RevokedGenerationCannotStartNativeFactoryConstructors) {
  ConstructionCount warm_count, late_count, ref_count, simple_count;
  CountedBrowserFactory warm("AlloyBoundedWarmCreation", &warm_count);
  CountedBrowserFactory late("AlloyBoundedLateCreation", &late_count);
  CountedRefFactory ref(&ref_count);
  CountedSimpleFactory simple(&simple_count);
  auto native = std::make_unique<TestingProfile>();
  auto view = store_->CreateNativeView(); ASSERT_TRUE(view);
  bool teardown_requested = false, complete = false;
  ASSERT_TRUE(view->BeginConstruction(base::BindLambdaForTesting([&] { teardown_requested = true; })));
  view->ConstructionFinished();
  auto admitted = base::BindRepeating([](scoped_refptr<NativePrefView> view) {
    return view->CanStartServiceConstruction();
  }, view);
  ServiceCreationGate::Attach(*native, admitted);
  native->GetProfileKey()->SetServiceCreationGate(admitted);
  auto* existing = warm.Get(native.get()); ASSERT_TRUE(existing);
  ASSERT_EQ(1, warm_count.created);
  const auto cache = store_->GetNativeCacheForTesting();
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); EXPECT_FALSE(native);
    EXPECT_EQ(1, warm_count.destroyed); EXPECT_FALSE(cache); complete = true;
  })));
  tasks_.RunUntilIdle(); ASSERT_TRUE(teardown_requested); EXPECT_FALSE(complete);
  // Existing native working objects may finish teardown; all three native
  // factory families must refuse to start another actual service constructor.
  EXPECT_EQ(existing, warm.Get(native.get()));
  EXPECT_EQ(nullptr, late.Get(native.get()));
  EXPECT_FALSE(ref.Get(native.get()));
  EXPECT_EQ(nullptr, simple.Get(native->GetProfileKey()));
  EXPECT_EQ(0, late_count.created); EXPECT_EQ(0, ref_count.created); EXPECT_EQ(0, simple_count.created);
  native.reset();
  view->FinishTeardown(); tasks_.RunUntilIdle();
  EXPECT_TRUE(complete); EXPECT_FALSE(cache);
}

void PrepareFilterInput(CefRefPtr<AlloyProfile> profile,
    content::BrowserTaskEnvironment& tasks, std::unique_ptr<NativeProfileConfiguration>* out) {
  base::test::TestFuture<alloy_site_settings_result_t, std::unique_ptr<NativeProfileConfiguration>> reply;
  alloy::PrepareNativeProfileConfiguration(profile, reply.GetCallback());
  tasks.RunUntilIdle();
  if (!reply.IsReady()) { ADD_FAILURE() << "native filter input preparation did not complete"; return; }
  auto [status, input] = reply.Take();
  EXPECT_EQ(ALLOY_SETTINGS_OK, status); *out = std::move(input);
}
std::unique_ptr<PrefService> NativeFilterPrefs(scoped_refptr<ProfileFilterPreferences> prefs) {
  auto registry = base::MakeRefCounted<PrefRegistrySimple>();
  brave_shields::RegisterPrefsForAdBlockService(registry.get());
  PrefServiceFactory factory; factory.set_user_prefs(prefs); return factory.Create(registry);
}

class HeldContext final : public CefBrowserContext {
 public:
  explicit HeldContext(bool* ended) : CefBrowserContext(CefRequestContextSettings()), ended_(ended) {}
  content::BrowserContext* AsBrowserContext() override { return nullptr; }
  Profile* AsProfile() override { return nullptr; }
  bool IsInitialized() const override { return false; }
  void StoreOrTriggerInitCallback(base::OnceClosure) override {}
 private:
  ~HeldContext() override { *ended_ = true; }
  bool* const ended_;
};
TEST_F(ProfileSettingsLifecycleTest, ABrowserContextEndsWithItsLastHold) {
  bool ended = false;
  auto* context = new HeldContext(&ended);
  {
    std::vector<CefBrowserContext::Hold> holds;
    holds.emplace_back(*context);
    CefBrowserContext::Hold second(*context);
    holds.emplace_back(*context);
    holds.clear();
    tasks_.RunUntilIdle(); EXPECT_FALSE(ended);
    const CefBrowserContext::Hold moved(std::move(second));
    EXPECT_EQ(context, moved.get()); EXPECT_FALSE(second.get());
    tasks_.RunUntilIdle(); EXPECT_FALSE(ended);
  }
  // Only later, so that whoever let go can still finish.
  EXPECT_FALSE(ended);
  tasks_.RunUntilIdle(); EXPECT_TRUE(ended);
}

TEST_F(ProfileSettingsLifecycleTest, EntryClosesNavigationBeforePostedTeardownAndJoinsLocks) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input);
  ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  bool retired = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] {
    native.reset(); input.reset(); retired = true;
  }));
  input->ConstructionFinished();
  ASSERT_TRUE(alloy::ProfileNavigationAllowed(*input));
  // A document whose commit is under way when the lock begins still arrives. The answer
  // to that judges the renderer, so a refusal would end it as hostile.
  ChromeContentBrowserClientCef client;
  auto process = std::make_unique<content::MockRenderProcessHost>(native.get());
  const GURL arriving("https://arriving.test/");
  ASSERT_TRUE(client.CanCommitURL(process.get(), arriving));
  int completed = 0;
  auto reply = [&] {
    return new LockReply([&](alloy_site_settings_result_t status) {
      EXPECT_EQ(ALLOY_SETTINGS_OK, status); EXPECT_TRUE(retired);
      EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState()); ++completed;
    });
  };
  ASSERT_TRUE(profile_->LockAsync(reply()));
  EXPECT_FALSE(alloy::ProfileNavigationAllowed(*input));
  EXPECT_TRUE(client.CanCommitURL(process.get(), arriving));
  process.reset();
  EXPECT_TRUE(input->admitted()); EXPECT_FALSE(retired); EXPECT_EQ(0, completed);
  ASSERT_TRUE(profile_->LockAsync(reply()));
  EXPECT_FALSE(retired); EXPECT_EQ(0, completed);
  tasks_.RunUntilIdle();
  EXPECT_TRUE(retired); EXPECT_EQ(2, completed);
}

TEST_F(ProfileSettingsLifecycleTest, FilterInputSharesProfileAndLockDrainsNativeEditBeforeUnlock) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  auto filters = ProfileFilterPreferences::Get(*native); ASSERT_TRUE(filters);
  auto native_prefs = NativeFilterPrefs(filters);
  brave_shields::AdBlockFiltersProviderManager manager;
  brave_shields::AdBlockCustomFiltersProvider producer(native_prefs.get(), &manager);
  ASSERT_TRUE(producer.UpdateCustomFilters("||cef-filter-generation.invalid^"));
  std::unique_ptr<NativeProfileConfiguration> unused;
  PrepareFilterInput(profile_, tasks_, &unused); ASSERT_TRUE(unused); unused.reset();
  EXPECT_EQ(filters, ProfileFilterPreferences::Get(*native));
  ASSERT_TRUE(producer.UpdateCustomFilters("||cef-filter-completed-native-edit.invalid^"));
  bool retired = false, locked = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] {
    native.reset(); input.reset(); retired = true;
  }));
  input->ConstructionFinished();
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t status) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, status); EXPECT_TRUE(retired); EXPECT_TRUE(filters->ReadOnly());
    EXPECT_TRUE(filters->GetValues().empty()); EXPECT_TRUE(producer.GetCustomFilters().empty()); locked = true;
  })));
  tasks_.RunUntilIdle(); ASSERT_TRUE(locked); EXPECT_FALSE(producer.UpdateCustomFilters("late"));
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join(); ASSERT_TRUE(unlocked);
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  native = std::make_unique<TestingProfile>(); input->Attach(*native);
  auto fresh = ProfileFilterPreferences::Get(*native); ASSERT_TRUE(fresh); EXPECT_NE(filters, fresh);
  auto fresh_prefs = NativeFilterPrefs(fresh);
  brave_shields::AdBlockFiltersProviderManager fresh_manager;
  brave_shields::AdBlockCustomFiltersProvider fresh_producer(fresh_prefs.get(), &fresh_manager);
  EXPECT_EQ("||cef-filter-completed-native-edit.invalid^", fresh_producer.GetCustomFilters());
  EXPECT_TRUE(producer.GetCustomFilters().empty()); EXPECT_FALSE(producer.UpdateCustomFilters("old-generation"));
  input->SetTeardownHandler(base::BindOnce([] {})); input->ConstructionFinished();
  native.reset(); input.reset(); tasks_.RunUntilIdle();
}

TEST_F(ProfileSettingsLifecycleTest, StartedNativeConstructionFinishesBeforeServiceGateCloses) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>();
  bool retired = false, locked = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] { native.reset(); input.reset(); retired = true; }));
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t status) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, status); EXPECT_TRUE(retired); locked = true;
  })));
  base::WaitableEvent revoked;
  store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { revoked.Signal(); }));
  ASSERT_TRUE(revoked.TimedWait(base::Seconds(5))); EXPECT_FALSE(locked);
  input->Attach(*native);
  EXPECT_TRUE(ProfileFilterPreferences::Get(*native)); EXPECT_TRUE(input->admitted());
  EXPECT_FALSE(alloy::ProfileNavigationAllowed(*input));
  input->ConstructionFinished(); tasks_.RunUntilIdle(); EXPECT_TRUE(locked);
}

TEST_F(ProfileSettingsLifecycleTest, ProfileLockWipesFilterInputRetainedByPreparedConfiguration) {
  std::unique_ptr<NativeProfileConfiguration> active, prepared;
  PrepareFilterInput(profile_, tasks_, &active); ASSERT_TRUE(active); ASSERT_TRUE(active->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); active->Attach(*native);
  auto filters = ProfileFilterPreferences::Get(*native); ASSERT_TRUE(filters);
  auto native_prefs = NativeFilterPrefs(filters);
  brave_shields::AdBlockFiltersProviderManager manager;
  brave_shields::AdBlockCustomFiltersProvider producer(native_prefs.get(), &manager);
  ASSERT_TRUE(producer.UpdateCustomFilters("||prepared-filter-private.invalid^"));
  active->SetTeardownHandler(base::BindOnce([] {})); active->ConstructionFinished();
  native.reset(); active.reset(); tasks_.RunUntilIdle();
  EXPECT_TRUE(filters->available());
  PrepareFilterInput(profile_, tasks_, &prepared); ASSERT_TRUE(prepared);
  bool locked = false;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t status) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, status); EXPECT_TRUE(filters->ReadOnly());
    EXPECT_TRUE(filters->GetValues().empty()); locked = true;
  })));
  tasks_.RunUntilIdle(); ASSERT_TRUE(locked);
  EXPECT_FALSE(prepared->BeginConstruction()); EXPECT_TRUE(producer.GetCustomFilters().empty());
  prepared.reset(); tasks_.RunUntilIdle();
}

TEST_F(ProfileSettingsLifecycleTest, NativeNamespaceSharesDurabilityIsolationAndLockLifetime) {
  std::unique_ptr<NativeProfileConfiguration> configuration;
  alloy::PrepareNativeProfileConfiguration(profile_, base::BindLambdaForTesting(
      [&](alloy_site_settings_result_t result, std::unique_ptr<NativeProfileConfiguration> input) {
        EXPECT_EQ(ALLOY_SETTINGS_OK, result); configuration = std::move(input);
      }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(configuration);
  ASSERT_TRUE(configuration->BeginConstruction());
  auto family = SiteProfilePrefsForNamespace(*configuration, "alloy.family_link");
  auto other = SiteProfilePrefsForNamespace(*configuration, "alloy.other_owner");
  prefs_->SetString(kNativeSetting, "outside-namespace");
  family->SetValue("setting", base::Value("family-value"), 0);
  other->SetValue("setting", base::Value("other-value"), 0);
  auto values = family->GetValues();
  ASSERT_EQ(1u, values.size());
  ASSERT_TRUE(values.FindString("setting"));
  EXPECT_EQ("family-value", *values.FindString("setting"));
  const auto ui = std::this_thread::get_id();
  std::atomic<bool> backend_thread{false};
  bool replied = false;
  base::WaitableEvent committed;
  family->CommitPendingWrite(base::BindLambdaForTesting([&] { replied = true; }),
      base::BindLambdaForTesting([&] {
        backend_thread.store(std::this_thread::get_id() != ui); committed.Signal();
      }));
  ASSERT_TRUE(committed.TimedWait(base::Seconds(5)));
  EXPECT_TRUE(backend_thread.load());
  tasks_.RunUntilIdle(); EXPECT_TRUE(replied);
  bool torn_down = false, locked = false;
  configuration->SetTeardownHandler(base::BindLambdaForTesting([&] {
    family.reset(); other.reset(); configuration.reset(); torn_down = true;
  }));
  configuration->ConstructionFinished();
  const auto cache = store_->GetNativeCacheForTesting();
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); EXPECT_TRUE(torn_down);
    EXPECT_FALSE(configuration); EXPECT_FALSE(cache); locked = true;
  })));
  tasks_.RunUntilIdle(); ASSERT_TRUE(locked);
  prefs_.reset(); store_.reset(); tasks_.RunUntilIdle();
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join(); ASSERT_TRUE(unlocked); OpenProjection();
  const base::Value* value = nullptr;
  ASSERT_TRUE(store_->GetValue("alloy.family_link.setting", &value));
  EXPECT_EQ("family-value", value->GetString());
  ASSERT_TRUE(store_->GetValue("alloy.other_owner.setting", &value));
  EXPECT_EQ("other-value", value->GetString());
  EXPECT_EQ("outside-namespace", prefs_->GetString(kNativeSetting));
}

class DeletionReply final : public AlloyRecordDeletionCallback {
 public:
  explicit DeletionReply(std::function<void(alloy_site_settings_result_t)> done)
      : done_(std::move(done)) {}
  void OnComplete(alloy_site_settings_result_t result, bool) override { done_(result); }
 private:
  const std::function<void(alloy_site_settings_result_t)> done_;
  IMPLEMENT_REFCOUNTING(DeletionReply);
};

// Site stores close on their own sequences, after the native context is gone.
class SiteStoreLifecycleTest : public ProfileSettingsLifecycleTest {
 protected:
  void SetUp() override {
    ProfileSettingsLifecycleTest::SetUp();
    PrepareFilterInput(profile_, tasks_, &input_);
    ASSERT_TRUE(input_);
    stores_ = GetRecordStores(*input_);
    ASSERT_TRUE(stores_);
  }
  void TearDown() override {
    shard_ = nullptr;
    stores_ = nullptr;
    input_.reset();
    ProfileSettingsLifecycleTest::TearDown();
  }
  scoped_refptr<RecordShard> OpenStore(const GURL& url) {
    base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> result;
    stores_->Open(url, url::Origin::Create(url), StorePurpose::kCookies,
                  RecordStores::Admission::kCreate, base::DoNothing(), result.GetCallback());
    EXPECT_EQ(FileStatus::kOk, result.Get<0>());
    return std::get<1>(result.Take());
  }
  static FileStatus Write(RecordShard& shard, std::string_view text) {
    std::shared_ptr<RecordFile> file;
    const auto status = shard.files().OpenFile(shard.capability(), shard.purpose(), "value",
                                               RecordOpen::kOpenOrCreate, &file);
    return status == FileStatus::kOk ? file->Write(0, base::as_byte_span(text)) : status;
  }
  // Nothing but a missing file counts as absent.
  static std::optional<uint64_t> StoredLength(RecordShard& shard) {
    RecordFileInfo info;
    const auto status = shard.files().Stat(shard.capability(), shard.purpose(), "value", &info);
    if (status == FileStatus::kNotFound) return std::nullopt;
    EXPECT_EQ(FileStatus::kOk, status);
    return info.length;
  }
  std::unique_ptr<NativeProfileConfiguration> input_;
  scoped_refptr<RecordStores> stores_;
  scoped_refptr<RecordShard> shard_;
  const GURL a_{"https://alpha.test/"}, b_{"https://beta.test/"};
};

TEST_F(SiteStoreLifecycleTest, LockKeepsTheKeysUntilEveryStoreHasSaved) {
  shard_ = OpenStore(a_);
  input_.reset();
  bool locked = false;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); locked = true;
  })));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(locked);
  EXPECT_EQ(ALLOY_PROFILE_TRANSITION, profile_->GetState());
  EXPECT_EQ(FileStatus::kOk, Write(*shard_, "saved during the lock"));
  shard_ = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_TRUE(locked);
  EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState());
}

// Nothing here waits for the time after which an unused store closes by itself.
TEST_F(SiteStoreLifecycleTest, DamageAsksEveryStoreOfItsSiteToCloseAtOnce) {
  std::vector<std::string> asked;
  std::vector<scoped_refptr<RecordShard>> open;
  for (const auto& [site, purpose, name] : {
           std::tuple(a_, StorePurpose::kIndexedDb, "alpha databases"),
           std::tuple(a_, StorePurpose::kDomStorage, "alpha values"),
           std::tuple(b_, StorePurpose::kIndexedDb, "beta databases")}) {
    base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> result;
    stores_->Open(site, url::Origin::Create(site), purpose, RecordStores::Admission::kCreate,
        base::BindLambdaForTesting([&asked, name = std::string(name)] { asked.push_back(name); }),
        result.GetCallback());
    ASSERT_EQ(FileStatus::kOk, result.Get<0>());
    open.push_back(std::get<1>(result.Take()));
  }
  open[0]->ReportError(FileStatus::kIntegrity);
  ASSERT_TRUE(base::test::RunUntil([&] { return asked.size() == 2; }));
  tasks_.RunUntilIdle();
  std::ranges::sort(asked);
  EXPECT_EQ((std::vector<std::string>{"alpha databases", "alpha values"}), asked);
  EXPECT_FALSE(open[1]->capability().active());
  EXPECT_EQ(FileStatus::kOk, Write(*open[2], "goes on"));
  open.clear();
  // The site can be deleted, and starts again.
  base::test::TestFuture<alloy_site_settings_result_t> deleted;
  ASSERT_TRUE(profile_->DeleteSiteRecord(a_.spec(),
      new DeletionReply([&](alloy_site_settings_result_t result) { deleted.SetValue(result); })));
  EXPECT_EQ(ALLOY_SETTINGS_OK, deleted.Get());
  EXPECT_EQ(FileStatus::kOk, Write(*OpenStore(a_), "new"));
}

// With and without sleep among the reasons that the app wants to lock for.
class SleepDuringLockTest : public SiteStoreLifecycleTest,
                            public testing::WithParamInterface<bool> {
 protected:
  void SetUp() override {
    SiteStoreLifecycleTest::SetUp();
    if (!GetParam()) ASSERT_TRUE(alloy::SetSystemLockReasonsForTesting(profile_, 0));
    shard_ = OpenStore(a_);
    input_.reset();
  }
  void ExpectLockedWithoutTheStore() {
    EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState());
    EXPECT_FALSE(shard_->capability().active());
    EXPECT_TRUE(shard_->files().KeysClearedForTesting());
    EXPECT_EQ(FileStatus::kDenied, Write(*shard_, "late"));
  }
 private:
  // Nothing but the sleep ends the wait for a store that never closes.
  const base::AutoReset<base::TimeDelta> silence_ =
      alloy::SetStoreSilenceForTesting(base::Hours(1));
};
INSTANTIATE_TEST_SUITE_P(All, SleepDuringLockTest, testing::Bool());

TEST_P(SleepDuringLockTest, EndsTheWaitOfALock) {
  base::test::TestFuture<alloy_site_settings_result_t> locked;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    locked.SetValue(result);
  })));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(locked.IsReady());
  alloy::SignalSleepForTesting();
  EXPECT_EQ(ALLOY_SETTINGS_IO, locked.Get());
  ExpectLockedWithoutTheStore();
}

TEST_P(SleepDuringLockTest, EndsTheWaitOfAQuit) {
  bool waits = false;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(FROM_HERE,
      base::BindLambdaForTesting([&] {
        waits = profile_->GetState() == ALLOY_PROFILE_TRANSITION &&
                shard_->capability().active();
        alloy::SignalSleepForTesting();
      }), base::Milliseconds(200));
  alloy::LockProfilesForBrowserClose();
  EXPECT_TRUE(waits);
  ExpectLockedWithoutTheStore();
}

// The sleep before must not shorten the lock after it.
TEST_F(SiteStoreLifecycleTest, SleepThatTheAppDoesNotLockForChangesNothing) {
  ASSERT_TRUE(alloy::SetSystemLockReasonsForTesting(profile_, 0));
  shard_ = OpenStore(a_);
  input_.reset();
  alloy::SignalSleepForTesting();
  tasks_.RunUntilIdle();
  EXPECT_EQ(ALLOY_PROFILE_UNLOCKED, profile_->GetState());
  EXPECT_EQ(FileStatus::kOk, Write(*shard_, "goes on"));
  base::test::TestFuture<alloy_site_settings_result_t> locked;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    locked.SetValue(result);
  })));
  // Longer than sleep would grant, counted from when the stores are asked to close.
  tasks_.RunUntilIdle();
  base::RunLoop later;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(FROM_HERE,
      later.QuitClosure(), base::Seconds(3));
  later.Run();
  EXPECT_FALSE(locked.IsReady());
  EXPECT_EQ(FileStatus::kOk, Write(*shard_, "saved in its own time"));
  shard_ = nullptr;
  EXPECT_EQ(ALLOY_SETTINGS_OK, locked.Get());
}

TEST_F(SiteStoreLifecycleTest, DroppedProfileStaysUnlockedUntilItsStoresHaveSaved) {
  shard_ = OpenStore(a_);
  std::thread release([&] { profile_ = nullptr; });
  release.join();
  input_.reset();
  tasks_.RunUntilIdle();
  EXPECT_EQ(FileStatus::kOk, Write(*shard_, "saved after the app let go"));
  shard_ = nullptr;
  stores_ = nullptr;
  prefs_.reset();
  store_.reset();
  tasks_.RunUntilIdle();
  const auto path = temp_.GetPath().AppendASCII("encrypted").AsUTF8Unsafe();
  std::thread reopen([&] {
    profile_ = AlloyOpenProfile(path);
    ASSERT_TRUE(profile_);
    EXPECT_TRUE(profile_->UnlockWithPassword("lifecycle-password"));
  });
  reopen.join();
  PrepareFilterInput(profile_, tasks_, &input_);
  ASSERT_TRUE(input_);
  stores_ = GetRecordStores(*input_);
  EXPECT_EQ(26u, StoredLength(*OpenStore(a_)));
}

// A site's store never lets go, and its deletion still waits for it when the
// profile has to close.
enum class Removal { kOne, kAll, kDecay };
class StuckDeletionTest : public SiteStoreLifecycleTest,
                          public testing::WithParamInterface<std::tuple<Removal, bool>> {
 private:
  const base::AutoReset<base::TimeDelta> silence_ =
      alloy::SetStoreSilenceForTesting(base::Seconds(2));
};
TEST_P(StuckDeletionTest, EndsWithTheLimitOfTheLock) {
  const auto [removal, quit] = GetParam();
  shard_ = OpenStore(a_);
  ASSERT_EQ(FileStatus::kOk, Write(*shard_, "deleted"));
  prefs_->SetString(kNativeSetting, "saved before the lock");
  std::vector<alloy_site_settings_result_t> replies;
  CefRefPtr<AlloyRecordDeletionCallback> reply =
      new DeletionReply([&](alloy_site_settings_result_t result) { replies.push_back(result); });
  if (removal == Removal::kOne) {
    ASSERT_TRUE(profile_->DeleteSiteRecord(a_.spec(), reply));
  } else if (removal == Removal::kAll) {
    ASSERT_TRUE(alloy::DeleteAllSiteRecordsForTesting(profile_, reply));
  } else {
    std::thread policy([&] { EXPECT_TRUE(profile_->SetDecaySettings(1, ALLOY_DECAY_SINCE_LAST_VISIT)); });
    policy.join();
  }
  ASSERT_TRUE(base::test::RunUntil([&] { return !shard_->capability().active(); }));
  tasks_.RunUntilIdle();
  EXPECT_TRUE(replies.empty());
  input_.reset();

  // Both end in the completion of the lock, which also calls OnLocked. That
  // handler needs a running CEF, so here only its neighbour is observed.
  base::test::TestFuture<alloy_site_settings_result_t> locked;
  if (quit) {
    alloy::LockProfilesForBrowserClose();
  } else {
    ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
      locked.SetValue(result);
    })));
    EXPECT_EQ(ALLOY_SETTINGS_IO, locked.Get());
  }
  tasks_.RunUntilIdle();
  EXPECT_EQ(ALLOY_PROFILE_LOCKED, profile_->GetState());
  EXPECT_TRUE(shard_->files().KeysClearedForTesting());
  EXPECT_EQ(FileStatus::kDenied, Write(*shard_, "late"));
  if (removal != Removal::kDecay)
    EXPECT_EQ(std::vector<alloy_site_settings_result_t>{ALLOY_SETTINGS_CANCELLED}, replies);

  shard_ = nullptr;
  stores_ = nullptr;
  prefs_.reset();
  store_.reset();
  bool unlocked = false;
  std::thread unlock([&] { unlocked = profile_->UnlockWithPassword("lifecycle-password"); });
  unlock.join();
  ASSERT_TRUE(unlocked);
  OpenProjection();
  EXPECT_EQ("saved before the lock", prefs_->GetString(kNativeSetting));
  PrepareFilterInput(profile_, tasks_, &input_);
  ASSERT_TRUE(input_);
  stores_ = GetRecordStores(*input_);
  EXPECT_EQ(std::nullopt, StoredLength(*OpenStore(a_)));
}
INSTANTIATE_TEST_SUITE_P(All, StuckDeletionTest,
    testing::Combine(testing::Values(Removal::kOne, Removal::kAll, Removal::kDecay), testing::Bool()));

TEST_F(SiteStoreLifecycleTest, DeletionIsAcknowledgedAfterTheSiteStoresAreClosed) {
  shard_ = OpenStore(a_);
  auto other = OpenStore(b_);
  ASSERT_EQ(FileStatus::kOk, Write(*shard_, "deleted"));
  bool deleted = false;
  ASSERT_TRUE(profile_->DeleteSiteRecord(a_.spec(), new DeletionReply(
      [&](alloy_site_settings_result_t result) {
        EXPECT_EQ(ALLOY_SETTINGS_OK, result); deleted = true;
      })));
  tasks_.RunUntilIdle();
  EXPECT_FALSE(deleted);
  EXPECT_EQ(FileStatus::kDenied, Write(*shard_, "late"));
  EXPECT_EQ(FileStatus::kOk, Write(*other, "other site"));
  shard_ = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_TRUE(deleted);
  EXPECT_EQ(std::nullopt, StoredLength(*OpenStore(a_)));
  EXPECT_EQ(10u, StoredLength(*other));
}

TEST_F(SiteStoreLifecycleTest, TwoSitesDeletedInARowAreBothGone) {
  shard_ = OpenStore(a_);
  auto other = OpenStore(b_);
  ASSERT_EQ(FileStatus::kOk, Write(*shard_, "first"));
  ASSERT_EQ(FileStatus::kOk, Write(*other, "second"));
  std::vector<alloy_site_settings_result_t> replies;
  for (const auto& site : {a_, b_})
    ASSERT_TRUE(profile_->DeleteSiteRecord(site.spec(), new DeletionReply(
        [&](alloy_site_settings_result_t result) { replies.push_back(result); })));
  shard_ = nullptr;
  other = nullptr;
  tasks_.RunUntilIdle();
  EXPECT_EQ((std::vector{ALLOY_SETTINGS_OK, ALLOY_SETTINGS_OK}), replies);
  EXPECT_EQ(std::nullopt, StoredLength(*OpenStore(a_)));
  EXPECT_EQ(std::nullopt, StoredLength(*OpenStore(b_)));
}

// Damage closes the files at once, on whichever sequence finds it. The pages end
// later, and until then a navigation can ask for a service for the first time.
TEST_F(ProfileSettingsLifecycleTest, FilesClosedByDamageLeaveThePagesTheirServices) {
  ConstructionCount late_count, ref_count, simple_count;
  CountedBrowserFactory late("AlloyDamagedLateCreation", &late_count);
  CountedRefFactory ref(&ref_count);
  CountedSimpleFactory simple(&simple_count);
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  native->GetProfileKey()->SetServiceCreationGate(input->service_creation_gate());
  bool retired = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] {
    // The order of a lock: no navigation can commit any more when a context ends.
    EXPECT_FALSE(alloy::ProfileNavigationAllowed(*input));
    native.reset(); input.reset(); retired = true;
  }));
  input->ConstructionFinished();
  base::FileEnumerator stored(temp_.GetPath(), true, base::FileEnumerator::FILES);
  for (auto file = stored.Next(); !file.empty(); file = stored.Next()) {
    auto bytes = base::ReadFileToBytes(file); ASSERT_TRUE(bytes);
    for (auto& byte : *bytes) byte ^= 1;
    ASSERT_TRUE(base::WriteFile(file, *bytes));
  }
  base::WaitableEvent tried;
  prefs_->SetString(kNativeSetting, "never-published");
  store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { tried.Signal(); }));
  ASSERT_TRUE(tried.TimedWait(base::Seconds(5)));  // Browser UI has not heard of it yet.
  ASSERT_TRUE(store_->ReadOnly());
  EXPECT_TRUE(input->admitted());
  EXPECT_TRUE(late.Get(native.get()));
  EXPECT_TRUE(ref.Get(native.get()));
  EXPECT_TRUE(simple.Get(native->GetProfileKey()));
  // What such a service opens is refused, and nothing takes its place.
  const GURL site("https://late.test/");
  const auto origin = url::Origin::Create(site);
  EXPECT_FALSE(SiteProfileManagedOrigin(*input, origin));
  EXPECT_FALSE(ProfileFilterPreferences::Get(*native));
  EXPECT_FALSE(ProfileFilterPreferences::EnsureTransient(*native));
  EXPECT_TRUE(input->prefs()->ReadOnly());
  base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
  auto stores = GetRecordStores(*input); ASSERT_TRUE(stores);
  stores->Open(site, origin, StorePurpose::kCookies, RecordStores::Admission::kCreate,
               base::DoNothing(), opened.GetCallback());
  EXPECT_FALSE(retired);
  tasks_.RunUntilIdle();
  ASSERT_TRUE(opened.IsReady());
  EXPECT_NE(FileStatus::kOk, opened.Get<0>()); EXPECT_FALSE(opened.Get<1>());
  EXPECT_TRUE(retired); EXPECT_NE(ALLOY_PROFILE_UNLOCKED, profile_->GetState());
  EXPECT_EQ(1, late_count.destroyed); EXPECT_EQ(1, simple_count.destroyed);
  base::FileEnumerator left(temp_.GetPath(), false,
                            base::FileEnumerator::FILES | base::FileEnumerator::DIRECTORIES);
  EXPECT_EQ("encrypted", left.Next().BaseName().value()); EXPECT_TRUE(left.Next().empty());
}

// The background cleanup, or a store that only gets refusals afterwards, has nobody
// to tell. A page that asks for nothing more must not stay open for ever.
TEST_F(ProfileSettingsLifecycleTest, DamageThatItsFinderReportsToNobodyEndsTheProfile) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  bool retired = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] {
    EXPECT_FALSE(alloy::ProfileNavigationAllowed(*input));
    native.reset(); input.reset(); retired = true;
  }));
  input->ConstructionFinished();
  const GURL site("https://quiet.test/");
  base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
  GetRecordStores(*input)->Open(site, url::Origin::Create(site), StorePurpose::kCookies,
      RecordStores::Admission::kCreate, base::DoNothing(), opened.GetCallback());
  tasks_.RunUntilIdle(); ASSERT_TRUE(opened.IsReady());
  auto [status, shard] = opened.Take();
  ASSERT_EQ(FileStatus::kOk, status);
  ASSERT_EQ(FileStatus::kOk, shard->files().CreateDirectory(shard->capability(), StorePurpose::kCookies, "d"));
  shard->files().SetFaultForTesting([](PublishFence, const base::FilePath&) { return FileStatus::kIo; });
  ASSERT_NE(FileStatus::kOk, shard->files().Sync());
  ASSERT_FALSE(shard->files().unlocked());
  shard.reset();
  EXPECT_FALSE(retired);
  tasks_.RunUntilIdle();
  EXPECT_TRUE(retired); EXPECT_NE(ALLOY_PROFILE_UNLOCKED, profile_->GetState());
}

// Damage of one site costs that site. It is refused until its record is deleted, the
// others go on, and a lock has nothing to complain about.
TEST_F(ProfileSettingsLifecycleTest, DamageOfASiteRefusesItUntilItIsDeleted) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  bool retired = false;
  input->SetTeardownHandler(base::BindLambdaForTesting([&] { native.reset(); input.reset(); retired = true; }));
  input->ConstructionFinished();
  const GURL damaged("https://www.damaged.test/"), whole("https://whole.test/");
  const auto open = [&](const GURL& site) {
    base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
    GetRecordStores(*input)->Open(site, url::Origin::Create(site), StorePurpose::kCookies,
        RecordStores::Admission::kCreate, base::DoNothing(), opened.GetCallback());
    tasks_.RunUntilIdle(); EXPECT_TRUE(opened.IsReady());
    return opened.Take();
  };
  auto [status, shard] = open(damaged); ASSERT_EQ(FileStatus::kOk, status);
  auto [other_status, other] = open(whole); ASSERT_EQ(FileStatus::kOk, other_status);
  EXPECT_TRUE(input->refused_sites().empty());
  shard->ReportError(FileStatus::kIntegrity);
  EXPECT_FALSE(shard->capability().active());
  shard.reset();
  tasks_.RunUntilIdle();
  EXPECT_EQ(std::vector<std::string>{"damaged.test"}, input->refused_sites());
  EXPECT_TRUE(input->RefusesSite(url::Origin::Create(damaged)));
  EXPECT_FALSE(input->RefusesSite(url::Origin::Create(whole)));
  EXPECT_FALSE(retired); EXPECT_TRUE(input->admitted()); EXPECT_TRUE(input->navigation_open());
  EXPECT_EQ(ALLOY_PROFILE_UNLOCKED, profile_->GetState());
  EXPECT_TRUE(other->capability().active());
  EXPECT_EQ(FileStatus::kIntegrity, std::get<0>(open(damaged)));
  // Another deletion does not admit it.
  bool deleted = false;
  ASSERT_TRUE(profile_->DeleteSiteRecord("https://unrelated.test/", new DeletionReply(
      [&](alloy_site_settings_result_t) { deleted = true; })));
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted);
  EXPECT_EQ(std::vector<std::string>{"damaged.test"}, input->refused_sites());
  deleted = false;
  ASSERT_TRUE(profile_->DeleteSiteRecord(damaged.spec(), new DeletionReply(
      [&](alloy_site_settings_result_t result) {
        EXPECT_EQ(ALLOY_SETTINGS_OK, result);
        // Whoever hears that it is gone can open it at once.
        EXPECT_TRUE(input->refused_sites().empty());
        deleted = true;
      })));
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted);
  EXPECT_EQ(FileStatus::kOk, std::get<0>(open(damaged)));
  EXPECT_TRUE(other->capability().active());
  other.reset();
  bool locked = false;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); locked = true;
  })));
  ASSERT_TRUE(base::test::RunUntil([&] { return locked; }));
  EXPECT_TRUE(retired);
}

// From the moment on which a request to the deleted site is admitted, what it stores is kept.
TEST_F(ProfileSettingsLifecycleTest, ACookieOfADeletedSiteIsKeptOnceTheSiteIsAdmitted) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  input->SetTeardownHandler(base::BindLambdaForTesting([&] { native.reset(); input.reset(); }));
  input->ConstructionFinished();
  const GURL site("https://www.damaged.test/");
  mojo::Remote<network::mojom::AlloyCookieStore> pipe(GetRecordCookieStore(*input)->Bind());
  base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
  GetRecordStores(*input)->Open(site, url::Origin::Create(site), StorePurpose::kDomStorage,
      RecordStores::Admission::kCreate, base::DoNothing(), opened.GetCallback());
  tasks_.RunUntilIdle(); ASSERT_TRUE(opened.IsReady());
  auto [status, shard] = opened.Take(); ASSERT_EQ(FileStatus::kOk, status);
  auto& files = shard->files();
  shard->ReportError(FileStatus::kIntegrity);
  shard.reset(); tasks_.RunUntilIdle();
  ASSERT_EQ(std::vector<std::string>{"damaged.test"}, input->refused_sites());
  bool deleted = false;
  std::optional<FileStatus> record_when_admitted;
  // Between any two tasks of browser UI, and when the deletion is answered.
  base::RepeatingClosure look = base::BindLambdaForTesting([&] {
    if (!record_when_admitted && input->refused_sites().empty()) {
      // kBusy as long as the old record stands in the way of a new one.
      RecordInfo record;
      record_when_admitted = files.ResolveRecord(site, url::Origin::Create(site), false, &record);
      const auto now = base::Time::Now();
      pipe->Add(*net::CanonicalCookie::CreateSanitizedCookie(site, "login", "new", "", "/", now,
          now + base::Days(30), now, /*secure=*/true, /*http_only=*/true, net::CookieSameSite::NO_RESTRICTION,
          net::COOKIE_PRIORITY_HIGH, std::nullopt, /*status=*/nullptr));
    }
    if (!deleted) base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, look);
  });
  ASSERT_TRUE(profile_->DeleteSiteRecord(site.spec(), new DeletionReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result);
    deleted = true;
    look.Run();
  })));
  look.Run();
  ASSERT_TRUE(base::test::RunUntil([&] { return deleted; }));
  EXPECT_EQ(FileStatus::kNotFound, record_when_admitted);
  base::test::TestFuture<void> flushed;
  pipe->Flush(flushed.GetCallback()); ASSERT_TRUE(flushed.Wait());
  // The next network process loads what is stored.
  pipe.reset(); pipe.Bind(GetRecordCookieStore(*input)->Bind());
  base::test::TestFuture<const std::vector<net::CanonicalCookie>&> loaded;
  pipe->LoadForKey("damaged.test", loaded.GetCallback());
  ASSERT_EQ(1u, loaded.Get().size());
  EXPECT_EQ("new", loaded.Get()[0].Value());
  pipe.reset();
  bool locked = false;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); locked = true;
  })));
  ASSERT_TRUE(base::test::RunUntil([&] { return locked; }));
}

// The same for sites without a registrable domain, each beside a neighbour whose name is
// almost its own. Every step with the name of a site has to bear them.
TEST_F(ProfileSettingsLifecycleTest, DamageOfAnAddressOrAPlainHostRefusesExactlyThat) {
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  input->SetTeardownHandler(base::BindLambdaForTesting([&] { native.reset(); input.reset(); }));
  input->ConstructionFinished();
  std::vector<std::string> refused;
  for (const auto& [site, neighbour] : std::initializer_list<std::pair<const char*, const char*>>{
           {"http://127.0.0.1:81/", "http://127.0.0.11:81/"}, {"https://192.168.1.10/", "https://192.168.1.1/"},
           {"http://[::1]/", "http://[::11]/"}, {"http://localhost:81/", "http://localhost.test/"},
           {"http://intranet/", "http://intranet2/"}}) {
    SCOPED_TRACE(site);
    std::vector<scoped_refptr<RecordShard>> shards;
    for (const char* url : {site, neighbour}) {
      base::test::TestFuture<FileStatus, scoped_refptr<RecordShard>> opened;
      GetRecordStores(*input)->Open(GURL(url), url::Origin::Create(GURL(url)), StorePurpose::kCookies,
          RecordStores::Admission::kCreate, base::DoNothing(), opened.GetCallback());
      tasks_.RunUntilIdle(); ASSERT_TRUE(opened.IsReady());
      auto [status, shard] = opened.Take();
      ASSERT_EQ(FileStatus::kOk, status);
      shards.push_back(std::move(shard));
    }
    shards[0]->ReportError(FileStatus::kIntegrity);
    tasks_.RunUntilIdle();
    EXPECT_TRUE(input->RefusesSite(url::Origin::Create(GURL(site))));
    EXPECT_FALSE(input->RefusesSite(url::Origin::Create(GURL(neighbour))));
    EXPECT_TRUE(shards[1]->capability().active());
    refused.push_back(RecordDomainForPrincipal(GURL(site), url::Origin::Create(GURL(site))));
  }
  std::ranges::sort(refused);
  EXPECT_EQ(refused, input->refused_sites());
  EXPECT_EQ(ALLOY_PROFILE_UNLOCKED, profile_->GetState());
  bool locked = false;
  ASSERT_TRUE(profile_->LockAsync(new LockReply([&](alloy_site_settings_result_t result) {
    EXPECT_EQ(ALLOY_SETTINGS_OK, result); locked = true;
  })));
  ASSERT_TRUE(base::test::RunUntil([&] { return locked; }));
}

// The key of a deleted site is gone before browser UI hears of it.
TEST_F(ProfileSettingsLifecycleTest, DeletingOneSiteNeverTakesServicesFromThePagesOfOthers) {
  const GURL site("https://deleted.test/");
  bool listed = false, deleted = false;
  store_->SetFirstPartyEmbedsAsync(site, {GURL("https://other.test/")}, base::BindLambdaForTesting(
      [&](FileStatus status) { EXPECT_EQ(FileStatus::kOk, status); listed = true; }));
  tasks_.RunUntilIdle(); ASSERT_TRUE(listed);
  ConstructionCount count;
  CountedBrowserFactory late("AlloyDeletionLateCreation", &count);
  std::unique_ptr<NativeProfileConfiguration> input;
  PrepareFilterInput(profile_, tasks_, &input); ASSERT_TRUE(input); ASSERT_TRUE(input->BeginConstruction());
  auto native = std::make_unique<TestingProfile>(); input->Attach(*native);
  input->SetTeardownHandler(base::DoNothing()); input->ConstructionFinished();
  store_->DeleteSiteWithTeardownAsync(site, base::BindOnce([](SitePrefStore::Completion done) {
    std::move(done).Run(FileStatus::kOk);
  }), base::BindLambdaForTesting([&](FileStatus status, RecordDeletion) {
    EXPECT_EQ(FileStatus::kOk, status); deleted = true;
  }));
  base::WaitableEvent key_gone;
  store_->CommitPendingWrite({}, base::BindLambdaForTesting([&] { key_gone.Signal(); }));
  ASSERT_TRUE(key_gone.TimedWait(base::Seconds(5))); ASSERT_FALSE(deleted);
  EXPECT_TRUE(input->admitted()); EXPECT_TRUE(late.Get(native.get()));
  tasks_.RunUntilIdle(); EXPECT_TRUE(deleted); EXPECT_TRUE(input->admitted());
  native.reset(); input.reset(); tasks_.RunUntilIdle();
}
}  // namespace
}  // namespace alloy::site_records
