// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/site_records/profile_filter_storage.h"
#include <algorithm>
#include <array>
#include <optional>
#include <set>

#include "base/base64.h"
#include "base/callback_list.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/bind.h"
#include "base/test/scoped_feature_list.h"
#include "base/test/test_future.h"
#include "brave/components/brave_shields/content/browser/ad_block_engine.h"
#include "brave/components/brave_shields/content/browser/ad_block_engine_wrapper.h"
#include "brave/components/brave_shields/core/browser/ad_block_custom_resource_provider.h"
#include "brave/components/brave_shields/core/browser/ad_block_filters_provider_manager.h"
#include "brave/components/brave_shields/core/common/features.h"
#include "chrome/test/base/chrome_render_view_host_test_harness.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/origin.h"
namespace alloy::site_records {
namespace {
using Manager=brave_shields::AdBlockFiltersProviderManager;
using Epoch=brave_shields::AdBlockLoadEpoch;
using Wrapper=brave_shields::AdBlockEngineWrapper;
using Resources=brave_shields::AdBlockCustomResourceProvider;
class HeldSource:public brave_shields::AdBlockFiltersProvider {
 public:
  explicit HeldSource(Manager* manager,std::string rules={},std::string kind="HeldSource")
      :AdBlockFiltersProvider(false,manager),rules_(std::move(rules)),kind_(std::move(kind)) {}
  void LoadFilterSet(Manager::Loaded done) override {pending.push_back(std::move(done));}
  std::string GetNameForDebugging() override {return kind_;}
  void Answer() {
    ASSERT_EQ(1u,pending.size());auto done=std::move(pending[0]);pending.clear();
    std::move(done).Run(base::BindOnce([](std::string rules,rust::Box<adblock::FilterSet>* set) {
      (*set)->add_filter_list(DATFileDataBuffer(rules.begin(),rules.end()));
    },rules_));
  }
  std::vector<Manager::Loaded> pending;
 private:
  const std::string rules_,kind_;
};
class PublicResources:public brave_shields::AdBlockResourceProvider {
 public:
  void LoadResources(base::OnceCallback<void(brave_shields::AdblockResourceStorageBox)> done) override {
    std::move(done).Run(adblock::new_empty_resource_storage());
  }
  void Changed(){NotifyResourcesLoaded(adblock::new_empty_resource_storage());}
};
base::Value ResourceList(const char* name) {
  base::DictValue value;value.Set("name",name);value.Set("content","YWxlcnQoMSk7");
  base::DictValue kind;kind.Set("mime","application/javascript");value.Set("kind",std::move(kind));
  base::ListValue list;list.Append(std::move(value));return base::Value(std::move(list));
}
std::unique_ptr<rust::Box<adblock::FilterSet>> Filters(const std::string& text) {
  auto filters=std::make_unique<rust::Box<adblock::FilterSet>>(adblock::new_filter_set(false));
  DATFileDataBuffer bytes(text.begin(),text.end());(*filters)->add_filter_list_with_permissions(bytes,UINT8_MAX);return filters;
}
bool Blocked(Wrapper& wrapper,const char* host) {
  return wrapper.ShouldStartRequest(GURL(std::string("https://")+host+"/image.png"),
      blink::mojom::ResourceType::kImage,url::Origin::Create(GURL("https://page.invalid")),
      "GET",true,false,false,false).matched;
}
class AdBlockGenerationTest:public ChromeRenderViewHostTestHarness {
 protected:
  // The identity of what the manager hands on, if the sources answer in this order.
  std::string IdentityOf(Manager& manager,const std::vector<HeldSource*>& answers) {
    base::test::TestFuture<Manager::Parse> result;manager.LoadFilterSetForEngine(false,result.GetCallback());
    task_environment()->RunUntilIdle();
    for(auto* source:answers){EXPECT_FALSE(result.IsReady());source->Answer();}
    if(!result.IsReady()){ADD_FAILURE();return {};}
    auto set=adblock::new_filter_set(false);result.Take().Run(&set);
    const auto bytes=set->source_identity();
    return std::string(reinterpret_cast<const char*>(bytes.data()),bytes.size());
  }
};
TEST_F(AdBlockGenerationTest, PendingAggregateReleasesPrivateContributionBeforeHeldPublicSourceReturns) {
  Manager manager;HeldSource fast(&manager),slow(&manager);
  base::test::TestFuture<Manager::Parse> result;manager.LoadFilterSetForEngine(false,result.GetCallback());
  task_environment()->RunUntilIdle();ASSERT_EQ(1u,fast.pending.size());ASSERT_EQ(1u,slow.pending.size());
  auto private_payload=std::make_shared<std::string>("private compile payload");std::weak_ptr<std::string> released=private_payload;
  std::move(fast.pending[0]).Run(base::BindOnce([](std::shared_ptr<std::string>,rust::Box<adblock::FilterSet>*){},private_payload));
  private_payload.reset();EXPECT_FALSE(released.expired());
  manager.OnChanged(false);EXPECT_TRUE(released.expired());
  std::move(slow.pending[0]).Run(base::DoNothing());EXPECT_FALSE(result.IsReady());
}
TEST_F(AdBlockGenerationTest, TheOrderOfAnswersAndAddressesDoesNotChangeTheIdentity) {
  std::set<std::string> identities;
  std::array<size_t,4> addresses{0,1,2,3};
  do {
    Manager manager;std::array<std::optional<HeldSource>,4> memory;std::vector<HeldSource*> sources;
    for(size_t number=0;number<memory.size();++number)
      sources.push_back(&memory[addresses[number]].emplace(&manager,"||list"+base::NumberToString(number)+".invalid^"));
    std::array<size_t,4> answers{0,1,2,3};
    do {
      identities.insert(IdentityOf(manager,{sources[answers[0]],sources[answers[1]],sources[answers[2]],sources[answers[3]]}));
    } while(std::ranges::next_permutation(answers).found);
  } while(std::ranges::next_permutation(addresses).found);
  EXPECT_EQ(1u,identities.size());
}
// Subscriptions wait for the profile and the bundled lists for the catalog, so either can be first.
TEST_F(AdBlockGenerationTest, TheKindThatArrivesFirstDoesNotChangeTheIdentity) {
  const auto start=[&](bool subscriptions_first) {
    Manager manager;std::optional<HeldSource> bundled[2],subscribed[2];
    const auto add=[&](std::optional<HeldSource>* sources,const char* kind) {
      for(int number:{0,1})sources[number].emplace(&manager,"||"+std::string(kind)+base::NumberToString(number)+".invalid^",kind);
    };
    if(subscriptions_first)add(subscribed,"subscribed");
    add(bundled,"bundled");
    if(!subscriptions_first)add(subscribed,"subscribed");
    return IdentityOf(manager,{&*subscribed[1],&*bundled[1],&*subscribed[0],&*bundled[0]});
  };
  EXPECT_EQ(start(true),start(false));
}
TEST_F(AdBlockGenerationTest, AProviderThatComesBackIsTheLastOfItsKind) {
  Manager manager;HeldSource later(&manager,"||later.invalid^","b");
  std::optional<HeldSource> first(std::in_place,&manager,"||first.invalid^","a");HeldSource second(&manager,"||second.invalid^","a");
  const auto before=IdentityOf(manager,{&later,&second,&*first});
  // Its answer is on the way when it goes: that load is over, and nobody waits for it.
  base::test::TestFuture<Manager::Parse> lost;manager.LoadFilterSetForEngine(false,lost.GetCallback());task_environment()->RunUntilIdle();
  auto late=std::move(first->pending[0]);first.reset();
  later.Answer();second.Answer();std::move(late).Run(base::DoNothing());EXPECT_FALSE(lost.IsReady());
  first.emplace(&manager,"||first.invalid^","a");
  const auto again=IdentityOf(manager,{&*first,&later,&second});EXPECT_NE(before,again);
  Manager fresh;HeldSource a(&fresh,"||second.invalid^","a"),b(&fresh,"||first.invalid^","a"),c(&fresh,"||later.invalid^","b");
  EXPECT_EQ(again,IdentityOf(fresh,{&a,&b,&c}));
}
// Nothing that lists say against each other is decided by their order: an exception beats a block,
// $important beats an exception, $badfilter takes a rule away, and hiding works with sets.
TEST_F(AdBlockGenerationTest, ContradictingListsGiveTheSameAnswersInEveryOrder) {
  adblock::set_domain_resolver();
  std::array<std::string,5> lists{
      "||both.invalid^\n||important.invalid^\n||bad.invalid^\n||redirect.invalid^$image,redirect=low:1\n##.generic\npage.invalid##.special\n##div[data-ad]\n||page.invalid^$csp=script-src 'none'",
      "@@||both.invalid^\n@@||important.invalid^\n||both.invalid/again^",
      "||important.invalid^$important\n||redirect.invalid^$image,redirect=high:9\n@@||hidden.invalid^$generichide",
      "||bad.invalid^$badfilter\npage.invalid#@#.generic\npage.invalid#@#.special\n@@||page.invalid^$csp=script-src 'none'",
      "page.invalid##.own\npage.invalid##div[data-ad]\n||plain.invalid^"};
  std::ranges::sort(lists);
  std::set<std::string> answers;
  do {
    auto filters=adblock::new_filter_set(false);
    for(const auto& list:lists)filters->add_filter_list(DATFileDataBuffer(list.begin(),list.end()));
    auto resources=adblock::new_empty_resource_storage();brave_shields::AdBlockEngine engine(false);
    ASSERT_TRUE(engine.Load(std::move(filters),*resources));
    std::string answer;
    for(const char* host:{"both","important","bad","redirect","plain","nobody"}) {
      const auto result=engine.ShouldStartRequest(GURL("https://"+std::string(host)+".invalid/again"),blink::mojom::ResourceType::kImage,
          url::Origin::Create(GURL("https://page.invalid")),"GET",false,false,false);
      answer+=std::string(host)+" "+base::NumberToString(result.matched)+base::NumberToString(result.has_exception)+
          base::NumberToString(result.important)+"; ";
    }
    for(const char* page:{"https://page.invalid/","https://hidden.invalid/","https://other.invalid/"}) {
      auto cosmetic=engine.UrlCosmeticResources(page);std::vector<std::string> exceptions;
      for(const char* key:{"hide_selectors","exceptions"}) {
        std::set<std::string> sorted;for(const auto& each:*cosmetic.FindList(key))sorted.insert(each.GetString());
        if(std::string(key)=="exceptions")exceptions.assign(sorted.begin(),sorted.end());
        answer+=std::string(key)+":";for(const auto& each:sorted)answer+=" "+each;answer+="; ";
      }
      for(const auto& each:engine.HiddenClassIdSelectors({"generic","special","own"},{},exceptions))answer+=each.GetString()+" ";
      answer+=engine.GetCspDirectives(GURL(page),blink::mojom::ResourceType::kMainFrame,url::Origin::Create(GURL(page)),"GET").value_or("")+"\n";
    }
    answers.insert(answer);
  } while(std::ranges::next_permutation(lists).found);
  ASSERT_EQ(1u,answers.size())<<*answers.begin()<<"\n---\n"<<*answers.rbegin();
  const auto& answer=*answers.begin();
  EXPECT_TRUE(answer.starts_with("both 010; important 101; bad 000; redirect 100; plain 100; nobody 000; "))<<answer;
}
// The only thing that needs an order: what replaces a request that two lists redirect alike.
TEST_F(AdBlockGenerationTest, OfRedirectsWithTheSamePriorityTheFirstListDecides) {
  adblock::set_domain_resolver();
  const auto redirected=[](std::vector<std::string> names) {
    std::string known="[";
    for(const char* name:{"one","two","three"})
      known+=std::string(known.size()>1?",":"")+"{\"name\":\""+name+"\",\"aliases\":[],\"kind\":{\"mime\":\"text/plain\"},\"content\":\""+base::Base64Encode(std::string(name))+"\"}";
    auto resources=adblock::new_resource_storage(known+"]");auto filters=adblock::new_filter_set(false);
    for(const auto& name:names) {
      const std::string list="||redirect.invalid^$image,redirect="+name;
      filters->add_filter_list(DATFileDataBuffer(list.begin(),list.end()));
    }
    brave_shields::AdBlockEngine engine(false);EXPECT_TRUE(engine.Load(std::move(filters),*resources));
    const auto result=engine.ShouldStartRequest(GURL("https://redirect.invalid/"),blink::mojom::ResourceType::kImage,
        url::Origin::Create(GURL("https://page.invalid")),"GET",false,false,false);
    EXPECT_TRUE(result.matched);return std::string(result.redirect.value);
  };
  std::vector<std::string> names{"one","three","two"};
  do EXPECT_EQ(redirected({names[0]}),redirected(names))<<names[0]<<" "<<names[1]<<" "<<names[2];
  while(std::ranges::next_permutation(names).found);
  EXPECT_NE(redirected({"one"}),redirected({"two"}));
  EXPECT_EQ(redirected({"two"}),redirected({"one:1","two:2"}));
}
TEST_F(AdBlockGenerationTest, PreparedStaleEngineCannotReplaceLiveEngineButFreshCandidateCan) {
  adblock::set_domain_resolver();auto wrapper=Wrapper::Create();auto original=std::make_shared<Epoch>();
  auto initial=wrapper->PrepareLoad(false,Filters("||initial.invalid^$important"),adblock::new_empty_resource_storage(),true);
  auto published=wrapper->PublishLoad(false,std::move(initial),original);ASSERT_TRUE(published.current&&published.loaded);
  EXPECT_TRUE(Blocked(*wrapper,"initial.invalid"));
  auto stale=std::make_shared<Epoch>();auto candidate=wrapper->PrepareLoad(false,
      Filters("||stale.invalid^$important"),adblock::new_empty_resource_storage(),true);
  stale->Revoke();auto refused=wrapper->PublishLoad(false,std::move(candidate),stale);
  EXPECT_FALSE(refused.current);EXPECT_FALSE(refused.dat);EXPECT_TRUE(Blocked(*wrapper,"initial.invalid"));
  EXPECT_FALSE(Blocked(*wrapper,"stale.invalid"));
  auto fresh=std::make_shared<Epoch>();auto next=wrapper->PrepareLoad(false,
      Filters("||fresh.invalid^$important"),adblock::new_empty_resource_storage(),true);
  ASSERT_TRUE(wrapper->PublishLoad(false,std::move(next),fresh).current);
  EXPECT_TRUE(Blocked(*wrapper,"fresh.invalid"));EXPECT_FALSE(Blocked(*wrapper,"initial.invalid"));
}
TEST_F(AdBlockGenerationTest, LateResourceReadCannotOverwriteFreshCacheOrReplyWithOldResource) {
  base::RepeatingClosureList close;std::vector<Resources::ReadCallback> reads;
  Resources::Backend backend;backend.available=base::BindRepeating([]{return true;});backend.can_edit=backend.available;
  backend.read=base::BindLambdaForTesting([&](Resources::ReadCallback done){reads.push_back(std::move(done));});
  backend.write=base::BindRepeating([](base::Value,Resources::StatusCallback done){std::move(done).Run(Resources::ErrorCode::kOk);});
  backend.observe_close=base::BindLambdaForTesting([&](base::RepeatingClosure done){return close.Add(std::move(done));});
  auto base_resources=std::make_unique<PublicResources>();auto* public_source=base_resources.get();
  Resources provider(std::move(backend),std::move(base_resources));
  base::test::TestFuture<brave_shields::AdblockResourceStorageBox> first;
  provider.LoadResources(first.GetCallback());ASSERT_EQ(1u,reads.size());
  public_source->Changed();ASSERT_EQ(2u,reads.size());
  std::move(reads[1]).Run(Resources::ErrorCode::kOk,ResourceList("user-fresh.js"));
  std::move(reads[0]).Run(Resources::ErrorCode::kOk,ResourceList("user-stale.js"));
  task_environment()->RunUntilIdle();ASSERT_TRUE(first.IsReady());
  EXPECT_TRUE(adblock::has_resource_for_testing(*first.Get(),std::string("user-fresh.js")));
  EXPECT_FALSE(adblock::has_resource_for_testing(*first.Get(),std::string("user-stale.js")));
  base::test::TestFuture<brave_shields::AdblockResourceStorageBox> cached;provider.LoadResources(cached.GetCallback());
  task_environment()->RunUntilIdle();ASSERT_TRUE(cached.IsReady());EXPECT_EQ(2u,reads.size());
  EXPECT_TRUE(adblock::has_resource_for_testing(*cached.Get(),std::string("user-fresh.js")));
}
TEST_F(AdBlockGenerationTest, QueuedStaleDATWriteCannotPublishAndRevocationStillReportsError) {
  base::test::ScopedFeatureList features;features.InitAndEnableFeature(brave_shields::features::kAdblockDATCache);
  RecordCapabilityIssuer issuer(base::UnguessableToken::Create(),base::UnguessableToken::Create(),
      base::UnguessableToken::Create(),StorageMode::kMemory);
  std::shared_ptr<ProfileFilterStorage> storage;ASSERT_EQ(FileStatus::kOk,ProfileFilterStorage::Create(
      nullptr,issuer.Issue(StorePurpose::kProfileCustomFilters),&storage));std::vector<FileStatus> errors;
  brave_shields::AdBlockDATCacheManager cache(MakeProfileFilterDATBackend(storage,
      base::SequencedTaskRunner::GetCurrentDefault(),base::BindLambdaForTesting([&](FileStatus s){errors.push_back(s);})));
  const std::string identity(brave_shields::kSnapshotIdentitySize,'i');
  auto stale=std::make_shared<Epoch>();cache.WriteSnapshot(false,identity,{1,2,3},stale);stale->Revoke();
  task_environment()->RunUntilIdle();DATFileDataBuffer bytes;EXPECT_EQ(FileStatus::kNotFound,storage->Read("dat-snapshot-additional",&bytes));
  EXPECT_TRUE(errors.empty());auto fresh=std::make_shared<Epoch>();cache.WriteSnapshot(false,identity,{4,5,6},fresh);
  task_environment()->RunUntilIdle();EXPECT_EQ(FileStatus::kOk,storage->Read("dat-snapshot-additional",&bytes));
  EXPECT_EQ(brave_shields::PackSnapshot(identity,DATFileDataBuffer({4,5,6})),bytes);issuer.Revoke();cache.WriteSnapshot(false,identity,{7,8,9},fresh);
  task_environment()->RunUntilIdle();ASSERT_EQ(1u,errors.size());EXPECT_EQ(FileStatus::kDenied,errors[0]);
}
}  // namespace
}  // namespace alloy::site_records
