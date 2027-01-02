// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/callback_helpers.h"
#include "base/test/scoped_feature_list.h"
#include "base/test/task_environment.h"
#include "base/test/run_until.h"
#include "base/test/test_future.h"
#include "base/test/simple_test_clock.h"
#include "base/test/simple_test_tick_clock.h"
#include "brave/alloy/site_records/network_retirement_test_context.h"
#include "components/content_settings/core/common/content_settings.h"
#include "components/content_settings/core/common/content_settings_pattern.h"
#include "components/services/storage/dom_storage/local_storage_impl.h"
#include "components/services/storage/dom_storage/session_storage_impl.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/base/features.h"
#include "net/base/network_isolation_key.h"
#include "net/cookies/canonical_cookie.h"
#include "net/cookies/cookie_options.h"
#include "net/cookies/cookie_store.h"
#include "net/http/http_cache.h"
#include "net/http/http_auth_cache.h"
#include "net/http/http_network_session.h"
#include "net/http/http_transaction_factory.h"
#include "net/http/http_request_info.h"
#include "net/http/http_response_headers.h"
#include "net/http/no_vary_search_cache.h"
#include "net/http/no_vary_search_cache_test_utils.h"
#include "net/dns/host_cache.h"
#include "net/socket/ssl_client_socket.h"
#include "net/network_error_logging/network_error_logging_service.h"
#include "net/network_error_logging/mock_persistent_nel_store.h"
#include "net/reporting/reporting_service.h"
#include "net/reporting/reporting_test_util.h"
#include "net/reporting/mock_persistent_reporting_store.h"
#include "net/http/http_server_properties.h"
#include "net/http/transport_security_state.h"
#include "net/url_request/url_request_context.h"
#include "services/network/cookie_manager.h"
#include "services/network/public/cpp/alloy_retirement_target.h"
#include "services/network/public/mojom/alloy_cookie_store.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"
#include "third_party/blink/public/mojom/dom_storage/storage_area.mojom.h"

