// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/profile_filter_storage.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/test/bind.h"
#include "base/test/test_future.h"
#include "brave/components/brave_shields/core/browser/ad_block_engine.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/origin.h"
namespace alloy::site_records {
namespace {
using Cache=brave_shields::AdBlockDATCacheManager;
using Epoch=brave_shields::AdBlockLoadEpoch;
class AdBlockSnapshotTest:public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();adblock::set_domain_resolver();
    ASSERT_TRUE(temp.CreateUniqueTempDir());ObjectId key{};key.fill(0x91);
    ASSERT_EQ(FileStatus::kOk,RecordFileSystem::Create(temp.GetPath().AppendASCII("profile"),SecretKey(key),{},&files));
    Open();
  }
  void Open(){
    ASSERT_EQ(FileStatus::kOk,ProfileFilterStorage::Create(files,files->ProfileCapability(StorePurpose::kProfileCustomFilters),&storage));
    cache=std::make_unique<Cache>(MakeProfileFilterDATBackend(storage,base::SequencedTaskRunner::GetCurrentDefault(),
        base::BindLambdaForTesting([&](FileStatus s){errors.push_back(s);})));}
  std::string Identity(char configuration='a',char sources='b'){return std::string(32,configuration)+std::string(32,sources);}
  DATFileDataBuffer DAT(){
    brave_shields::AdBlockEngine engine(false);auto resources=adblock::new_empty_resource_storage();
    std::string text="||snapshot-private.invalid^$important";DATFileDataBuffer bytes(text.begin(),text.end());
    EXPECT_TRUE(engine.Load(false,bytes,*resources));return engine.Serialize();}
  std::optional<DATFileDataBuffer> Read(bool primary,const std::string& identity){
    base::test::TestFuture<std::optional<DATFileDataBuffer>> done;cache->ReadSnapshot(primary,identity,done.GetCallback());
    task_environment()->RunUntilIdle();if(!done.IsReady()){ADD_FAILURE();return {}; }return done.Take();}
  void TearDown() override {task_environment()->RunUntilIdle();cache.reset();storage.reset();files.reset();ChromeRenderViewHostTestHarness::TearDown();}
  base::ScopedTempDir temp;std::shared_ptr<RecordFileSystem> files;std::shared_ptr<ProfileFilterStorage> storage;
  std::unique_ptr<Cache> cache;std::vector<FileStatus> errors;
};
TEST_F(AdBlockSnapshotTest, ColdQualifiedCacheReusesOnlyMatchingConfigurationSourceAndEngineRole){
  auto dat=DAT();cache->WriteSnapshot(false,Identity(),dat,std::make_shared<Epoch>());task_environment()->RunUntilIdle();
  cache.reset();storage.reset();ASSERT_EQ(FileStatus::kOk,files->Lock());files.reset();ObjectId key{};key.fill(0x91);
  ASSERT_EQ(FileStatus::kOk,RecordFileSystem::Open(temp.GetPath().AppendASCII("profile"),SecretKey(key),&files));Open();
  EXPECT_FALSE(Read(false,Identity('x','b')));EXPECT_FALSE(Read(false,Identity('a','x')));EXPECT_FALSE(Read(true,Identity()));
  auto restored=Read(false,Identity());ASSERT_TRUE(restored);EXPECT_EQ(dat,*restored);
  brave_shields::AdBlockEngine native(false);auto resources=adblock::new_empty_resource_storage();ASSERT_TRUE(native.Load(true,*restored,*resources));
  EXPECT_TRUE(native.ShouldStartRequest(GURL("https://snapshot-private.invalid/image.png"),brave_shields::AdBlockRequestType::kImage,
      url::Origin::Create(GURL("https://page.invalid")),"GET",false,false,false).matched);
  EXPECT_FALSE(native.ShouldStartRequest(GURL("https://unrelated.invalid/image.png"),brave_shields::AdBlockRequestType::kImage,
      url::Origin::Create(GURL("https://page.invalid")),"GET",false,false,false).matched);EXPECT_TRUE(errors.empty());
}
TEST_F(AdBlockSnapshotTest, UnqualifiedBytesCannotEnterQualifiedReadAndDropPreservesConfiguration){
  ASSERT_EQ(FileStatus::kOk,storage->Write("dat-additional",DAT()));EXPECT_FALSE(Read(false,Identity()));
  const DATFileDataBuffer configuration{1,2,3};ASSERT_EQ(FileStatus::kOk,storage->Write("configuration",configuration));
  cache->WriteSnapshot(false,Identity(),DAT(),std::make_shared<Epoch>());task_environment()->RunUntilIdle();ASSERT_TRUE(Read(false,Identity()));
  cache->DropDATCache();task_environment()->RunUntilIdle();EXPECT_FALSE(Read(false,Identity()));
  DATFileDataBuffer bytes;ASSERT_EQ(FileStatus::kOk,storage->Read("configuration",&bytes));EXPECT_EQ(DATFileDataBuffer({1,2,3}),bytes);EXPECT_TRUE(errors.empty());
}
TEST_F(AdBlockSnapshotTest, RevokedQueuedSnapshotNeverRepliesWithCacheMissOrPublishes){
  bool replied=false;cache->WriteSnapshot(false,Identity(),DAT(),std::make_shared<Epoch>());
  cache->ReadSnapshot(false,Identity(),base::BindLambdaForTesting([&](std::optional<DATFileDataBuffer>){replied=true;}));
  ASSERT_EQ(FileStatus::kOk,files->Lock());task_environment()->RunUntilIdle();EXPECT_FALSE(replied);
  ASSERT_EQ(2u,errors.size());EXPECT_EQ(FileStatus::kDenied,errors[0]);EXPECT_EQ(FileStatus::kDenied,errors[1]);
}
TEST_F(AdBlockSnapshotTest, MalformedAuthenticatedEnvelopeIsAnErrorNotIdentityMismatch){
  const DATFileDataBuffer malformed{1,2,3};ASSERT_EQ(FileStatus::kOk,storage->Write("dat-snapshot-additional",malformed));bool replied=false;
  cache->ReadSnapshot(false,Identity(),base::BindLambdaForTesting([&](std::optional<DATFileDataBuffer>){replied=true;}));
  task_environment()->RunUntilIdle();EXPECT_FALSE(replied);ASSERT_EQ(1u,errors.size());EXPECT_EQ(FileStatus::kIntegrity,errors[0]);
}
TEST_F(AdBlockSnapshotTest, NativeParserFingerprintIncludesBytesPermissionsDebugAndFraming){
  auto fingerprint=[](bool debug,const std::vector<DATFileDataBuffer>& streams,uint8_t permissions){
    auto set=adblock::new_filter_set(debug);for(auto& bytes:streams)set->add_filter_list_with_permissions(bytes,permissions);
    auto bytes=set->source_identity();return std::string(reinterpret_cast<const char*>(bytes.data()),bytes.size());};
  DATFileDataBuffer a{'a'},b{'b'},ab{'a','b'};
  EXPECT_EQ(fingerprint(false,{a,b},0),fingerprint(false,{a,b},0));
  EXPECT_NE(fingerprint(false,{a,b},0),fingerprint(false,{ab},0));
  EXPECT_NE(fingerprint(false,{a},0),fingerprint(false,{b},0));
  EXPECT_NE(fingerprint(false,{a},0),fingerprint(false,{a},255));
  EXPECT_NE(fingerprint(false,{a},0),fingerprint(true,{a},0));
}
TEST(AdBlockSnapshotFormatTest, OnlyTheSameIdentityUnpacks) {
  const std::string identity(brave_shields::kSnapshotIdentitySize, 'i');
  const DATFileDataBuffer payload{1, 2, 3};
  const auto packed = brave_shields::PackSnapshot(identity, payload);
  // Encrypted profiles have such files already: this format never changes.
  const std::string text = "AlloyDATSnapshot1" + identity + "\x01\x02\x03";
  EXPECT_EQ(DATFileDataBuffer(text.begin(), text.end()), packed);
  const auto same = brave_shields::UnpackSnapshot(packed, identity);
  ASSERT_TRUE(same.has_value());
  EXPECT_EQ(payload, DATFileDataBuffer(same->begin(), same->end()));
  auto other = identity;
  other.back() = 'x';
  EXPECT_EQ(brave_shields::SnapshotMismatch::kOtherIdentity,
            brave_shields::UnpackSnapshot(packed, other).error());
  auto foreign = packed;
  foreign[0] ^= 1;
  EXPECT_EQ(brave_shields::SnapshotMismatch::kMalformed,
            brave_shields::UnpackSnapshot(foreign, identity).error());
  EXPECT_EQ(brave_shields::SnapshotMismatch::kMalformed,
            brave_shields::UnpackSnapshot(
                base::span(packed).first(packed.size() - payload.size() - 1), identity).error());
}
TEST(AdBlockSnapshotFormatTest, EveryDifferenceInAFileIsAMiss) {
  const std::string identity(brave_shields::kSnapshotIdentitySize, 'i');
  const DATFileDataBuffer dat{1, 2, 3, 4, 5};
  const auto file = brave_shields::PackSnapshotFile(identity, dat);
  EXPECT_EQ(dat, brave_shields::UnpackSnapshotFile(file, identity));
  for (size_t size = 0; size < file.size(); ++size) {
    EXPECT_FALSE(brave_shields::UnpackSnapshotFile(base::span(file).first(size), identity)) << size;
  }
  for (size_t place = 0; place < file.size(); ++place) {
    auto changed = file;
    changed[place] ^= 1;
    EXPECT_FALSE(brave_shields::UnpackSnapshotFile(changed, identity)) << place;
  }
  auto longer = file;
  longer.push_back(0);
  EXPECT_FALSE(brave_shields::UnpackSnapshotFile(longer, identity));
}
// A profile without a password keeps its compiled engines in plain files.
class AdBlockSnapshotFileTest : public ChromeRenderViewHostTestHarness {
 protected:
  void SetUp() override {
    ChromeRenderViewHostTestHarness::SetUp();
    ASSERT_TRUE(profile_.CreateUniqueTempDir());
    cache_ = std::make_unique<Cache>(profile_.GetPath());
  }
  void TearDown() override {
    cache_.reset();
    ChromeRenderViewHostTestHarness::TearDown();
  }
  base::FilePath File(const char* name) { return profile_.GetPath().AppendASCII("adblock_cache").AppendASCII(name); }
  void Write(bool primary, DATFileDataBuffer dat, std::shared_ptr<Epoch> epoch = std::make_shared<Epoch>()) {
    EXPECT_TRUE(cache_->WriteSnapshot(primary, identity_, std::move(dat), std::move(epoch)));
    task_environment()->RunUntilIdle();
  }
  // A miss is an answer, too.
  std::optional<DATFileDataBuffer> Read(bool primary, const std::string& identity) {
    base::test::TestFuture<std::optional<DATFileDataBuffer>> done;
    EXPECT_TRUE(cache_->ReadSnapshot(primary, identity, done.GetCallback()));
    EXPECT_FALSE(done.IsReady());
    return done.Take();
  }
  const std::string identity_ = std::string(brave_shields::kSnapshotIdentitySize, 'i');
  const DATFileDataBuffer dat_{1, 2, 3, 4, 5};
  base::ScopedTempDir profile_;
  std::unique_ptr<Cache> cache_;
};
TEST_F(AdBlockSnapshotFileTest, EachEngineFindsOnlyWhatFitsItsLists) {
  EXPECT_FALSE(Read(true, identity_));
  Write(true, dat_);
  EXPECT_EQ(dat_, Read(true, identity_));
  EXPECT_FALSE(Read(false, identity_));
  EXPECT_FALSE(Read(true, std::string(brave_shields::kSnapshotIdentitySize, 'x')));
  cache_ = std::make_unique<Cache>(profile_.GetPath());
  EXPECT_EQ(dat_, Read(true, identity_));
  EXPECT_TRUE(cache_->DropDATCache());
  EXPECT_FALSE(Read(true, identity_));
}
TEST_F(AdBlockSnapshotFileTest, ADamagedFileIsWrittenAnew) {
  Write(false, dat_);
  const auto file = File("engine1.snapshot");
  const auto good = base::ReadFileToBytes(file);
  ASSERT_TRUE(good);
  auto flipped = *good;
  flipped.back() ^= 1;
  for (const auto& bad : {flipped, DATFileDataBuffer(good->begin(), good->end() - 1), DATFileDataBuffer()}) {
    ASSERT_TRUE(base::WriteFile(file, bad));
    EXPECT_FALSE(Read(false, identity_));
    Write(false, dat_);
    EXPECT_EQ(good, base::ReadFileToBytes(file));
  }
}
TEST_F(AdBlockSnapshotFileTest, AFolderThatCannotBeMadeIsAMiss) {
  ASSERT_TRUE(base::WriteFile(profile_.GetPath().AppendASCII("adblock_cache"), "in the way"));
  Write(true, dat_);
  EXPECT_FALSE(Read(true, identity_));
}
TEST_F(AdBlockSnapshotFileTest, ARevokedLoadWritesNothing) {
  auto epoch = std::make_shared<Epoch>();
  epoch->Revoke();
  Write(true, dat_, epoch);
  EXPECT_FALSE(base::PathExists(File("engine0.snapshot")));
}
// Alloy up to 0.3.5 would load it without a look at the lists, and then no page.
TEST_F(AdBlockSnapshotFileTest, TheOldCacheOfAnEngineGoesWithEachReadAndWrite) {
  const auto old = [&] {
    EXPECT_TRUE(base::CreateDirectory(File("engine0.dat").DirName()));
    EXPECT_TRUE(base::WriteFile(File("engine0.dat"), "old") && base::WriteFile(File("engine1.dat"), "old"));
  };
  old();
  Write(true, dat_);
  EXPECT_FALSE(base::PathExists(File("engine0.dat")));
  EXPECT_TRUE(base::PathExists(File("engine1.dat")));
  old();
  EXPECT_EQ(dat_, Read(true, identity_));
  EXPECT_FALSE(base::PathExists(File("engine0.dat")));
  EXPECT_FALSE(Read(false, identity_));
  EXPECT_FALSE(base::PathExists(File("engine1.dat")));
}
}
}