namespace alloy::site_records {
namespace {
using Area = mojo::Remote<blink::mojom::StorageArea>;
using Values = std::vector<blink::mojom::KeyValuePtr>;
class FirstPartyRetirementTest : public testing::Test {
 protected:
  void Put(Area& area) {
    base::test::TestFuture<bool> written;
    area->Put({'k'}, {'v'}, std::nullopt,
        blink::mojom::StorageAreaSource::New(GURL("https://alpha.test/"), base::Token(1, 1)),
        written.GetCallback());
    ASSERT_TRUE(written.Get());
  }
  Values Read(Area& area) {
    base::test::TestFuture<Values> read;
    area->GetAll(mojo::NullRemote(), read.GetCallback());
    return read.Take();
  }
  void CannotWrite(Area& area) {
    base::test::TestFuture<bool> written;
    area->Put({'k'}, {'x'}, std::nullopt,
        blink::mojom::StorageAreaSource::New(GURL("https://alpha.test/"), base::Token(1, 1)),
        mojo::WrapCallbackWithDefaultInvokeIfNotRun(written.GetCallback(), false));
    EXPECT_FALSE(written.Get());
    EXPECT_FALSE(area.is_connected());
  }
  base::test::TaskEnvironment tasks_{base::test::TaskEnvironment::MainThreadType::IO};
  const blink::StorageKey alpha_ = blink::StorageKey::CreateFirstParty(url::Origin::Create(GURL("https://alpha.test/")));
  const blink::StorageKey beta_ = blink::StorageKey::CreateFirstParty(url::Origin::Create(GURL("https://beta.test/")));
};
TEST_F(FirstPartyRetirementTest, LocalStorageRetiresRetainedEndpointAndKeepsOtherKey) {
  storage::LocalStorageImpl storage({}, base::NullCallback(), mojo::NullReceiver());
  Area old, other;
  storage.BindStorageArea(alpha_, old.BindNewPipeAndPassReceiver());
  storage.BindStorageArea(beta_, other.BindNewPipeAndPassReceiver());
  Put(old); Put(other);
  base::test::TestFuture<bool> retired;
  storage.RetireStorage(alpha_, retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  CannotWrite(old);
  Area fresh;
  storage.BindStorageArea(alpha_, fresh.BindNewPipeAndPassReceiver());
  EXPECT_TRUE(Read(fresh).empty());
  EXPECT_EQ(1u, Read(other).size());
}
TEST_F(FirstPartyRetirementTest, SessionStorageRetiresAllClonesAndLateCloneCannotRestore) {
  mojo::Remote<storage::mojom::SessionStorageControl> control;
  storage::SessionStorageImpl storage({}, storage::SessionStorageImpl::BackingMode::kNoDisk,
      base::NullCallback(), control.BindNewPipeAndPassReceiver());
  const std::string source = "11111111_1111_1111_1111_111111111111";
  const std::string clone = "22222222_2222_2222_2222_222222222222";
  storage.CreateNamespace(source);
  Area old, other;
  storage.BindStorageArea(alpha_, source, old.BindNewPipeAndPassReceiver());
  storage.BindStorageArea(beta_, source, other.BindNewPipeAndPassReceiver());
  Put(old); Put(other);
  mojo::Remote<blink::mojom::SessionStorageNamespace> original_namespace;
  storage.BindNamespace(source, original_namespace.BindNewPipeAndPassReceiver());
  storage.CloneNamespace(source, clone, storage::mojom::SessionStorageCloneType::kWaitForCloneOnNamespace);
  base::test::TestFuture<bool> retired;
  storage.RetireStorage(alpha_, retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  CannotWrite(old);
  original_namespace->Clone(clone);
  original_namespace.FlushForTesting();
  EXPECT_TRUE(original_namespace.is_connected());
  Area fresh, cloned_other;
  storage.BindStorageArea(alpha_, clone, fresh.BindNewPipeAndPassReceiver());
  storage.BindStorageArea(beta_, clone, cloned_other.BindNewPipeAndPassReceiver());
  EXPECT_TRUE(Read(fresh).empty());
  EXPECT_EQ(1u, Read(other).size());
  EXPECT_EQ(1u, Read(cloned_other).size());
  Put(fresh);
  EXPECT_EQ(1u, Read(fresh).size());
}
TEST_F(FirstPartyRetirementTest, CacheOwnerMatchesNativeTopFrameAndPartitionKeys) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kSplitCacheByNetworkIsolationKey);
  const GURL cdn("https://cdn.test/value");
  const net::SchemefulSite a(GURL("https://alpha.test/")), b(GURL("https://beta.test/"));
  for (bool subframe : {false, true}) for (bool navigation : {false, true}) {
    const auto alpha = net::HttpCache::GenerateCacheKey(cdn, 0, net::NetworkIsolationKey(a, a), {},
        subframe, navigation, false, url::Origin::Create(GURL("https://beta.test/")));
    const auto beta = net::HttpCache::GenerateCacheKey(cdn, 0, net::NetworkIsolationKey(b, b), {},
        subframe, navigation, false, url::Origin::Create(GURL("https://beta.test/")));
    ASSERT_TRUE(alpha); ASSERT_TRUE(beta);
    EXPECT_TRUE(net::HttpCache::CacheKeyReferencesRecord(*alpha, "alpha.test"));
    EXPECT_FALSE(net::HttpCache::CacheKeyReferencesRecord(*beta, "alpha.test"));
    EXPECT_EQ(cdn.spec(), net::HttpCache::GetResourceURLFromHttpCacheKey(*alpha));
    const auto partition = alpha->substr(0, alpha->size() - cdn.spec().size() - 1);
    EXPECT_TRUE(net::HttpCache::CacheKeyReferencesRecord(partition, "alpha.test", true));
  }
}
TEST_F(FirstPartyRetirementTest, NativeNetworkMetadataRetiresSubdomainsAndPreservesOtherSite) {
  NetworkRetirementTestContext owner;
  auto* native = owner.context().url_request_context();
  auto* hsts = native->transport_security_state();
  auto* properties = native->http_server_properties();
  const url::SchemeHostPort a(GURL("https://sub.alpha.test/")), b(GURL("https://beta.test/"));
  const net::SchemefulSite as(a.GetURL()), bs(b.GetURL());
  const auto ak = net::NetworkAnonymizationKey::CreateFromFrameSite(as, as);
  const auto bk = net::NetworkAnonymizationKey::CreateFromFrameSite(bs, bs);
  hsts->AddHSTS("sub.alpha.test", base::Time::Now() + base::Days(1), false);
  hsts->AddHSTS("beta.test", base::Time::Now() + base::Days(1), false);
  properties->SetSupportsSpdy(a, ak, true); properties->SetSupportsSpdy(b, bk, true);
  ASSERT_TRUE(hsts->ShouldUpgradeToSSL("sub.alpha.test", true));
  ASSERT_TRUE(hsts->ShouldUpgradeToSSL("beta.test", true));
  base::test::TestFuture<bool> retired;
  owner.remote()->RetireAlloyRecordData(network::mojom::AlloyRetirementTarget::NewSite("alpha.test"), retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  EXPECT_FALSE(hsts->ShouldUpgradeToSSL("sub.alpha.test", true));
  EXPECT_TRUE(hsts->ShouldUpgradeToSSL("beta.test", true));
  EXPECT_FALSE(properties->GetSupportsSpdy(a, ak));
  EXPECT_TRUE(properties->GetSupportsSpdy(b, bk));
}

// The browser side of the cookie pipe, answering only when it is told to.
class ManualCookieStore final : public network::mojom::AlloyCookieStore {
 public:
  using Cookies = std::vector<net::CanonicalCookie>;
  mojo::PendingRemote<network::mojom::AlloyCookieStore> Bind() { return receiver_.BindNewPipeAndPassRemote(); }
  void Load(LoadCallback reply) override { log.push_back("load"); load = std::move(reply); }
  void LoadForKey(const std::string& key, LoadForKeyCallback reply) override {
    log.push_back("load " + key); load_key = std::move(reply);
  }
  void Add(const net::CanonicalCookie& cookie) override { log.push_back("add " + cookie.Name()); }
  void UpdateAccessTime(const net::CanonicalCookie&) override {}
  void Delete(const net::CanonicalCookie& cookie) override { log.push_back("delete " + cookie.Name()); }
  void Flush(FlushCallback reply) override { log.push_back("flush"); flushes.push_back(std::move(reply)); }
  std::vector<std::string> log;
  LoadCallback load;
  LoadForKeyCallback load_key;
  std::vector<FlushCallback> flushes;
 private:
  mojo::Receiver<network::mojom::AlloyCookieStore> receiver_{this};
};
net::CanonicalCookie PersistentCookie(const char* url, const char* name, bool secure = true) {
  const auto now = base::Time::Now();
  return *net::CanonicalCookie::CreateSanitizedCookie(GURL(url), name, "value", "", "/", now,
      now + base::Days(1), now, secure, false, net::CookieSameSite::LAX_MODE,
      net::COOKIE_PRIORITY_DEFAULT, std::nullopt, nullptr);
}

TEST_F(FirstPartyRetirementTest, RecordCookiesAreAwaitedAndTheirRetirementEndsWithAFlush) {
  ManualCookieStore store;
  NetworkRetirementTestContext owner({}, false, store.Bind());
  auto* jar = owner.context().url_request_context()->cookie_store();
  const GURL alpha("https://sub.alpha.test/");
  base::test::TestFuture<const net::CookieAccessResultList&, const net::CookieAccessResultList&> read;
  jar->GetCookieListWithOptionsAsync(alpha, net::CookieOptions::MakeAllInclusive(),
                                     net::CookiePartitionKeyCollection(), read.GetCallback());
  EXPECT_TRUE(base::test::RunUntil([&] { return !store.load_key.is_null(); }));
  EXPECT_EQ((std::vector<std::string>{"load", "load alpha.test"}), store.log);
  // No answer means no cookies are reported, not that there are none.
  base::RunLoop().RunUntilIdle();
  EXPECT_FALSE(read.IsReady());
  std::move(store.load_key).Run({PersistentCookie("https://sub.alpha.test/", "stored")});
  ASSERT_EQ(1u, read.Get<0>().size());
  EXPECT_EQ("stored", read.Get<0>()[0].cookie.Name());
  std::move(store.load).Run({PersistentCookie("https://beta.test/", "other")});
  jar->SetCanonicalCookieAsync(
      std::make_unique<net::CanonicalCookie>(PersistentCookie("https://sub.alpha.test/", "fresh")),
      alpha, net::CookieOptions::MakeAllInclusive(), base::DoNothing(), std::nullopt);
  EXPECT_TRUE(base::test::RunUntil([&] { return store.log.back() == "add fresh"; }));
  store.log.clear();

  base::test::TestFuture<bool> retired;
  owner.remote()->RetireAlloyRecordData(network::mojom::AlloyRetirementTarget::NewSite("alpha.test"), retired.GetCallback());
  size_t answered = 0;
  // One flush for each deletion step, then the one that orders everything older.
  for (; answered < 3; ++answered) {
    ASSERT_TRUE(base::test::RunUntil([&] { return store.flushes.size() > answered; }));
    std::move(store.flushes[answered]).Run();
  }
  ASSERT_TRUE(base::test::RunUntil([&] { return store.flushes.size() > answered; }));
  base::RunLoop().RunUntilIdle();
  EXPECT_FALSE(retired.IsReady());
  EXPECT_EQ(1, std::ranges::count(store.log, "delete stored"));
  EXPECT_EQ(1, std::ranges::count(store.log, "delete fresh"));
  EXPECT_EQ(0, std::ranges::count(store.log, "delete other"));
  EXPECT_EQ("flush", store.log.back());
  std::move(store.flushes[answered]).Run();
  EXPECT_TRUE(retired.Get());
}

// "Session only" for alpha.test.
ContentSettingsForOneType AlphaSessionOnly(const char* pattern = "[*.]alpha.test") {
  return {ContentSettingPatternSource(ContentSettingsPattern::FromString(pattern),
      ContentSettingsPattern::Wildcard(), base::Value(CONTENT_SETTING_SESSION_ONLY),
      content_settings::ProviderType::kPrefProvider, /*incognito=*/false)};
}
class SessionOnlyCookieTest : public FirstPartyRetirementTest {
 protected:
  void Start(bool session_only) {
    auto params = network::mojom::CookieManagerParams::New();
    if (session_only) params->content_settings[ContentSettingsType::COOKIES] = AlphaSessionOnly();
    owner_.emplace(base::OnceCallback<void(net::URLRequestContextBuilder*)>(), false, store_.Bind(),
                   std::move(params));
  }
  net::CookieStore* jar() { return owner_->context().url_request_context()->cookie_store(); }
  // The names of the cookies that a request to this site sends. `stored` answers
  // the load that the first request causes.
  std::vector<std::string> Sent(const char* url, std::optional<ManualCookieStore::Cookies> stored = std::nullopt) {
    base::test::TestFuture<const net::CookieAccessResultList&, const net::CookieAccessResultList&> read;
    jar()->GetCookieListWithOptionsAsync(GURL(url), net::CookieOptions::MakeAllInclusive(),
                                         net::CookiePartitionKeyCollection(), read.GetCallback());
    if (stored) {
      EXPECT_TRUE(base::test::RunUntil([&] { return !store_.load_key.is_null(); }));
      std::move(store_.load_key).Run(*stored);
    }
    std::vector<std::string> names;
    for (const auto& cookie : read.Get<0>()) names.push_back(cookie.cookie.Name());
    return names;
  }
  void Set(const char* url, const char* name, bool secure = true) {
    base::test::TestFuture<net::CookieAccessResult> set;
    jar()->SetCanonicalCookieAsync(std::make_unique<net::CanonicalCookie>(PersistentCookie(url, name, secure)),
        GURL(url), net::CookieOptions::MakeAllInclusive(), set.GetCallback(), std::nullopt);
    EXPECT_TRUE(set.Get().status.IsInclude());
  }
  // Everything the browser side has been told since the last call, loads aside.
  std::vector<std::string> Changes() {
    jar()->FlushStore(base::DoNothing());
    EXPECT_TRUE(base::test::RunUntil([&] { return !store_.flushes.empty(); }));
    for (auto& flush : std::exchange(store_.flushes, {})) std::move(flush).Run();
    auto log = std::exchange(store_.log, {});
    std::erase_if(log, [](const auto& line) { return line == "flush" || line.starts_with("load"); });
    return log;
  }
  void ChangeSetting(ContentSettingsForOneType settings) {
    base::test::TestFuture<void> changed;
    owner_->context().cookie_manager()->SetContentSettings(ContentSettingsType::COOKIES,
                                                           std::move(settings), changed.GetCallback());
    EXPECT_TRUE(changed.Wait());
  }
  using Names = std::vector<std::string>;
  ManualCookieStore store_;
  std::optional<NetworkRetirementTestContext> owner_;
  const char* const alpha_url_ = "https://www.alpha.test/";
  const char* const beta_url_ = "https://beta.test/";
};

TEST_F(SessionOnlyCookieTest, ItsCookiesAreNeverStored) {
  Start(true);
  EXPECT_EQ(Names(), Sent(alpha_url_, ManualCookieStore::Cookies()));
  EXPECT_EQ(Names(), Sent(beta_url_, ManualCookieStore::Cookies()));
  Set(alpha_url_, "session-only");
  Set(beta_url_, "kept");
  EXPECT_EQ(Names{"session-only"}, Sent(alpha_url_));
  EXPECT_EQ(Names{"add kept"}, Changes());
}

TEST_F(SessionOnlyCookieTest, ASettingForHttpsCoversEveryCookieThatHttpsSets) {
  Start(false);
  EXPECT_EQ(Names(), Sent(alpha_url_, ManualCookieStore::Cookies()));
  std::move(store_.load).Run({});
  ChangeSetting(AlphaSessionOnly("https://[*.]alpha.test"));
  Set(alpha_url_, "secure");
  Set(alpha_url_, "plain", /*secure=*/false);
  EXPECT_EQ(Names(), Changes());
  Set("http://www.alpha.test/", "other-scheme", /*secure=*/false);
  EXPECT_EQ(Names{"add other-scheme"}, Changes());
}

// The browser was killed between a change of the setting and its next save.
TEST_F(SessionOnlyCookieTest, StoredCookiesAreDeletedAtTheNextLoadBeforeAnyRequest) {
  Start(true);
  EXPECT_EQ(Names(), Sent(alpha_url_, ManualCookieStore::Cookies{PersistentCookie(alpha_url_, "left")}));
  EXPECT_EQ(Names{"stored"}, Sent(beta_url_, ManualCookieStore::Cookies{PersistentCookie(beta_url_, "stored")}));
  EXPECT_EQ(Names{"delete left"}, Changes());
  // The rest comes in one answer for all other sites.
  std::move(store_.load).Run({PersistentCookie("https://other.alpha.test/", "also-left")});
  EXPECT_EQ(Names(), Sent("https://other.alpha.test/"));
  EXPECT_EQ(Names{"delete also-left"}, Changes());
}

TEST_F(SessionOnlyCookieTest, AChangeOfTheSettingAppliesToStoredCookiesAtOnce) {
  Start(false);
  EXPECT_EQ(Names{"stored"}, Sent(alpha_url_, ManualCookieStore::Cookies{PersistentCookie(alpha_url_, "stored")}));
  std::move(store_.load).Run({PersistentCookie(beta_url_, "other")});
  Set(alpha_url_, "fresh");
  EXPECT_EQ(Names{"add fresh"}, Changes());
  ChangeSetting(AlphaSessionOnly());
  auto changes = Changes();
  std::ranges::sort(changes);
  EXPECT_EQ((Names{"delete fresh", "delete stored"}), changes);
  // They last until the session ends, as the setting says.
  EXPECT_EQ(2u, Sent(alpha_url_).size());
  Set(alpha_url_, "later");
  EXPECT_EQ(Names(), Changes());
  ChangeSetting({});
  changes = Changes();
  std::ranges::sort(changes);
  EXPECT_EQ((Names{"add fresh", "add later", "add stored"}), changes);
}

TEST_F(FirstPartyRetirementTest, AuthAndClientDecisionsRetireWithoutClearingProxyOrOtherSite) {
  NetworkRetirementTestContext owner;
  auto* session = owner.context().url_request_context()->http_transaction_factory()->GetSession();
  auto* auth = session->http_auth_cache();
  auto* ssl = session->ssl_client_context();
  const url::SchemeHostPort a(GURL("https://alpha.test/")), b(GURL("https://beta.test/"));
  const net::SchemefulSite as(a.GetURL()), bs(b.GetURL());
  const auto ak = net::NetworkAnonymizationKey::CreateFromFrameSite(as, as);
  const auto bk = net::NetworkAnonymizationKey::CreateFromFrameSite(bs, bs);
  const net::AuthCredentials credentials(u"user", u"secret");
  auto add = [&](const url::SchemeHostPort& url, net::HttpAuth::Target role,
                  const net::NetworkAnonymizationKey& key) {
    auth->Add(url, role, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, key,
              "Basic realm=\"realm\"", credentials, "/");
  };
  add(a, net::HttpAuth::AUTH_SERVER, ak);
  add(b, net::HttpAuth::AUTH_SERVER, bk);
  add(a, net::HttpAuth::AUTH_PROXY, {});
  // A cached refusal is still a client-certificate decision to retire.
  const net::HostPortPair ap("alpha.test", 443), bp("beta.test", 443);
  ssl->SetClientCertificate(ap, nullptr, nullptr);
  ssl->SetClientCertificate(bp, nullptr, nullptr);
  scoped_refptr<net::X509Certificate> cert;
  scoped_refptr<net::SSLPrivateKey> key;
  ASSERT_TRUE(ssl->GetClientCertificate(ap, &cert, &key));
  base::test::TestFuture<bool> retired;
  owner.remote()->RetireAlloyRecordData(network::mojom::AlloyRetirementTarget::NewSite("alpha.test"), retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  EXPECT_FALSE(auth->Lookup(a, net::HttpAuth::AUTH_SERVER, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, ak));
  EXPECT_TRUE(auth->Lookup(b, net::HttpAuth::AUTH_SERVER, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, bk));
  EXPECT_TRUE(auth->Lookup(a, net::HttpAuth::AUTH_PROXY, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, {}));
  EXPECT_FALSE(ssl->GetClientCertificate(ap, &cert, &key));
  EXPECT_TRUE(ssl->GetClientCertificate(bp, &cert, &key));
}

// One of everything that a network context keeps, of sites that nobody names.
TEST_F(FirstPartyRetirementTest, EverySiteRetiresAllButTheProxyAndTheShippedList) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kPartitionConnectionsByNetworkIsolationKey);
  NetworkRetirementTestContext owner({}, true);
  auto* native = owner.context().url_request_context();
  auto* session = native->http_transaction_factory()->GetSession();
  auto* auth = session->http_auth_cache();
  auto* ssl = session->ssl_client_context();
  auto* hsts = native->transport_security_state();
  auto* properties = native->http_server_properties();
  auto* jar = native->cookie_store();
  const net::AuthCredentials credentials(u"user", u"secret");
  const url::SchemeHostPort proxy(GURL("https://proxy.test/"));
  const auto add = [&](const url::SchemeHostPort& url, net::HttpAuth::Target role,
                       const net::NetworkAnonymizationKey& key) {
    auth->Add(url, role, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, key, "Basic realm=\"realm\"", credentials, "/");
  };
  add(proxy, net::HttpAuth::AUTH_PROXY, {});
  const auto cookies = [&](const url::SchemeHostPort& url) {
    base::test::TestFuture<const net::CookieAccessResultList&, const net::CookieAccessResultList&> read;
    jar->GetCookieListWithOptionsAsync(url.GetURL(), net::CookieOptions::MakeAllInclusive(),
                                       net::CookiePartitionKeyCollection(), read.GetCallback());
    return read.Get<0>().size();
  };
  const auto known = [&](const char* address) {
    const url::SchemeHostPort url{GURL(address)};
    const net::SchemefulSite site(url.GetURL());
    const auto key = net::NetworkAnonymizationKey::CreateFromFrameSite(site, site);
    scoped_refptr<net::X509Certificate> cert; scoped_refptr<net::SSLPrivateKey> private_key;
    return std::vector<bool>{
        auth->Lookup(url, net::HttpAuth::AUTH_SERVER, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, key) != nullptr,
        ssl->GetClientCertificate(net::HostPortPair::FromSchemeHostPort(url), &cert, &private_key),
        hsts->ShouldUpgradeToSSL(url.host(), true), properties->GetSupportsSpdy(url, key), cookies(url) != 0};
  };
  const std::vector<const char*> sites{"https://sub.alpha.test/", "https://beta.test/"};
  for (const auto* address : sites) {
    const url::SchemeHostPort url{GURL(address)};
    const net::SchemefulSite site(url.GetURL());
    const auto key = net::NetworkAnonymizationKey::CreateFromFrameSite(site, site);
    add(url, net::HttpAuth::AUTH_SERVER, key);
    ssl->SetClientCertificate(net::HostPortPair::FromSchemeHostPort(url), nullptr, nullptr);
    hsts->AddHSTS(url.host(), base::Time::Now() + base::Days(1), false);
    properties->SetSupportsSpdy(url, key, true);
    base::test::TestFuture<net::CookieAccessResult> set;
    jar->SetCanonicalCookieAsync(std::make_unique<net::CanonicalCookie>(PersistentCookie(address, "kept")),
                                 url.GetURL(), net::CookieOptions::MakeAllInclusive(), set.GetCallback(), std::nullopt);
    ASSERT_TRUE(set.Get().status.IsInclude());
    EXPECT_EQ(net::OK, owner.resolver().LoadIntoCache(
        std::variant<url::SchemeHostPort, net::HostPortPair>(url), key, std::nullopt));
    EXPECT_EQ(std::vector<bool>(5, true), known(address)) << address;
  }
  ASSERT_EQ(2u, owner.resolver().GetHostCache()->entries().size());
  const bool shipped = hsts->ShouldUpgradeToSSL("accounts.google.com", true);
  base::test::TestFuture<bool> retired;
  owner.remote()->RetireAlloyRecordData(
      network::ToAlloyRetirementTarget(net::AlloyNetworkRecordTarget::EverySite()), retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  for (const auto* address : sites) EXPECT_EQ(std::vector<bool>(5, false), known(address)) << address;
  EXPECT_TRUE(owner.resolver().GetHostCache()->entries().empty());
  EXPECT_TRUE(auth->Lookup(proxy, net::HttpAuth::AUTH_PROXY, "realm", net::HttpAuth::AUTH_SCHEME_BASIC, {}));
  EXPECT_TRUE(shipped); EXPECT_TRUE(hsts->ShouldUpgradeToSSL("accounts.google.com", true));
}

TEST_F(FirstPartyRetirementTest, DnsRetirementUsesTopSiteAndLeavesOtherCachedAnswers) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kPartitionConnectionsByNetworkIsolationKey);
  NetworkRetirementTestContext owner({}, true);
  auto* resolver = &owner.resolver();
  const net::SchemefulSite a(GURL("https://alpha.test/")), b(GURL("https://beta.test/"));
  const auto ak = net::NetworkAnonymizationKey::CreateFromFrameSite(a, a);
  const auto bk = net::NetworkAnonymizationKey::CreateFromFrameSite(b, b);
  for (const auto& key : {ak, bk}) EXPECT_EQ(net::OK, resolver->LoadIntoCache(
      std::variant<url::SchemeHostPort, net::HostPortPair>(url::SchemeHostPort(GURL("https://cdn.test/"))),
      key, std::nullopt));
  auto* cache = resolver->GetHostCache();
  ASSERT_EQ(2u, cache->entries().size());
  const auto originals = cache->entries();
  base::test::TestFuture<bool> retired;
  owner.remote()->RetireAlloyRecordData(network::mojom::AlloyRetirementTarget::NewSite("alpha.test"), retired.GetCallback());
  ASSERT_TRUE(retired.Get());
  for (const auto& [key, value] : originals) EXPECT_EQ(key.network_anonymization_key == bk,
      cache->Lookup(key, base::TimeTicks::Now()) != nullptr);
}

TEST_F(FirstPartyRetirementTest, NoVarySearchRetiresCdnMappingByNativeTopSite) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kSplitCacheByNetworkIsolationKey);
  net::NoVarySearchCache cache(10);
  const GURL url("https://cdn.test/value?ignored=1");
  const net::SchemefulSite a(GURL("https://alpha.test/")), b(GURL("https://beta.test/"));
  const auto ar = net::no_vary_search_cache_test_utils::CreateTestRequest(url, net::NetworkIsolationKey(a, a));
  const auto br = net::no_vary_search_cache_test_utils::CreateTestRequest(url, net::NetworkIsolationKey(b, b));
  const auto header = net::no_vary_search_cache_test_utils::CreateTestHeaders("params");
  cache.MaybeInsert(ar, *header); cache.MaybeInsert(br, *header);
  ASSERT_TRUE(cache.Lookup(ar)); ASSERT_TRUE(cache.Lookup(br));
  EXPECT_TRUE(cache.ClearData(net::UrlFilterType::kTrueIfMatches, {}, {"alpha.test"},
      base::Time(), base::Time::Max(), "alpha.test"));
  EXPECT_FALSE(cache.Lookup(ar)); EXPECT_TRUE(cache.Lookup(br));
}

TEST_F(FirstPartyRetirementTest, ReportingRetirementWaitsForLoadAndPreservesOtherEndpoints) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kPartitionConnectionsByNetworkIsolationKey);
  base::SimpleTestClock clock;
  base::SimpleTestTickClock ticks;
  clock.SetNow(base::Time::Now()); ticks.SetNowTicks(base::TimeTicks::Now());
  net::MockPersistentReportingStore store;
  auto context = std::make_unique<net::TestReportingContext>(&clock, &ticks, net::ReportingPolicy(), &store);
  auto* cache = context->cache();
  auto service = net::ReportingService::CreateForTesting(std::move(context));
  const auto a = url::Origin::Create(GURL("https://alpha.test/"));
  const auto b = url::Origin::Create(GURL("https://beta.test/"));
  const auto cdn = url::Origin::Create(GURL("https://cdn.test/"));
  const net::SchemefulSite as(a), bs(b);
  const auto ak = net::NetworkAnonymizationKey::CreateFromFrameSite(as, as);
  const auto bk = net::NetworkAnonymizationKey::CreateFromFrameSite(bs, bs);
  const std::string header = R"({"max_age":86400,"endpoints":[{"url":"https://alpha.test/report"},{"url":"https://beta.test/report"}]})";
  service->ProcessReportToHeader(cdn, ak, header);
  service->ProcessReportToHeader(b, bk, header);
  const auto source = base::UnguessableToken::Create();
  service->SetDocumentReportingEndpoints(source, b,
      net::IsolationInfo::Create(net::IsolationInfo::RequestType::kOther, b, b,
                                  net::SiteForCookies::FromOrigin(b)),
      {{"alpha", "https://alpha.test/report"}, {"beta", "https://beta.test/report"}});
  base::test::TestFuture<bool> retired;
  service->RetireAlloyRecord(*net::AlloyNetworkRecordTarget::FromCanonicalDomain("alpha.test"), retired.GetCallback());
  EXPECT_FALSE(retired.IsReady());
  store.FinishLoading(true);
  ASSERT_TRUE(retired.Get());
  EXPECT_FALSE(cache->GetAllOrigins().contains(cdn));
  EXPECT_TRUE(cache->GetAllOrigins().contains(b));
  const auto endpoints = cache->GetV1ReportingEndpointsByOrigin();
  ASSERT_TRUE(endpoints.contains(b));
  ASSERT_EQ(1u, endpoints.at(b).size());
  EXPECT_EQ(GURL("https://beta.test/report"), endpoints.at(b).front().info.url);
  base::test::TestFuture<bool> every;
  service->RetireAlloyRecord(net::AlloyNetworkRecordTarget::EverySite(), every.GetCallback());
  ASSERT_TRUE(every.Get());
  EXPECT_TRUE(cache->GetAllOrigins().empty());
  EXPECT_TRUE(cache->GetV1ReportingEndpointsByOrigin().empty());
}

TEST_F(FirstPartyRetirementTest, NelRetirementWaitsForLoadAndRemovesTopSitePolicyOnly) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(net::features::kPartitionConnectionsByNetworkIsolationKey);
  net::MockPersistentNelStore store;
  auto service = net::NetworkErrorLoggingService::Create(&store);
  const net::SchemefulSite a(GURL("https://alpha.test/")), b(GURL("https://beta.test/"));
  const auto ak = net::NetworkAnonymizationKey::CreateFromFrameSite(a, a);
  const auto bk = net::NetworkAnonymizationKey::CreateFromFrameSite(b, b);
  const auto cdn = url::Origin::Create(GURL("https://cdn.test/"));
  for (const auto& key : {ak, bk}) service->OnHeader(key, cdn, net::IPAddress::IPv4Localhost(),
      R"({"report_to":"default","max_age":86400,"include_subdomains":true})");
  base::test::TestFuture<bool> retired;
  service->RetireAlloyRecord(*net::AlloyNetworkRecordTarget::FromCanonicalDomain("alpha.test"), retired.GetCallback());
  EXPECT_FALSE(retired.IsReady());
  store.FinishLoading(true);
  ASSERT_TRUE(retired.Get());
  const auto policies = service->GetPolicyKeysForTesting();
  EXPECT_FALSE(policies.contains({ak, cdn}));
  EXPECT_TRUE(policies.contains({bk, cdn}));
  base::test::TestFuture<bool> every;
  service->RetireAlloyRecord(net::AlloyNetworkRecordTarget::EverySite(), every.GetCallback());
  ASSERT_TRUE(every.Get());
  EXPECT_TRUE(service->GetPolicyKeysForTesting().empty());
}
}  // namespace
}  // namespace alloy::site_records
