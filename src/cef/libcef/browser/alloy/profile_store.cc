// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/include/alloy/alloy_profile.h"
#include "cef/include/alloy/alloy_request_context.h"

#include <algorithm>
#include <memory>
#include <atomic>
#include <mutex>
#include <optional>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "brave/alloy/site_records/encrypted_profile.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "brave/alloy/site_records/site_profile_configuration.h"
#include "brave/alloy/site_records/profile_filter_preferences.h"
#include "brave/alloy/site_records/record_cookie_store.h"
#include "brave/alloy/site_records/record_stores.h"
#include "brave/alloy/site_records/secret_service_key_source.h"
#include "brave/alloy/site_records/profile_auto_lock.h"
#include "brave/alloy/site_records/linux_lock_signals.h"
#include "base/callback_list.h"
#include "base/no_destructor.h"
#include "base/run_loop.h"
#include "components/dbus/thread_linux/dbus_thread_linux.h"
#include "base/files/file_util.h"
#include "base/numerics/safe_conversions.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/barrier_closure.h"
#include "base/task/thread_pool.h"
#include "base/task/bind_post_task.h"
#include "base/synchronization/waitable_event.h"
#include "base/threading/thread_restrictions.h"
#include "cef/libcef/browser/alloy/profile_settings.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/browser/browser_context.h"
#include "cef/libcef/browser/browser_host_base.h"
#include "cef/libcef/browser/browser_info_manager.h"
#include "cef/libcef/browser/browser_platform_delegate.h"
#include "cef/libcef/browser/chrome/chrome_browser_context.h"
#include "content/public/browser/web_contents.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "chrome/browser/net/profile_network_context_service.h"
#include "chrome/browser/net/profile_network_context_service_factory.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/history/history_service_factory.h"
#include "components/history/core/browser/history_service.h"
#include "components/prefs/pref_service.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "net/cookies/canonical_cookie.h"
#include "services/network/public/mojom/cookie_manager.mojom.h"
#include "content/public/browser/alloy_capture_view.h"
#include "content/public/browser/alloy_site_retirement.h"
#include "content/public/browser/alloy_network_retirement.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/storage_partition.h"
#include "content/browser/alloy_embedded_state.h"
#include "cef/libcef/common/api_version_util.h"
#include "third_party/icu/source/common/unicode/ustring.h"
#include "ui/views/widget/widget.h"
#include "url/gurl.h"

namespace {
namespace sr = alloy::site_records;

// How long the end of a profile waits for its open site stores. Before sleep
// time is short: Alloy takes no logind inhibitor, and this must stay well inside
// the 5 s that logind grants by default to all inhibitors together. Nothing else
// is in a hurry, and on a slow disk a new cookie takes longer than that: the end
// waits for as long as something is being written. Silence means a store hangs.
constexpr base::TimeDelta kSleepCloseLimit = base::Seconds(2);
constinit base::TimeDelta g_store_silence = base::Seconds(30);

alloy_keyring_result_t KeyringResult(sr::FileStatus status,
                                    const sr::SecretServiceKeySource& source) {
  if (status == sr::FileStatus::kOk) return ALLOY_KEYRING_OK;
  switch (source.result()) {
    case sr::KeyringResult::kUnavailable: return ALLOY_KEYRING_UNAVAILABLE;
    case sr::KeyringResult::kLocked: return ALLOY_KEYRING_LOCKED;
    case sr::KeyringResult::kMissing: return ALLOY_KEYRING_MISSING;
    case sr::KeyringResult::kOk:
    case sr::KeyringResult::kFailed: return ALLOY_KEYRING_FAILED;
  }
  return ALLOY_KEYRING_FAILED;
}

std::unique_ptr<sr::PasswordKeySource> PasswordSource(const CefString& password) {
  // Convert into one caller-sized buffer. CefString::ToString and the generic
  // shrinking string conversion helpers create freed, uncleansed UTF-8 copies.
  // ICU writes directly into this owned buffer and rejects malformed UTF-16.
  if (password.length() > static_cast<size_t>(std::numeric_limits<int32_t>::max() / 3)) {
    return nullptr;
  }
  std::vector<uint8_t> utf8(password.length() * 3 + 1, 0);
  int32_t length = 0;
  UErrorCode error = U_ZERO_ERROR;
  u_strToUTF8(reinterpret_cast<char*>(utf8.data()),
      static_cast<int32_t>(utf8.size()), &length,
      password.c_str(), static_cast<int32_t>(password.length()), &error);
  std::unique_ptr<sr::PasswordKeySource> source;
  if (U_SUCCESS(error)) {
    source = std::make_unique<sr::PasswordKeySource>(
        base::span(utf8).first(static_cast<size_t>(length)));
  }
  sr::Cleanse(utf8);
  return source;
}

// For a call that tells a wrong password from other failures: what is no text at all is
// like an empty one.
std::unique_ptr<sr::PasswordKeySource> PasswordSourceOrEmpty(const CefString& password) {
  auto source = PasswordSource(password);
  return source ? std::move(source)
                : std::make_unique<sr::PasswordKeySource>(base::span<const uint8_t>());
}

alloy_password_result_t PasswordResult(sr::PasswordChange change) {
  switch (change) {
    case sr::PasswordChange::kChanged: return ALLOY_PASSWORD_CHANGED;
    case sr::PasswordChange::kWrong: return ALLOY_PASSWORD_WRONG;
    case sr::PasswordChange::kLocked: return ALLOY_PASSWORD_LOCKED;
    case sr::PasswordChange::kFailed: return ALLOY_PASSWORD_FAILED;
    case sr::PasswordChange::kUncertain: return ALLOY_PASSWORD_UNCERTAIN;
  }
  return ALLOY_PASSWORD_FAILED;
}

class ExternalKeySource final : public sr::KeySource {
 public:
  explicit ExternalKeySource(CefRefPtr<AlloyKeySource> source)
      : source_(std::move(source)) {}
  sr::KeySourceKind kind() const override { return sr::KeySourceKind::kExternal; }
  sr::FileStatus Derive(const sr::KeySourceParameters& parameters,
                        sr::SecretKey* key) override {
    key->Clear();
    if (!source_ || parameters.kind != kind()) {
      return sr::FileStatus::kDenied;
    }
    sr::ObjectId output{};
    const bool success = source_->DeriveKey(parameters.salt.data(),
        parameters.salt.size(), output.data(), output.size());
    if (success) {
      *key = sr::SecretKey(output);
    }
    sr::Cleanse(output);
    return success ? sr::FileStatus::kOk : sr::FileStatus::kDenied;
  }
 private:
  CefRefPtr<AlloyKeySource> source_;
};

alloy_site_settings_result_t SettingsResult(sr::FileStatus status) {
  switch (status) {
    case sr::FileStatus::kOk: return ALLOY_SETTINGS_OK;
    case sr::FileStatus::kDenied:
    case sr::FileStatus::kCancelled: return ALLOY_SETTINGS_CANCELLED;
    case sr::FileStatus::kInvalid: return ALLOY_SETTINGS_INVALID;
    case sr::FileStatus::kBusy: return ALLOY_SETTINGS_CONFLICT;
    case sr::FileStatus::kIntegrity: return ALLOY_SETTINGS_INTEGRITY;
    default: return ALLOY_SETTINGS_IO;
  }
}

void RetireNativeHistory(content::BrowserContext* context,
                         const net::AlloyNetworkRecordTarget& target,
                         base::OnceCallback<void(bool)> done) {
  auto* profile = Profile::FromBrowserContext(context);
  auto* original = profile->GetOriginalProfile();
  if (original != profile) {
    const auto* input = sr::NativeProfileConfiguration::Get(*profile);
    const auto* parent = sr::NativeProfileConfiguration::Get(*original);
    if (!input || !parent || !input->SharesOwnerWith(*parent)) {
      std::move(done).Run(false); return;
    }
  }
  // Never construct a dormant history backend merely to delete a record.
  auto* service = HistoryServiceFactory::GetForProfileIfExists(
      profile, ServiceAccessType::EXPLICIT_ACCESS);
  if (!service) { std::move(done).Run(true); return; }
  service->RetireAlloyRecord(target, std::move(done));
}

// Destroys a browser whose site may no longer be open. DoClose can't refuse:
// the page goes now, and the window CEF created for it closes as well. A Views
// window belongs to the embedder and can hold other browsers, so there DoClose
// still decides about the window, but never about the page.
void RetireBrowser(CefRefPtr<CefBrowserHostBase> browser) {
  CEF_REQUIRE_UIT();
  base::WeakPtr<views::Widget> window;
  if (browser->is_views_hosted()) {
    auto client = browser->GetClient();
    auto handler = client ? client->GetLifeSpanHandler() : nullptr;
    const bool keep_window = handler && handler->DoClose(browser.get());
    if (!browser->platform_delegate()) return;  // Destroyed inside DoClose.
    auto* widget = browser->platform_delegate()->GetWindowWidget();
    if (widget && !keep_window) window = widget->GetWeakPtr();
  } else if (!browser->IsWindowless()) {
    // Only posts the close; the window goes once the platform delivers it.
    browser->platform_delegate()->CloseHostWindow();
  }
  // End capture as view-closed before the documents retire.
  if (auto* contents = browser->GetWebContents()) content::CloseAlloyCaptureView(*contents);
  browser->DestroyBrowser();
  // An embedder's CanClose() sees a finished browser and lets the window go.
  if (window && !window->IsClosed()) window->Close();
}

// The contexts of one profile, for work with several steps. Each step asks
// content::LivingAlloyContext() again.
using NativeContexts = std::vector<base::WeakPtr<content::BrowserContext>>;

bool BelongsTo(content::BrowserContext* context, const sr::SitePrefStore* prefs) {
  const auto* input = context ? sr::NativeProfileConfiguration::Get(*context) : nullptr;
  return input && sr::GetSiteProfileSettings(*input).get() == prefs;
}
NativeContexts ContextsOf(const sr::SitePrefStore* prefs) {
  CEF_REQUIRE_UIT();
  NativeContexts native;
  for (auto* context : CefBrowserContext::GetAll())
    if (auto* native_context = context->AsBrowserContext(); BelongsTo(native_context, prefs))
      native.push_back(native_context->GetWeakPtr());
  return native;
}
base::RepeatingCallback<bool(const url::Origin&)> OwnerOf(net::AlloyNetworkRecordTarget target) {
  return base::BindRepeating([](const net::AlloyNetworkRecordTarget& target, const url::Origin& origin) {
    return target.Owns(origin);
  }, std::move(target));
}
void RetireBrowserOf(content::WebContents* contents) {
  auto browser = CefBrowserHostBase::GetBrowserForContents(contents);
  CHECK(browser); RetireBrowser(std::move(browser));
}

void RetireNativeState(scoped_refptr<sr::SitePrefStore> prefs,
                       scoped_refptr<sr::RecordStores> stores,
                       const net::AlloyNetworkRecordTarget& target,
                       sr::SitePrefStore::Completion done) {
  CEF_REQUIRE_UIT();
  // Last step: native owners have let go of the site, and none of its encrypted
  // stores is open any more. Their keys are already gone, so nothing is saved.
  // When a lock gives up on a store, the deletion ends as cancelled. An I/O error
  // would close the settings journal too, and lose what the lock still saves.
  done = base::BindOnce([](scoped_refptr<sr::RecordStores> stores, net::AlloyNetworkRecordTarget target,
                           sr::SitePrefStore::Completion done, sr::FileStatus status) {
    target.Match(
        [&](const std::string& domain) {
          const auto site = sr::RecordPrincipalForHost(domain);
          stores->Retire(site, url::Origin::Create(site), base::BindOnce(
              [](sr::SitePrefStore::Completion done, sr::FileStatus status, bool closed) {
                if (!closed && status == sr::FileStatus::kOk) status = sr::FileStatus::kCancelled;
                std::move(done).Run(status);
              }, std::move(done), status));
        },
        // Encrypted stores belong to records. Each one has closed with its own.
        [&] { std::move(done).Run(status); });
  }, std::move(stores), target, std::move(done));
  NativeContexts native;
  // An app that only drops its context does not cancel the deletion.
  std::vector<CefBrowserContext::Hold> holds;
  for (auto* context : CefBrowserContext::GetAll()) {
    auto* browser_context = context->AsBrowserContext();
    if (!BelongsTo(browser_context, prefs.get())) continue;
    prefs->DeferNativeRetirementNotification(
        content::BeginAlloyFirstPartyRetirement(*browser_context, target));
    native.push_back(browser_context->GetWeakPtr());
    holds.emplace_back(*context);
  }
  auto success = std::make_shared<bool>(true);
  // One completion from each site owner and each network owner, plus the
  // commit-iteration gate. A synchronous drain cannot release our holds.
  auto completed = base::BarrierClosure(native.size() * 2 + 1, base::BindOnce(
      [](std::vector<CefBrowserContext::Hold> holds,
         NativeContexts contexts, net::AlloyNetworkRecordTarget target, std::shared_ptr<bool> success,
         sr::SitePrefStore::Completion done) {
        // No clear while old writers can still refill a context-wide backend.
        // Keep replacement admission closed until native completion AND the
        // coordinator's FinishRecordDeletion/publication, not just scheduling.
        auto removed = base::BarrierClosure(contexts.size() * 2, base::BindOnce(
            [](std::vector<CefBrowserContext::Hold>, NativeContexts contexts,
               std::shared_ptr<bool> success, sr::SitePrefStore::Completion done) {
              // What an ended context could not answer any more is no I/O error.
              std::move(done).Run(*success ? sr::FileStatus::kOk
                  : std::ranges::all_of(contexts, &content::LivingAlloyContext) ? sr::FileStatus::kIo
                                                           : sr::FileStatus::kCancelled);
            }, std::move(holds), contexts, success, std::move(done)));
        for (const auto& weak : contexts) {
          auto result = base::BindRepeating([](std::shared_ptr<bool> success,
                                               base::RepeatingClosure removed, bool ok) {
            *success = *success && ok; removed.Run();
          }, success, removed);
          auto* context = content::LivingAlloyContext(weak);
          if (!context) { result.Run(false); result.Run(false); continue; }
          RetireNativeHistory(context, target, result);
          content::RetireAlloyFirstPartyStores(context, target, result);
        }
      }, std::move(holds), native, target, success, std::move(done)));
  auto owns = OwnerOf(target);
  auto close = base::BindRepeating(&RetireBrowserOf);
  auto networks = std::make_shared<std::vector<base::OnceClosure>>();
  auto sites = std::make_shared<std::vector<base::OnceClosure>>();
  auto prepared = base::BarrierClosure(native.size() + 1, base::BindOnce(
      [](NativeContexts contexts, net::AlloyNetworkRecordTarget target,
         std::shared_ptr<std::vector<base::OnceClosure>> networks,
         std::shared_ptr<std::vector<base::OnceClosure>> sites,
         base::OnceClosure committed) {
        auto network_commits = std::move(*networks);
        auto site_commits = std::move(*sites);
        for (auto& commit : network_commits) std::move(commit).Run();
        for (const auto& weak : contexts)
          if (auto* context = content::LivingAlloyContext(weak))
            content::RevokeAlloyEmbeddedState(*context, target);
        for (auto& commit : site_commits) std::move(commit).Run();
        std::move(committed).Run();
      }, native, target, networks, sites, completed));
  // Capture/retain every original network endpoint before document preparation
  // shuts down CUT admission. No native commit runs during either prepare pass.
  for (const auto& context : native) {
    content::PrepareAlloyNetworkServiceRetirement(context.get(), target,
        base::BindOnce([](std::shared_ptr<std::vector<base::OnceClosure>> networks,
                          base::OnceClosure prepared, base::OnceClosure commit) {
          networks->push_back(std::move(commit)); std::move(prepared).Run();
        }, networks, prepared),
        base::BindOnce([](std::shared_ptr<bool> success,
                          base::OnceClosure completed, bool ok) {
          *success = *success && ok; std::move(completed).Run();
        }, success, completed));
  }
  for (const auto& context : native) sites->push_back(content::PrepareAlloySiteRetirement(context.get(), owns, close,
      base::BindOnce([](scoped_refptr<sr::SitePrefStore> prefs, std::shared_ptr<bool> success,
                       base::OnceClosure completed, bool ok, base::OnceClosure publication) {
        prefs->DeferNativeRetirementNotification(std::move(publication));
        *success = *success && ok; std::move(completed).Run();
      }, prefs, success, completed)));
  // This final gate also covers the no-context / synchronous-prepare cases.
  prepared.Run();
}

class SettingsOwner final : public CefBaseRefCounted {
 public:
  SettingsOwner(std::shared_ptr<sr::RecordFileSystem> files,
                scoped_refptr<base::SequencedTaskRunner> runner,
                base::RepeatingCallback<bool()> admitted, base::RepeatingClosure fail_closed)
      : files_(std::move(files)), runner_(std::move(runner)), admitted_(std::move(admitted)),
        fail_closed_(std::move(fail_closed)) {
    prefs_ = base::MakeRefCounted<sr::SitePrefStore>(files_,
        base::BindRepeating(&SettingsOwner::OnError, weak_factory_.GetWeakPtr()), runner_, admitted_);
    prefs_->SetAdmitDeletedSites(base::BindRepeating(
        [](base::WeakPtr<SettingsOwner> owner, std::vector<std::string> domains, base::OnceClosure done) {
          if (owner) owner->Readmit(domains, std::move(done));
          else std::move(done).Run();
        }, weak_factory_.GetWeakPtr()));
    stores_ = base::MakeRefCounted<sr::RecordStores>(files_, base::BindPostTask(
        CEF_TASK_RUNNER<CEF_UIT>(),
        base::BindRepeating(&SettingsOwner::OnError, weak_factory_.GetWeakPtr())));
    cookies_ = base::MakeRefCounted<sr::RecordCookieStore>(stores_);
    // Damage of the profile itself ends it whoever finds it, also when no store reports
    // it. Damage of a site costs that site.
    files_->SetFailureObserver([post = base::BindPostTask(CEF_TASK_RUNNER<CEF_UIT>(),
        base::BindRepeating(&SettingsOwner::OnError, weak_factory_.GetWeakPtr()))](sr::FileStatus status) {
      post.Run(status);
    });
    files_->SetDamageObserver([post = base::BindPostTask(CEF_TASK_RUNNER<CEF_UIT>(),
        base::BindRepeating(&SettingsOwner::OnSiteDamaged, weak_factory_.GetWeakPtr()))](const std::string& domain) {
      post.Run(domain);
    });
  }
  ~SettingsOwner() override {
    CEF_REQUIRE_UIT(); prefs_->Invalidate();
    if (filters_) filters_->Close({});
  }
  bool Matches(const std::shared_ptr<sr::RecordFileSystem>& files) const { return files == files_; }
  bool navigation_open() const { return !retiring_; }
  void StopNavigations() { CEF_REQUIRE_UIT(); retiring_ = true; }
  std::function<void()> DecayHandler() {
    auto post = base::BindPostTask(CEF_TASK_RUNNER<CEF_UIT>(), base::BindRepeating(
        &SettingsOwner::RunDecay, weak_factory_.GetWeakPtr()));
    return [post] { post.Run(); };
  }
  scoped_refptr<sr::SitePrefStore> prefs() const { return prefs_; }
  scoped_refptr<sr::RecordStores> stores() const { return stores_; }
  scoped_refptr<sr::RecordCookieStore> cookies() const { return cookies_; }
  sr::FileStatus failure() const { return failure_; }
  std::vector<std::string> refused_sites() const {
    std::vector<std::string> sites;
    for (const auto& [domain, refusal] : refused_) sites.push_back(domain);
    return sites;
  }
  // This runs inside a navigation observer, and ending the document destroys its tab.
  void OnRefusedDocument(const std::string& domain) {
    if (const auto found = refused_.find(domain); found != refused_.end())
      CEF_POST_TASK(CEF_UIT, base::BindOnce(&SettingsOwner::EndDocuments, weak_factory_.GetWeakPtr(),
                                           domain, found->second));
  }
  // The native part of deleting one site or all.
  base::RepeatingCallback<void(const net::AlloyNetworkRecordTarget&, sr::SitePrefStore::Completion)>
  Teardown() {
    return base::BindRepeating(&RetireNativeState, prefs_, stores_);
  }
  // For one address. One that is no site is refused.
  base::RepeatingCallback<void(GURL, sr::SitePrefStore::Completion)> SiteTeardown() {
    return base::BindRepeating(
        [](const base::RepeatingCallback<void(const net::AlloyNetworkRecordTarget&,
                                              sr::SitePrefStore::Completion)>& teardown,
           GURL site, sr::SitePrefStore::Completion done) {
          const auto target = net::AlloyNetworkRecordTarget::FromPrincipal(site, url::Origin::Create(site));
          if (target) teardown.Run(*target, std::move(done));
          else std::move(done).Run(sr::FileStatus::kInvalid);
        }, Teardown());
  }
  // A store that does not close in time loses what it had not saved. The lock
  // goes on and reports that, because keeping the keys would be worse.
  void CloseStores(base::OnceClosure done) {
    CEF_REQUIRE_UIT();
    closing_stores_ = true;
    auto closed = base::BindOnce(
        [](CefRefPtr<SettingsOwner> owner, base::OnceClosure done, bool closed) {
          if (!closed && owner->failure_ == sr::FileStatus::kOk) owner->failure_ = sr::FileStatus::kIo;
          std::move(done).Run();
        }, CefRefPtr<SettingsOwner>(this), std::move(done));
    if (hurry_) stores_->CloseAll(kSleepCloseLimit, std::move(closed));
    else stores_->CloseAllWhileWriting(g_store_silence, std::move(closed));
  }
  // The system goes to sleep while the stores close, or before they begin to.
  void Hurry() {
    CEF_REQUIRE_UIT();
    if (std::exchange(hurry_, true) || !closing_stores_) return;
    // Whichever limit ends first ends the wait for all.
    stores_->CloseAll(kSleepCloseLimit, base::DoNothing());
  }
  using FiltersReady = sr::ProfileFilterPreferences::Loaded;
  void PrepareFilters(FiltersReady ready) {
    CEF_REQUIRE_UIT();
    // Enforce asynchronous delivery at the callback boundary, including storage
    // creation failure and a refused Load task during shutdown.
    ready = base::BindPostTask(CEF_TASK_RUNNER<CEF_UIT>(), std::move(ready));
    if (filters_ && filters_->available()) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce(
          [](scoped_refptr<sr::ProfileFilterPreferences> filters, FiltersReady ready) {
            const auto status = filters->available() ? sr::FileStatus::kOk : sr::FileStatus::kCancelled;
            std::move(ready).Run(status, status == sr::FileStatus::kOk ? filters : nullptr);
          }, filters_, std::move(ready)));
      return;
    }
    filters_ready_.push_back(std::move(ready));
    if (filters_loading_) return;
    std::shared_ptr<sr::ProfileFilterStorage> storage;
    const auto status = sr::ProfileFilterStorage::Create(files_,
        files_->ProfileCapability(sr::StorePurpose::kProfileCustomFilters), &storage);
    if (status != sr::FileStatus::kOk) { FiltersLoaded(status, nullptr); return; }
    filters_loading_ = true;
    sr::ProfileFilterPreferences::Load(storage, runner_,
        base::BindRepeating(&SettingsOwner::OnError, weak_factory_.GetWeakPtr()),
        base::BindOnce([](CefRefPtr<SettingsOwner> owner, sr::FileStatus status,
                          scoped_refptr<sr::ProfileFilterPreferences> filters) {
          owner->FiltersLoaded(status, std::move(filters));
        }, CefRefPtr<SettingsOwner>(this)), admitted_);
  }
  void CloseCaches(base::OnceClosure done) {
    CEF_REQUIRE_UIT();
    // Native keyed services/constructors must release borrowed values first.
    // Prepared-only inputs are also covered: their retained filter cache must
    // be wiped even though no native service ever consumed it.
    prefs_->CloseNativeCacheAsync(base::BindOnce(
        [](CefRefPtr<SettingsOwner> owner, base::OnceClosure done) {
          if (!owner->filters_) { if (done) std::move(done).Run(); return; }
          owner->filters_->Close(base::BindOnce(
              [](CefRefPtr<SettingsOwner> owner, base::OnceClosure done, sr::FileStatus status) {
                if (status != sr::FileStatus::kOk && owner->failure_ == sr::FileStatus::kOk)
                  owner->failure_ = status;
                if (done) std::move(done).Run();
              }, owner, std::move(done)));
        }, CefRefPtr<SettingsOwner>(this), std::move(done)));
  }
 private:
  void RunDecay() {
    CEF_REQUIRE_UIT();
    if (decay_running_ || !files_->unlocked() || !admitted_.Run()) return;
    decay_running_ = true;
    DecayNext();
  }
  void DecayNext() {
    prefs_->DecayNextAsync(SiteTeardown(), base::BindOnce(
        [](base::WeakPtr<SettingsOwner> owner, sr::FileStatus status, bool deleted) {
          if (!owner) return;
          if (status == sr::FileStatus::kOk && deleted) owner->DecayNext();
          else {
            owner->decay_running_ = false;
            if (status != sr::FileStatus::kOk && status != sr::FileStatus::kCancelled &&
                status != sr::FileStatus::kDenied) owner->OnError(status);
          }
        }, weak_factory_.GetWeakPtr()));
  }
  void FiltersLoaded(sr::FileStatus status, scoped_refptr<sr::ProfileFilterPreferences> filters) {
    CEF_REQUIRE_UIT(); filters_loading_ = false;
    if (status == sr::FileStatus::kOk) filters_ = std::move(filters);
    auto callbacks = std::move(filters_ready_);
    for (auto& callback : callbacks) {
      const auto result = status == sr::FileStatus::kOk && (!filters_ || !filters_->available()) ?
          sr::FileStatus::kCancelled : status;
      std::move(callback).Run(result, result == sr::FileStatus::kOk ? filters_ : nullptr);
    }
  }
  // The record of this site is closed, and without what it holds the site would look like
  // one that was never visited. So nothing may reach it: first its requests are refused,
  // from other sites too, then its documents end, and only then the cookie jar, which
  // answers for all sites together, is told that there is nothing to wait for.
  void OnSiteDamaged(const std::string& domain) {
    CEF_REQUIRE_UIT();
    const auto [refusal, first] = refused_.try_emplace(domain, base::UnguessableToken::Create());
    if (!first) return;
    RefreshRefusedSites(base::BindOnce(&SettingsOwner::EndDocuments, weak_factory_.GetWeakPtr(),
                                       domain, refusal->second));
  }
  // The user can delete the site between any two steps, and its new record can be damaged
  // too. Then the steps of the first time say nothing about the second.
  bool StillRefused(const std::string& domain, const base::UnguessableToken& refusal) const {
    const auto found = refused_.find(domain);
    return found != refused_.end() && found->second == refusal;
  }
  void RefreshRefusedSites(base::OnceClosure done) {
    const auto native = ContextsOf(prefs_.get());
    auto refreshed = base::BarrierClosure(native.size(), std::move(done));
    for (const auto& weak : native) {
      if (auto* context = content::LivingAlloyContext(weak))
        ProfileNetworkContextServiceFactory::GetForContext(context)->RefreshAlloyRefusedSites(refreshed);
      else refreshed.Run();
    }
  }
  void EndDocuments(const std::string& domain, const base::UnguessableToken& refusal) {
    CEF_REQUIRE_UIT();
    if (!StillRefused(domain, refusal)) return;
    const auto target = net::AlloyNetworkRecordTarget::FromCanonicalDomain(domain);
    CHECK(target);
    const auto native = ContextsOf(prefs_.get());
    auto ended = base::BarrierClosure(native.size(), base::BindOnce(
        [](base::WeakPtr<SettingsOwner> owner, const std::string& domain,
           const base::UnguessableToken& refusal) {
          if (owner && owner->StillRefused(domain, refusal)) owner->cookies_->LeaveOut(domain);
        }, weak_factory_.GetWeakPtr(), domain, refusal));
    for (const auto& weak : native) {
      // Ending a page can let go of the last user of a context.
      if (auto* context = content::LivingAlloyContext(weak))
        content::EndAlloySiteDocuments(context, OwnerOf(*target), base::BindRepeating(&RetireBrowserOf), ended);
      else ended.Run();
    }
  }
  // Deleted sites, whether they were damaged or not. A new record of each can be opened, so
  // nothing that it stores from now on is lost. `done` runs when a request to them is admitted
  // everywhere.
  void Readmit(const std::vector<std::string>& domains, base::OnceClosure done) {
    bool refused = false;
    for (const auto& domain : domains) {
      if (!refused_.erase(domain)) continue;
      cookies_->Readmit(domain);
      refused = true;
    }
    if (refused) RefreshRefusedSites(std::move(done));
    else std::move(done).Run();
  }
  /// Route genuine settings faults through profile teardown, not ordinary write refusals.
  void OnError(sr::FileStatus status) {
    CEF_REQUIRE_UIT();
    if (sr::IsAdmissionRefusal(status)) return;
    if (failure_ == sr::FileStatus::kOk) failure_ = status;
    // Storage failures use the same profile barrier, never wipe underneath a
    // live WebContents or a native service borrowing this generation's cache.
    CEF_POST_TASK(CEF_UIT, fail_closed_);
  }
  const std::shared_ptr<sr::RecordFileSystem> files_;
  const scoped_refptr<base::SequencedTaskRunner> runner_;
  const base::RepeatingCallback<bool()> admitted_;
  const base::RepeatingClosure fail_closed_;
  scoped_refptr<sr::SitePrefStore> prefs_;
  scoped_refptr<sr::RecordStores> stores_;
  scoped_refptr<sr::RecordCookieStore> cookies_;
  scoped_refptr<sr::ProfileFilterPreferences> filters_;
  bool filters_loading_ = false;
  bool decay_running_ = false;
  std::vector<FiltersReady> filters_ready_;
  sr::FileStatus failure_ = sr::FileStatus::kOk;
  // Sites whose record is damaged, until it is deleted. Each refusal has its own name.
  std::map<std::string, base::UnguessableToken> refused_;
  bool retiring_ = false;
  bool hurry_ = false;
  bool closing_stores_ = false;
  base::WeakPtrFactory<SettingsOwner> weak_factory_{this};
  IMPLEMENT_REFCOUNTING_DELETE_ON_UIT(SettingsOwner);
};

constexpr int kEngineLockTriggers = (1 << ALLOY_LOCK_BROWSER_CLOSE) | (1 << ALLOY_LOCK_IDLE);

// One reconciled producer per process/session, not one NameOwnerChanged handler
// per profile on the shared D-Bus proxies. It contains no profile or key state.
class SystemLockSource final : public CefContext::Observer {
 public:
  static SystemLockSource& Get() {
    static base::NoDestructor<SystemLockSource> source;
    return *source;
  }
  void Start() {
    if (signals_ || !CONTEXT_STATE_VALID()) return;
    CefContext::Get()->AddObserver(this);
    signals_ = std::make_unique<sr::LinuxLockSignals>(
        dbus_thread_linux::GetSharedSystemBus(), dbus_thread_linux::GetSharedSessionBus(),
        base::BindRepeating([](sr::ProfileLockReason reason) { Get().events.Notify(reason); }),
        base::BindRepeating([](int mask) { Get().available.Notify(mask | kEngineLockTriggers); }));
    signals_->Start();
  }
  int mask() const { return kEngineLockTriggers | (signals_ ? signals_->available() : 0); }
  void OnContextDestroyed() override {
    signals_.reset();
    CefContext::Get()->RemoveObserver(this);
  }
  base::RepeatingCallbackList<void(sr::ProfileLockReason)> events;
  base::RepeatingCallbackList<void(int)> available;
 private:
  std::unique_ptr<sr::LinuxLockSignals> signals_;
};

// Runtime state is UI-owned, while the profile's blocking crypto/file lifecycle
// remains on its sequenced runner. Timer/signal callbacks hold weak runtime
// references, never a profile -> callback -> profile reference cycle.
struct ProfileRuntime final : public CefContext::Observer,
                              public std::enable_shared_from_this<ProfileRuntime> {
  ProfileRuntime(std::shared_ptr<sr::EncryptedProfile> profile,
                 std::shared_ptr<std::atomic<bool>> pending,
                 scoped_refptr<base::SequencedTaskRunner> runner)
      : profile(std::move(profile)), pending(std::move(pending)), runner(std::move(runner)) {}
  ~ProfileRuntime() override {
    if (!closed) { CEF_REQUIRE_UIT(); }
    if (observing) CefContext::Get()->RemoveObserver(this);
    // Last-reference release must never durably lock a coordinator on UI.
    runner->PostTask(FROM_HERE, base::BindOnce([](std::shared_ptr<sr::EncryptedProfile>) {}, std::move(profile)));
  }
  void Initialize() {
    CEF_REQUIRE_UIT();
    auto weak = weak_from_this();
    automatic = std::make_unique<sr::ProfileAutoLock>(base::BindRepeating(
        [](std::weak_ptr<ProfileRuntime> weak) {
          auto self = weak.lock();
          auto files = self && !self->pending->load() ? self->profile->files() : nullptr;
          if (!files || !files->unlocked()) return base::UnguessableToken();
          if (self->idle_files.lock() != files) {
            self->idle_files = files;
            self->idle_generation = base::UnguessableToken::Create();
          }
          return self->idle_generation;
        }, weak), base::BindRepeating([](std::weak_ptr<ProfileRuntime> weak, sr::ProfileLockReason reason) {
          if (auto self = weak.lock()) self->AutomaticLock(reason);
        }, weak));
    auto& source = SystemLockSource::Get();
    // Subscribe before starting initial-state reads.
    signal_subscription = source.events.Add(base::BindRepeating(
        [](std::weak_ptr<ProfileRuntime> weak, sr::ProfileLockReason reason) {
          auto self = weak.lock();
          if (!self) return;
          // Whatever has begun this lock or quit, and also if the app does not want
          // sleep to begin one: there is no time left for the stores.
          if (reason == sr::ProfileLockReason::kSleep && self->ui_lock_in_flight && self->settings)
            self->settings->Hurry();
          self->automatic->SystemSignal(reason);
        }, weak));
    available_subscription = source.available.Add(base::BindRepeating(
        [](std::weak_ptr<ProfileRuntime> weak, int mask) {
          if (auto self = weak.lock(); self && self->handler) {
            auto handler = self->handler; handler->OnLockTriggersChanged(mask);
          }
        }, weak));
    if (CONTEXT_STATE_VALID()) {
      observing = true; CefContext::Get()->AddObserver(this); source.Start();
    }
  }
  void AutomaticLock(sr::ProfileLockReason reason) {
    if (reason == sr::ProfileLockReason::kSleep && settings) settings->Hurry();
    if (profile->state() == sr::ProfileState::kLocked || pending->exchange(true)) return;
    if (!StartLock(reason, true, {})) *pending = false;
  }
  bool StartLock(sr::ProfileLockReason reason, bool retry_busy,
                  base::OnceCallback<void(sr::FileStatus)> completion) {
    CEF_REQUIRE_UIT();
    if (ui_lock_in_flight) {
      if (completion) lock_waiters.push_back(std::move(completion));
      return true;
    }
    // This entry can run inside any native observer or embedder callback. Cut
    // navigation admission now, but never destroy that callback's owner inline.
    if (settings) settings->StopNavigations();
    ui_lock_in_flight = true;
    if (base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
        base::BindOnce(&ProfileRuntime::BeginLockTeardown, shared_from_this(),
                       reason, retry_busy, std::move(completion)))) return true;
    ui_lock_in_flight = false;
    return false;
  }
  void BeginLockTeardown(sr::ProfileLockReason reason, bool retry_busy,
                         base::OnceCallback<void(sr::FileStatus)> completion) {
    CEF_REQUIRE_UIT();
    if (!settings) {
      WipeKeys(reason, retry_busy, std::move(completion));
      return;
    }
    // Navigation and native service admission are distinct boundaries. Existing
    // observers and service destructors retain their original admitted settings.
    // Destroying the browsers can let go of the last user of a context.
    std::vector<CefBrowserContext::Hold> contexts;
    std::vector<base::WeakPtr<sr::NativeProfileConfiguration>> native;
    std::vector<CefRefPtr<CefBrowserHostBase>> browsers;
    for (auto* context : CefBrowserContext::GetAll()) {
      auto* browser_context = context->AsBrowserContext();
      auto* input = browser_context ? sr::NativeProfileConfiguration::Get(*browser_context) : nullptr;
      if (!input || sr::GetSiteProfileSettings(*input) != settings->prefs()) continue;
      contexts.emplace_back(*context);
      native.push_back(input->GetWeakPtr());
      for (const auto& info : CefBrowserInfoManager::GetInstance()->GetBrowserInfoList()) {
        auto browser = info->browser();
        auto* contents = browser ? browser->GetWebContents() : nullptr;
        if (contents && contents->GetBrowserContext() == browser_context) browsers.push_back(browser);
      }
    }
    // Security retirement is not an embedder-vetoable window-close request.
    for (const auto& browser : browsers) if (browser->GetWebContents()) browser->DestroyBrowser();
    for (const auto& context : contexts)
      static_cast<ChromeBrowserContext*>(context.get())->RetireForProfileLock();
    contexts.clear();
    AwaitNativeTeardown(std::move(native), reason, retry_busy, std::move(completion));
  }
  void AwaitNativeTeardown(std::vector<base::WeakPtr<sr::NativeProfileConfiguration>> native,
                           sr::ProfileLockReason reason, bool retry_busy,
                           base::OnceCallback<void(sr::FileStatus)> completion) {
    std::erase_if(native, [](const auto& input) { return !input; });
    if (!native.empty()) {
      retry.Start(FROM_HERE, base::Milliseconds(10), base::BindOnce(
          &ProfileRuntime::AwaitNativeTeardown, shared_from_this(), std::move(native),
          reason, retry_busy, std::move(completion)));
      return;
    }
    // The contexts are gone. Their site stores close on other sequences and
    // still need the keys to save what was committed.
    settings->CloseStores(base::BindOnce(&ProfileRuntime::FlushSettings, shared_from_this(),
                                         reason, retry_busy, std::move(completion)));
  }
  void FlushSettings(sr::ProfileLockReason reason, bool retry_busy,
                     base::OnceCallback<void(sr::FileStatus)> completion) {
    // Native consumers have sent their teardown notifications. Drain the same
    // write journal before closing cache/service admission and wiping keys.
    settings->prefs()->FlushAsync(base::BindOnce(
        [](std::shared_ptr<ProfileRuntime> self, sr::ProfileLockReason reason,
           bool retry_busy, base::OnceCallback<void(sr::FileStatus)> completion, sr::FileStatus status) {
          self->flush_status = status;
          self->settings->CloseCaches(base::BindOnce(
              [](std::shared_ptr<ProfileRuntime> self, sr::ProfileLockReason reason,
                 bool retry_busy, base::OnceCallback<void(sr::FileStatus)> completion) {
                *self->services_admitted = false;
                self->WipeKeys(reason, retry_busy, std::move(completion));
              }, self, reason, retry_busy, std::move(completion)));
        }, shared_from_this(), reason, retry_busy, std::move(completion)));
  }
  void WipeKeys(sr::ProfileLockReason reason, bool retry_busy,
                base::OnceCallback<void(sr::FileStatus)> completion) {
    auto self = shared_from_this();
    auto ui = base::SingleThreadTaskRunner::GetCurrentDefault();
    auto replies = base::SplitOnceCallback(base::BindOnce(
        [](std::shared_ptr<ProfileRuntime> self, sr::ProfileLockReason reason,
           bool retry_busy, base::OnceCallback<void(sr::FileStatus)> completion, sr::FileStatus status) {
          self->FinishLock(reason, retry_busy, status, std::move(completion));
        }, self, reason, retry_busy, std::move(completion)));
    if (!runner->PostTask(FROM_HERE, base::BindOnce(
        [](std::shared_ptr<ProfileRuntime> self, scoped_refptr<base::SingleThreadTaskRunner> ui,
           base::OnceCallback<void(sr::FileStatus)> reply) {
          const auto result = self->profile->Lock();
          ui->PostTask(FROM_HERE, base::BindOnce(std::move(reply), result));
        }, self, ui, std::move(replies.first))))
      std::move(replies.second).Run(sr::FileStatus::kCancelled);
  }
  void FinishLock(sr::ProfileLockReason reason, bool retry_busy, sr::FileStatus result,
                  base::OnceCallback<void(sr::FileStatus)> completion) {
    CEF_REQUIRE_UIT();
    if (retry_busy && result == sr::FileStatus::kBusy) {
      // Lock has cancelled the original unlock. Keep admission closed until
      // its provider returns and every temporary key is wiped, then acknowledge.
      retry.Start(FROM_HERE, base::Milliseconds(10), base::BindOnce(
          [](std::shared_ptr<ProfileRuntime> self, sr::ProfileLockReason reason,
             base::OnceCallback<void(sr::FileStatus)> completion) {
            self->WipeKeys(reason, true, std::move(completion));
          }, shared_from_this(), reason, std::move(completion)));
      return;
    }
    auto completed = base::BindOnce(
        [](std::shared_ptr<ProfileRuntime> self, sr::ProfileLockReason reason,
           sr::FileStatus result, base::OnceCallback<void(sr::FileStatus)> completion) {
          auto joined = std::move(self->lock_waiters);
          auto shutdown_done = std::move(self->shutdown_done);
          if (result == sr::FileStatus::kOk && self->settings &&
              self->settings->failure() != sr::FileStatus::kOk) result = self->settings->failure();
          if (result == sr::FileStatus::kOk) result = self->flush_status;
          self->settings = nullptr;
          self->services_admitted.reset();
          self->flush_status = sr::FileStatus::kOk;
          self->has_settings = false;
          self->ui_lock_in_flight = false;
          *self->pending = false;
          auto handler = self->handler;
          if (handler) handler->OnLocked(static_cast<alloy_profile_lock_reason_t>(reason), SettingsResult(result));
          if (completion) std::move(completion).Run(result);
          for (auto& waiter : joined) std::move(waiter).Run(result);
          if (shutdown_done) std::move(shutdown_done).Run();
        }, shared_from_this(), reason, result, std::move(completion));
    CEF_POST_TASK(CEF_UIT, std::move(completed));
  }
  void StartBrowserCloseLockWhenIdle() {
    CEF_REQUIRE_UIT();
    if (pending->exchange(true)) {
      // Only a UI-owned transition reaches FinishLock and resolves shutdown_done.
      // A standalone Lock may even have started before this runtime existed.
      if (!ui_lock_in_flight) retry.Start(FROM_HERE, base::Milliseconds(10),
          base::BindOnce(&ProfileRuntime::StartBrowserCloseLockWhenIdle, shared_from_this()));
      return;
    }
    if (!StartLock(sr::ProfileLockReason::kBrowserClose, true, {})) {
      *pending = false;
      if (shutdown_done) std::move(shutdown_done).Run();
    }
  }
  void OnContextDestroyed() override {
    CEF_REQUIRE_UIT();
    if (observing) CefContext::Get()->RemoveObserver(this);
    observing = false;
    available_subscription = {};
    // A last-reference release may already have posted deletion to UI. In that
    // case the queued deleter, not this observer, owns the final blocking lock.
    auto keepalive = weak_from_this().lock();
    if (!keepalive) {
      automatic.reset(); signal_subscription = {};
      closed = true;
      return;
    }
    // CefShutdown must not return with an externally retained unlocked profile.
    // UI is still pumping here and native retirement already uses event fences.
    base::RunLoop finished(base::RunLoop::Type::kNestableTasksAllowed);
    shutdown_done = finished.QuitClosure();
    StartBrowserCloseLockWhenIdle();
    // Sleep cuts this lock short, too, so the signals stay until it is done.
    finished.Run();
    automatic.reset(); signal_subscription = {};
    handler = nullptr;
    closed = true;
  }
  std::shared_ptr<sr::EncryptedProfile> profile;
  const std::shared_ptr<std::atomic<bool>> pending;
  const scoped_refptr<base::SequencedTaskRunner> runner;
  CefRefPtr<SettingsOwner> settings;
  std::shared_ptr<std::atomic<bool>> services_admitted;
  std::weak_ptr<sr::RecordFileSystem> idle_files;
  base::UnguessableToken idle_generation;
  sr::FileStatus flush_status = sr::FileStatus::kOk;
  std::atomic<bool> has_settings{false};
  CefRefPtr<AlloyProfileLockHandler> handler;
  std::unique_ptr<sr::ProfileAutoLock> automatic;
  base::CallbackListSubscription signal_subscription, available_subscription;
  base::OneShotTimer retry;
  base::OnceClosure shutdown_done;
  std::vector<base::OnceCallback<void(sr::FileStatus)>> lock_waiters;
  bool observing = false;
  bool ui_lock_in_flight = false;
  std::atomic<bool> closed{false};
};

const char kProfileActivityKey = 0;
struct ProfileActivity final : base::SupportsUserData::Data {
  explicit ProfileActivity(base::RepeatingClosure activity) : activity(std::move(activity)) {}
  const base::RepeatingClosure activity;
};

struct ProfileLifecycle {
  ProfileLifecycle(std::shared_ptr<sr::EncryptedProfile> profile,
                   std::shared_ptr<std::atomic<bool>> pending)
      : profile(std::move(profile)), pending(std::move(pending)) {}
  const std::shared_ptr<sr::EncryptedProfile> profile;
  const std::shared_ptr<std::atomic<bool>> pending;
  std::mutex mutex;
  scoped_refptr<base::SequencedTaskRunner> runner;
  scoped_refptr<base::SingleThreadTaskRunner> ui;
  std::shared_ptr<ProfileRuntime> runtime;
  base::RepeatingClosure standalone_lock_hook_for_testing;
};
std::mutex& ProfilesMutex() { static std::mutex mutex; return mutex; }
std::vector<std::weak_ptr<ProfileLifecycle>>& Profiles() {
  static base::NoDestructor<std::vector<std::weak_ptr<ProfileLifecycle>>> profiles;
  return *profiles;
}
scoped_refptr<base::SequencedTaskRunner> ProfileRunner(const std::shared_ptr<ProfileLifecycle>& state) {
  std::lock_guard lock(state->mutex);
  if (!state->runner) state->runner = base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskShutdownBehavior::BLOCK_SHUTDOWN});
  return state->runner;
}
std::shared_ptr<ProfileRuntime> RuntimeFor(const std::shared_ptr<ProfileLifecycle>& state) {
  CEF_REQUIRE_UIT();
  auto runner = ProfileRunner(state);
  std::shared_ptr<ProfileRuntime> runtime;
  bool created = false;
  {
    std::lock_guard lock(state->mutex);
    if (!state->runtime) {
      state->ui = base::SingleThreadTaskRunner::GetCurrentDefault();
      state->runtime = std::shared_ptr<ProfileRuntime>(new ProfileRuntime(state->profile, state->pending, runner),
          [ui = state->ui](ProfileRuntime* value) {
            if (value->closed || ui->RunsTasksInCurrentSequence()) delete value;
            else ui->DeleteSoon(FROM_HERE, value);
          });
      created = true;
    }
    runtime = state->runtime;
  }
  if (created) runtime->Initialize();
  return runtime;
}
void RegisterLifecycle(const std::shared_ptr<ProfileLifecycle>& state) {
  {
    std::lock_guard lock(ProfilesMutex());
    std::erase_if(Profiles(), [](const auto& entry) { return entry.expired(); });
    Profiles().push_back(state);
  }
  if (CONTEXT_STATE_VALID()) CEF_POST_TASK(CEF_UIT, base::BindOnce(
      [](std::weak_ptr<ProfileLifecycle> weak) {
        if (CONTEXT_STATE_VALID()) if (auto state = weak.lock()) RuntimeFor(state);
      }, std::weak_ptr<ProfileLifecycle>(state)));
}

class AlloySiteRecordImpl final : public AlloySiteRecord {
 public:
  explicit AlloySiteRecordImpl(const sr::RecordInfo& record)
      : domain_(record.domain), last_visit_(record.last_visit_us), damaged_(record.damaged) {}
  CefString GetDomain() override { return domain_; }
  int64_t GetLastVisit() override { return last_visit_; }
  bool IsDamaged() override { return damaged_; }
 private:
  ~AlloySiteRecordImpl() override = default;
  const std::string domain_;
  const int64_t last_visit_;
  const bool damaged_;
  IMPLEMENT_REFCOUNTING(AlloySiteRecordImpl);
};

class AlloySiteRecordDetailsImpl final : public AlloySiteRecordDetails {
 public:
  AlloySiteRecordDetailsImpl(std::string domain, uint64_t bytes, std::optional<sr::CookieCounts> cookies)
      : domain_(std::move(domain)), bytes_(base::saturated_cast<int64_t>(bytes)), cookies_(cookies) {}
  CefString GetDomain() override { return domain_; }
  int64_t GetStoredSize() override { return bytes_; }
  int GetStoredCookieCount() override { return cookies_ ? cookies_->stored : -1; }
  int GetSessionCookieCount() override { return cookies_ ? cookies_->session : -1; }
 private:
  ~AlloySiteRecordDetailsImpl() override = default;
  const std::string domain_;
  const int64_t bytes_;
  const std::optional<sr::CookieCounts> cookies_;
  IMPLEMENT_REFCOUNTING(AlloySiteRecordDetailsImpl);
};

// Asks every context of this profile for its cookies. Empty if there is none, or if
// one cannot answer.
void CountSiteCookies(const sr::SitePrefStore* prefs, const std::string& domain,
                      base::OnceCallback<void(std::optional<sr::CookieCounts>)> done) {
  CEF_REQUIRE_UIT();
  const auto native = ContextsOf(prefs);
  struct Sum { sr::CookieCounts counts; bool known; };
  auto sum = std::make_shared<Sum>(sr::CookieCounts(), !native.empty());
  auto counted = base::BarrierClosure(native.size() + 1, base::BindOnce(
      [](std::shared_ptr<Sum> sum, base::OnceCallback<void(std::optional<sr::CookieCounts>)> done) {
        std::move(done).Run(sum->known ? std::optional(sum->counts) : std::nullopt);
      }, sum, std::move(done)));
  for (const auto& context : native) {
    context->GetDefaultStoragePartition()->GetCookieManagerForBrowserProcess()->GetAllCookies(
        mojo::WrapCallbackWithDropHandler(base::BindOnce(
            [](std::shared_ptr<Sum> sum, std::string domain, base::RepeatingClosure counted,
               const std::vector<net::CanonicalCookie>& cookies) {
              const auto found = sr::CountCookies(cookies, domain);
              // Should a profile ever have several native contexts: each of them loads
              // what the record keeps, and has its own session.
              sum->counts.stored = std::max(sum->counts.stored, found.stored);
              sum->counts.session += found.session;
              counted.Run();
            }, sum, domain, counted), base::BindOnce(
            [](std::shared_ptr<Sum> sum, base::RepeatingClosure counted) {
              sum->known = false;  // The network process ended.
              counted.Run();
            }, sum, counted)));
  }
  counted.Run();
}

class AlloyProfileImpl final : public AlloyProfile {
 public:
  explicit AlloyProfileImpl(std::unique_ptr<sr::EncryptedProfile> profile)
      : profile_(std::move(profile)), lifecycle_(std::make_shared<ProfileLifecycle>(profile_, lock_pending_)) {
    RegisterLifecycle(lifecycle_);
  }
  bool UnlockWithPassword(const CefString& password) override {
    if (lock_pending_->load()) return false;
    auto source = PasswordSource(password);
    return source && profile_->Unlock(*source) == sr::FileStatus::kOk;
  }
  bool UnlockWithKeySource(CefRefPtr<AlloyKeySource> source) override {
    if (lock_pending_->load()) return false;
    ExternalKeySource bridge(std::move(source));
    return profile_->Unlock(bridge) == sr::FileStatus::kOk;
  }
  bool Lock() override {
    bool expected = false;
    if (!lock_pending_->compare_exchange_strong(expected, true)) return false;
    std::shared_ptr<ProfileRuntime> runtime;
    base::RepeatingClosure standalone_lock_hook;
    {
      std::lock_guard lock(lifecycle_->mutex);
      runtime = lifecycle_->runtime;
      standalone_lock_hook = lifecycle_->standalone_lock_hook_for_testing;
    }
    if (!runtime || !runtime->has_settings) {
      if (standalone_lock_hook) standalone_lock_hook.Run();
      const auto result = profile_->Lock();
      *lock_pending_ = false;
      // Preserve the standalone blocking contract: adopting a key-only profile
      // at CefInitialize must not make Lock depend on UI pumping. There is no
      // native plaintext cache to drain. Its transient event is queued on UI and
      // must not clear settings belonging to a subsequent explicit unlock.
      if (runtime) lifecycle_->ui->PostTask(FROM_HERE, base::BindOnce(
          [](std::shared_ptr<ProfileRuntime> runtime, sr::FileStatus result) {
            auto handler = runtime->handler;
            if (handler) handler->OnLocked(ALLOY_LOCK_EXPLICIT, SettingsResult(result));
          }, runtime, result));
      return result == sr::FileStatus::kOk;
    }
    if (CEF_CURRENTLY_ON_UIT() || runtime->runner->RunsTasksInCurrentSequence()) {
      *lock_pending_ = false;
      return false;
    }
    // The public lifecycle API is synchronous on an embedder background thread.
    // Native UI edits already entered this same queue; never wait for UI here.
    base::AssertBlockingAllowed();
    base::WaitableEvent finished;
    sr::FileStatus status = sr::FileStatus::kCancelled;
    auto completed = base::BindOnce(
        [](sr::FileStatus* status, base::WaitableEvent* finished, sr::FileStatus result) {
          *status = result; finished->Signal();
        }, &status, &finished);
    // Enter the same UI-owned runtime even for a background synchronous lock.
    if (!lifecycle_->ui->PostTask(FROM_HERE, base::BindOnce(
        [](std::shared_ptr<ProfileRuntime> runtime,
           base::OnceCallback<void(sr::FileStatus)> completion) {
          if (!runtime->StartLock(sr::ProfileLockReason::kExplicit, false, std::move(completion)))
            *runtime->pending = false;
        }, runtime, std::move(completed)))) {
      *lock_pending_ = false;
      return false;
    }
    finished.Wait();
    return status == sr::FileStatus::kOk;
  }
  bool LockAsync(CefRefPtr<AlloyProfileLockCallback> callback) override {
    if (!CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto runtime = Runtime();
    bool expected = false;
    if (!lock_pending_->compare_exchange_strong(expected, true) && !runtime->ui_lock_in_flight) return false;
    if (runtime->StartLock(sr::ProfileLockReason::kExplicit, false, base::BindOnce(
        [](CefRefPtr<AlloyProfileLockCallback> callback, sr::FileStatus result) {
          callback->OnComplete(SettingsResult(result));
        }, std::move(callback)))) return true;
    *lock_pending_ = false;
    return false;
  }
  void SetStandaloneLockHookForTesting(base::RepeatingClosure hook) {
    std::lock_guard lock(lifecycle_->mutex);
    lifecycle_->standalone_lock_hook_for_testing = std::move(hook);
  }
  alloy_keyring_result_t UnlockWithKeyring() override {
    if (lock_pending_->load()) return ALLOY_KEYRING_FAILED;
    sr::SecretServiceKeySource source;
    return KeyringResult(profile_->Unlock(source), source);
  }
  alloy_profile_state_t GetState() override {
    if (lock_pending_->load()) return ALLOY_PROFILE_TRANSITION;
    switch (profile_->state()) {
      case sr::ProfileState::kLocked: return ALLOY_PROFILE_LOCKED;
      case sr::ProfileState::kUnlocked: return ALLOY_PROFILE_UNLOCKED;
      case sr::ProfileState::kTransition: return ALLOY_PROFILE_TRANSITION;
      case sr::ProfileState::kError: return ALLOY_PROFILE_ERROR;
    }
    return ALLOY_PROFILE_ERROR;
  }
  bool SetAutoLock(int64_t idle_milliseconds, CefRefPtr<AlloyProfileLockHandler> handler) override {
    if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || idle_milliseconds < 0) return false;
    auto runtime = Runtime();
    runtime->handler = std::move(handler);
    runtime->automatic->SetIdleTimeout(base::Milliseconds(idle_milliseconds));
    auto current = runtime->handler;
    if (current) current->OnLockTriggersChanged(SystemLockSource::Get().mask());
    return true;
  }
  bool NotifyUserActivity() override {
    if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT()) return false;
    Runtime()->automatic->UserActivity(); return true;
  }
  bool NotifyLockSignal(alloy_profile_lock_reason_t reason) override {
    if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || reason < ALLOY_LOCK_SLEEP ||
        reason > ALLOY_LOCK_USER_SWITCH) return false;
    Runtime()->automatic->Signal(static_cast<sr::ProfileLockReason>(reason)); return true;
  }
  bool SetSystemLockReasons(int reasons) override {
    return CONTEXT_STATE_VALID() && CEF_CURRENTLY_ON_UIT() && ChooseSystemLockReasons(reasons);
  }
  bool ChooseSystemLockReasons(int reasons) {
    sr::ProfileAutoLock::SystemReasons chosen;
    for (auto reason : sr::ProfileAutoLock::SystemReasons::All()) {
      const int bit = 1 << static_cast<int>(reason);
      if (reasons & bit) chosen.Put(reason);
      reasons &= ~bit;
    }
    if (reasons) return false;
    Runtime()->automatic->SetSystemReasons(chosen); return true;
  }
  bool SetDecaySettings(int64_t period_seconds, alloy_decay_timebase_t timebase) override {
    if (lock_pending_->load() || period_seconds < 0 ||
        period_seconds > std::numeric_limits<int64_t>::max() / 1000000 ||
        timebase != ALLOY_DECAY_SINCE_LAST_VISIT) return false;
    return profile_->SetDecayPolicy({period_seconds * 1000000, sr::DecayTimebase::kSinceLastVisit}) == sr::FileStatus::kOk;
  }
  bool GetDecaySettings(int64_t& period_seconds, int& timebase) override {
    if (lock_pending_->load()) return false;
    sr::DecayPolicy policy;
    if (profile_->GetDecayPolicy(&policy) != sr::FileStatus::kOk) return false;
    period_seconds = policy.period_us / 1000000;
    timebase = ALLOY_DECAY_SINCE_LAST_VISIT;
    return true;
  }
  scoped_refptr<sr::SitePrefStore> SettingsProjection() {
    return ProjectionWithGeneration(nullptr);
  }
  scoped_refptr<sr::SitePrefStore> ProjectionWithGeneration(
      std::shared_ptr<sr::RecordFileSystem>* original) {
    CEF_REQUIRE_UIT();
    auto runner = SettingsRunner();
    auto runtime = Runtime();
    std::lock_guard lock(lifecycle_->mutex);
    if (lock_pending_->load()) return nullptr;
    auto files = profile_->files();
    if (!files) return nullptr;
    if (!runtime->settings || !runtime->settings->Matches(files)) {
      runtime->services_admitted = std::make_shared<std::atomic<bool>>(true);
      runtime->settings = new SettingsOwner(files, runner,
          base::BindRepeating([](std::shared_ptr<std::atomic<bool>> admitted) {
            return admitted->load();
          }, runtime->services_admitted), base::BindRepeating(
              [](std::weak_ptr<ProfileRuntime> weak, std::shared_ptr<std::atomic<bool>> original) {
                if (auto runtime = weak.lock(); runtime && runtime->services_admitted == original)
                  runtime->AutomaticLock(sr::ProfileLockReason::kExplicit);
              }, std::weak_ptr<ProfileRuntime>(runtime), runtime->services_admitted));
      profile_->BindNativeDecay(files, runtime->settings->DecayHandler());
      // Once for each unlock, and never before CefInitialize is through.
      profile_->StartCleanup(files);
    }
    runtime->has_settings = true;
    if (original) *original = files;
    return runtime->settings->prefs();
  }
  void PrepareNativeConfiguration(alloy::NativeProfileConfigurationCallback callback) {
    CEF_REQUIRE_UIT();
    std::shared_ptr<sr::RecordFileSystem> files;
    auto prefs = ProjectionWithGeneration(&files);
    if (!prefs) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce(
          [](base::OnceClosure release, alloy::NativeProfileConfigurationCallback callback) {
            std::move(callback).Run(ALLOY_SETTINGS_CANCELLED, nullptr);
            std::move(release).Run();
          }, RetainForReply(), std::move(callback)));
      return;
    }
    auto original = files->ProfileCapability(sr::StorePurpose::kProfileSettings);
    CefRefPtr<SettingsOwner> settings = Runtime()->settings;
    auto weak_runtime = std::weak_ptr<ProfileRuntime>(Runtime());
    auto activity = base::BindRepeating([](std::weak_ptr<ProfileRuntime> weak) {
      if (auto runtime = weak.lock(); runtime && runtime->automatic) runtime->automatic->UserActivity();
    }, weak_runtime);
    prefs->InitializeAsync(base::BindOnce(
        [](base::OnceClosure release, sr::RecordCapability original,
            scoped_refptr<sr::SitePrefStore> prefs,
           CefRefPtr<SettingsOwner> settings,
           base::RepeatingClosure activity,
           alloy::NativeProfileConfigurationCallback callback, sr::FileStatus status) {
          if (status == sr::FileStatus::kOk && (!original.active() || prefs->ReadOnly()))
            status = sr::FileStatus::kCancelled;
          if (status != sr::FileStatus::kOk) {
            base::ScopedClosureRunner keepalive(std::move(release));
            std::move(callback).Run(SettingsResult(status), nullptr); return;
          }
          settings->PrepareFilters(base::BindOnce(
              [](base::OnceClosure release, sr::RecordCapability original,
                 scoped_refptr<sr::SitePrefStore> prefs,
                  base::RepeatingClosure activity, CefRefPtr<SettingsOwner> settings,
                  alloy::NativeProfileConfigurationCallback callback, sr::FileStatus status,
                 scoped_refptr<sr::ProfileFilterPreferences> filters) {
                base::ScopedClosureRunner keepalive(std::move(release));
                if (status == sr::FileStatus::kOk && (!original.active() || prefs->ReadOnly() ||
                    !filters || !filters->available())) status = sr::FileStatus::kCancelled;
                std::unique_ptr<sr::NativeProfileConfiguration> configuration;
                if (status == sr::FileStatus::kOk) {
                  auto view = prefs->CreateNativeView();
                  // The app may drop its last profile reference together with the
                  // context. Its destructor wipes the keys, so it waits for the
                  // stores of this context to close.
                  auto release_profile = base::BindOnce(
                      [](scoped_refptr<sr::RecordStores> stores, base::OnceClosure release) {
                        stores->WhenUnused(g_store_silence, std::move(release));
                      }, settings->stores());
                  if (!view) status = sr::FileStatus::kCancelled;
                  else configuration = sr::MakeSiteProfileConfiguration(
                      std::move(original), std::move(view), prefs,
                      base::BindOnce(std::move(release_profile), keepalive.Release()),
                      base::BindOnce([](scoped_refptr<sr::ProfileFilterPreferences> filters,
                                        base::SupportsUserData& context) {
                        sr::ProfileFilterPreferences::Attach(context, filters);
                      }, filters), base::BindRepeating([](scoped_refptr<sr::ProfileFilterPreferences> filters) {
                        return filters->open();
                       }, filters));
                  if (configuration) {
                    configuration->SetConsumerData(&kProfileActivityKey,
                        std::make_unique<ProfileActivity>(std::move(activity)));
                    configuration->SetNavigationAdmission(base::BindRepeating(
                        [](CefRefPtr<SettingsOwner> settings) { return settings->navigation_open(); },
                        settings));
                    configuration->SetRefusedSites(base::BindRepeating(
                        [](CefRefPtr<SettingsOwner> settings) { return settings->refused_sites(); }, settings),
                        base::BindRepeating([](CefRefPtr<SettingsOwner> settings, const std::string& domain) {
                          settings->OnRefusedDocument(domain);
                        }, settings));
                    sr::SetRecordStores(*configuration, settings->stores());
                    sr::SetRecordCookieStore(*configuration, settings->cookies());
                  }
                }
                std::move(callback).Run(SettingsResult(status), std::move(configuration));
               }, std::move(release), std::move(original), prefs, std::move(activity), settings, std::move(callback)));
        }, RetainForReply(), std::move(original), prefs, settings, std::move(activity), std::move(callback)));
  }
  bool GetFirstPartyEmbeds(const CefString& outer,
      CefRefPtr<AlloySiteSettingsCallback> callback) override {
    if (!CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto prefs = SettingsProjection();
    if (!prefs) { Cancel(std::move(callback)); return true; }
    prefs->GetFirstPartyEmbedsAsync(GURL(outer.ToString()), base::BindOnce(
        [](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
           CefRefPtr<AlloySiteSettingsCallback> callback,
           sr::FileStatus status, std::vector<std::string> domains) {
          if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
          std::vector<CefString> result;
          if (status == sr::FileStatus::kOk) for (const auto& domain : domains) result.emplace_back(domain);
          callback->OnComplete(SettingsResult(status), result);
          std::move(release).Run();
        }, RetainForReply(), prefs, std::move(callback)));
    return true;
  }
  bool SetFirstPartyEmbeds(const CefString& outer, const std::vector<CefString>& embedded,
      CefRefPtr<AlloySiteSettingsCallback> callback) override {
    if (!CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto prefs = SettingsProjection();
    if (!prefs) { Cancel(std::move(callback)); return true; }
    std::vector<GURL> sites;
    for (const auto& site : embedded) sites.emplace_back(site.ToString());
    prefs->SetFirstPartyEmbedsAsync(GURL(outer.ToString()), std::move(sites), base::BindOnce(
        [](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
           CefRefPtr<AlloySiteSettingsCallback> callback, sr::FileStatus status) {
          if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
          callback->OnComplete(SettingsResult(status), {});
          std::move(release).Run();
        }, RetainForReply(), prefs, std::move(callback)));
    return true;
  }
  /// Queue original-generation catalogue snapshots and report cancellation without partial data.
  bool ListSiteRecords(CefRefPtr<AlloySiteRecordsCallback> callback) override {
    if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto prefs = SettingsProjection();
    if (!prefs) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce([](base::OnceClosure release,
          CefRefPtr<AlloySiteRecordsCallback> callback) {
        callback->OnComplete(ALLOY_SETTINGS_CANCELLED, {}); std::move(release).Run();
      }, RetainForReply(), std::move(callback)));
      return true;
    }
    prefs->ListRecordsAsync(base::BindOnce(
        [](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
           CefRefPtr<AlloySiteRecordsCallback> callback, sr::FileStatus status,
           std::vector<sr::RecordInfo> records) {
          base::ScopedClosureRunner keepalive(std::move(release));
          if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
          std::vector<CefRefPtr<AlloySiteRecord>> result;
          if (status == sr::FileStatus::kOk)
            for (const auto& record : records) result.push_back(new AlloySiteRecordImpl(record));
          callback->OnComplete(SettingsResult(status), result);
        }, RetainForReply(), prefs, std::move(callback)));
    return true;
  }
  bool GetSiteRecordDetails(const CefString& site,
                            CefRefPtr<AlloySiteRecordDetailsCallback> callback) override {
    if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !callback) return false;
    const GURL url(site.ToString());
    const auto domain = sr::RecordDomainForPrincipal(url, url::Origin::Create(url));
    auto prefs = SettingsProjection();
    if (!prefs || domain.empty()) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce([](base::OnceClosure release, bool invalid,
          CefRefPtr<AlloySiteRecordDetailsCallback> callback) {
        callback->OnComplete(invalid ? ALLOY_SETTINGS_INVALID : ALLOY_SETTINGS_CANCELLED, nullptr);
        std::move(release).Run();
      }, RetainForReply(), !!prefs, std::move(callback)));
      return true;
    }
    // Both parts are of the same record: a deletion in between cancels the second.
    auto* store = prefs.get();
    const auto since = store->admission();
    CountSiteCookies(store, domain, base::BindOnce(
        [](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs, GURL url,
           base::UnguessableToken since,
           CefRefPtr<AlloySiteRecordDetailsCallback> callback, std::optional<sr::CookieCounts> cookies) {
          auto* store = prefs.get();
          store->GetRecordSizeAsync(std::move(url), since, base::BindOnce(
              [](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
                 CefRefPtr<AlloySiteRecordDetailsCallback> callback, std::optional<sr::CookieCounts> cookies,
                 sr::FileStatus status, std::string domain, uint64_t bytes) {
                base::ScopedClosureRunner keepalive(std::move(release));
                const bool missing = status == sr::FileStatus::kNotFound;
                if (missing) status = sr::FileStatus::kOk;
                if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
                CefRefPtr<AlloySiteRecordDetails> details;
                if (status == sr::FileStatus::kOk && !missing)
                  details = new AlloySiteRecordDetailsImpl(std::move(domain), bytes, cookies);
                callback->OnComplete(SettingsResult(status), details);
              }, std::move(release), prefs, std::move(callback), cookies));
        }, RetainForReply(), prefs, url, since, std::move(callback)));
    return true;
  }
  /// Retire every site through the native barrier while retaining profile and callback ownership.
  bool DeleteAllSiteRecords(CefRefPtr<AlloyRecordDeletionCallback> callback) override {
    return CONTEXT_STATE_VALID() && DeleteAllSites(std::move(callback));
  }
  bool DeleteAllSites(CefRefPtr<AlloyRecordDeletionCallback> callback) {
    if (!CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto prefs = SettingsProjection();
    if (!prefs) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce([](base::OnceClosure release,
          CefRefPtr<AlloyRecordDeletionCallback> callback) {
        callback->OnComplete(ALLOY_SETTINGS_CANCELLED, false); std::move(release).Run();
      }, RetainForReply(), std::move(callback)));
      return true;
    }
    prefs->DeleteAllSitesWithTeardownAsync(
        Runtime()->settings->Teardown(),
        base::BindOnce([](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
            CefRefPtr<AlloyRecordDeletionCallback> callback, sr::FileStatus status, sr::RecordDeletion deleted) {
          base::ScopedClosureRunner keepalive(std::move(release));
          if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
          callback->OnComplete(SettingsResult(status), deleted == sr::RecordDeletion::kDeletedFilesPending);
        }, RetainForReply(), prefs, std::move(callback)));
    return true;
  }
  bool DeleteSiteRecord(const CefString& site,
      CefRefPtr<AlloyRecordDeletionCallback> callback) override {
    if (!CEF_CURRENTLY_ON_UIT() || !callback) return false;
    auto prefs = SettingsProjection();
    if (!prefs) {
      CEF_POST_TASK(CEF_UIT, base::BindOnce([](base::OnceClosure release,
          CefRefPtr<AlloyRecordDeletionCallback> callback) {
        callback->OnComplete(ALLOY_SETTINGS_CANCELLED, false); std::move(release).Run();
      }, RetainForReply(), callback));
      return true;
    }
    GURL url(site.ToString());
    prefs->DeleteSiteWithTeardownAsync(url,
        base::BindOnce(Runtime()->settings->SiteTeardown(), url),
        base::BindOnce([](base::OnceClosure release, scoped_refptr<sr::SitePrefStore> prefs,
            CefRefPtr<AlloyRecordDeletionCallback> callback, sr::FileStatus status, sr::RecordDeletion deleted) {
          if (status == sr::FileStatus::kOk && prefs->ReadOnly()) status = sr::FileStatus::kCancelled;
          callback->OnComplete(SettingsResult(status), deleted == sr::RecordDeletion::kDeletedFilesPending);
          std::move(release).Run();
        }, RetainForReply(), prefs, callback));
    return true;
  }
  alloy_password_result_t ChangePassword(const CefString& current, const CefString& next) override {
    // The app may drop its last reference meanwhile. This one then locks the profile
    // here, on the app's background thread.
    const auto profile = profile_;
    const auto lock_pending = lock_pending_;
    const auto from = PasswordSourceOrEmpty(current);
    const auto to = PasswordSourceOrEmpty(next);
    // A lock sets this long before it reaches the files, because pages and stores end
    // first.
    return PasswordResult(profile->ChangePassword(
        *from, *to, [&] { return !lock_pending->load(); }));
  }
 private:
  std::shared_ptr<ProfileRuntime> Runtime() {
    return RuntimeFor(lifecycle_);
  }
  scoped_refptr<base::SequencedTaskRunner> SettingsRunner() {
    return ProfileRunner(lifecycle_);
  }
  base::OnceClosure RetainForReply() {
    // Callback-only ownership must not release the last profile on UI, since
    // the existing profile destructor durably locks its coordinator.
    return base::BindPostTask(SettingsRunner(), base::BindOnce(
        [](CefRefPtr<AlloyProfile>) {}, CefRefPtr<AlloyProfile>(this)));
  }
  void Cancel(CefRefPtr<AlloySiteSettingsCallback> callback) {
    CEF_POST_TASK(CEF_UIT, base::BindOnce(
        [](base::OnceClosure release, CefRefPtr<AlloySiteSettingsCallback> callback) {
          callback->OnComplete(ALLOY_SETTINGS_CANCELLED, {});
          std::move(release).Run();
        }, RetainForReply(), std::move(callback)));
  }
  ~AlloyProfileImpl() override = default;
  std::shared_ptr<sr::EncryptedProfile> profile_;
  // The same lock cut outlives this API owner when native inputs are retained.
  // Their original capabilities still prevent reuse after lock/unlock.
  const std::shared_ptr<std::atomic<bool>> lock_pending_ = std::make_shared<std::atomic<bool>>(false);
  const std::shared_ptr<ProfileLifecycle> lifecycle_;
  IMPLEMENT_REFCOUNTING(AlloyProfileImpl);
};

base::FilePath ProfilePath(const CefString& path) {
  return base::FilePath::FromUTF8Unsafe(path.ToString());
}

void ContextEmbedList(CefRefPtr<CefRequestContext> context, GURL outer,
                     std::optional<std::vector<GURL>> replacement,
                     CefRefPtr<AlloySiteSettingsCallback> callback) {
  CEF_REQUIRE_UIT();
  auto reply = base::BindOnce([](CefRefPtr<AlloySiteSettingsCallback> callback,
      sr::FileStatus status, std::vector<std::string> domains) {
    std::vector<CefString> result;
    if (status == sr::FileStatus::kOk)
      for (const auto& domain : domains) result.emplace_back(domain);
    callback->OnComplete(SettingsResult(status), result);
  }, std::move(callback));
  auto* impl = static_cast<CefRequestContextImpl*>(context.get());
  auto* cef_context = impl && impl->VerifyBrowserContext() ? impl->GetBrowserContext() : nullptr;
  auto* native = cef_context ? cef_context->AsBrowserContext() : nullptr;
  const auto* policy = native ? sr::RequestContextPolicy::Get(*native) : nullptr;
  if (!policy || policy->storage_mode() == sr::StorageMode::kStateless) {
    std::move(reply).Run(sr::FileStatus::kCancelled, {}); return;
  }
  const auto original = policy->StorageCapability(sr::StorePurpose::kSiteSettings);
  if (!original.active()) { std::move(reply).Run(sr::FileStatus::kCancelled, {}); return; }
  if (policy->storage_mode() == sr::StorageMode::kEncrypted) {
    const auto* input = sr::NativeProfileConfiguration::Get(*native);
    auto settings = input && input->admitted() ? sr::GetSiteProfileSettings(*input) : nullptr;
    if (!settings) { std::move(reply).Run(sr::FileStatus::kCancelled, {}); return; }
    auto completed = base::BindOnce([](CefRefPtr<CefRequestContext> context,
        scoped_refptr<sr::SitePrefStore> settings,
        base::OnceCallback<void(sr::FileStatus, std::vector<std::string>)> reply,
        sr::FileStatus status, std::vector<std::string> domains) {
      auto* impl = static_cast<CefRequestContextImpl*>(context.get());
      if (status == sr::FileStatus::kOk && (settings->ReadOnly() || !impl->VerifyBrowserContext()))
        status = sr::FileStatus::kCancelled;
      std::move(reply).Run(status, std::move(domains));
    }, context, settings, std::move(reply));
    if (replacement) settings->SetFirstPartyEmbedsAsync(std::move(outer), std::move(*replacement),
        base::BindOnce([](decltype(completed) completed, sr::FileStatus status) {
          std::move(completed).Run(status, {});
        }, std::move(completed)));
    else settings->GetFirstPartyEmbedsAsync(std::move(outer), std::move(completed));
    return;
  }
  auto* prefs = Profile::FromBrowserContext(native)->GetPrefs();
  if (!prefs || !prefs->FindPreference(sr::embed_list::kPreference)) {
    std::move(reply).Run(sr::FileStatus::kCancelled, {}); return;
  }
  if (!sr::embed_list::Canonicalize(outer, {})) {
    std::move(reply).Run(sr::FileStatus::kInvalid, {}); return;
  }
  if (replacement) {
    auto candidate = sr::embed_list::Canonicalize(outer, *replacement);
    if (!candidate) { std::move(reply).Run(sr::FileStatus::kInvalid, {}); return; }
    auto next = prefs->GetDict(sr::embed_list::kPreference).Clone();
    if (candidate->embedded.empty()) next.Remove(candidate->outer);
    else next.Set(candidate->outer, std::move(candidate->embedded));
    auto expected = next.Clone();
    prefs->SetDict(sr::embed_list::kPreference, std::move(next));
    const auto status = !original.active() || !impl->VerifyBrowserContext() ? sr::FileStatus::kCancelled :
        prefs->GetDict(sr::embed_list::kPreference) == expected ? sr::FileStatus::kOk : sr::FileStatus::kBusy;
    std::move(reply).Run(status, {});
  } else {
    base::Value value(prefs->GetDict(sr::embed_list::kPreference).Clone());
    std::vector<std::string> domains;
    const auto status = sr::embed_list::Read(&value, outer, &domains) ? sr::FileStatus::kOk : sr::FileStatus::kIntegrity;
    std::move(reply).Run(status, std::move(domains));
  }
}
}  // namespace

bool AlloyGetFirstPartyEmbeds(CefRefPtr<CefRequestContext> context, const CefString& outer,
                             CefRefPtr<AlloySiteSettingsCallback> callback) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !callback) return false;
  CEF_POST_TASK(CEF_UIT, base::BindOnce(&ContextEmbedList, std::move(context),
      GURL(outer.ToString()), std::nullopt, std::move(callback)));
  return true;
}

bool AlloySetFirstPartyEmbeds(CefRefPtr<CefRequestContext> context, const CefString& outer,
                             const std::vector<CefString>& embedded,
                             CefRefPtr<AlloySiteSettingsCallback> callback) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !callback) return false;
  std::vector<GURL> sites;
  for (const auto& site : embedded) sites.emplace_back(site.ToString());
  CEF_POST_TASK(CEF_UIT, base::BindOnce(&ContextEmbedList, std::move(context),
      GURL(outer.ToString()), std::make_optional(std::move(sites)), std::move(callback)));
  return true;
}

scoped_refptr<sr::SitePrefStore> alloy::GetProfilePrefStore(CefRefPtr<AlloyProfile> profile) {
  if (!profile || !CEF_CURRENTLY_ON_UIT()) return nullptr;
  return static_cast<AlloyProfileImpl*>(profile.get())->SettingsProjection();
}

bool alloy::ProfileNavigationAllowed(const sr::NativeProfileConfiguration& configuration) {
  return configuration.navigation_open();
}
bool alloy::ProfileNavigationAllowed(content::BrowserContext& context) {
  const auto* configuration = sr::NativeProfileConfiguration::Get(context);
  return !configuration || ProfileNavigationAllowed(*configuration);
}
void alloy::NotifyProfileUserActivity(content::BrowserContext* context) {
  CEF_REQUIRE_UIT();
  const auto* configuration = context ? sr::NativeProfileConfiguration::Get(*context) : nullptr;
  if (!configuration || !configuration->admitted()) return;
  const auto* activity = static_cast<const ProfileActivity*>(configuration->GetConsumerData(&kProfileActivityKey));
  if (activity) activity->activity.Run();
}

void alloy::InitializeProfileAutoLock() {
  CEF_REQUIRE_UIT();
  std::vector<std::shared_ptr<ProfileLifecycle>> live;
  {
    std::lock_guard lock(ProfilesMutex());
    for (const auto& weak : Profiles()) if (auto state = weak.lock()) live.push_back(std::move(state));
  }
  // Includes profiles opened before CefInitialize, even if no request context or
  // idle setting is ever requested. Browser-close and OS locking are mechanisms.
  for (const auto& state : live) RuntimeFor(state);
}
void alloy::SetProfileStandaloneLockHookForTesting(CefRefPtr<AlloyProfile> profile,
                                                  base::RepeatingClosure hook) {
  CHECK(profile);
  static_cast<AlloyProfileImpl*>(profile.get())->SetStandaloneLockHookForTesting(std::move(hook));
}

bool alloy::DeleteAllSiteRecordsForTesting(CefRefPtr<AlloyProfile> profile,
                                           CefRefPtr<AlloyRecordDeletionCallback> callback) {
  CHECK(profile);
  return static_cast<AlloyProfileImpl*>(profile.get())->DeleteAllSites(std::move(callback));
}

bool alloy::SetSystemLockReasonsForTesting(CefRefPtr<AlloyProfile> profile, int reasons) {
  CEF_REQUIRE_UIT();
  CHECK(profile);
  return static_cast<AlloyProfileImpl*>(profile.get())->ChooseSystemLockReasons(reasons);
}

base::AutoReset<base::TimeDelta> alloy::SetStoreSilenceForTesting(base::TimeDelta silence) {
  CEF_REQUIRE_UIT();
  return base::AutoReset<base::TimeDelta>(&g_store_silence, silence);
}

void alloy::SignalSleepForTesting() {
  CEF_REQUIRE_UIT();
  SystemLockSource::Get().events.Notify(sr::ProfileLockReason::kSleep);
}

void alloy::LockProfilesForBrowserClose() {
  CEF_REQUIRE_UIT();
  std::vector<std::shared_ptr<ProfileLifecycle>> live;
  {
    std::lock_guard lock(ProfilesMutex());
    for (const auto& weak : Profiles()) if (auto state = weak.lock()) live.push_back(std::move(state));
  }
  for (const auto& state : live) {
    auto runtime = RuntimeFor(state);
    if (!runtime->closed) runtime->OnContextDestroyed();
  }
}

void alloy::BindNativeEmbedListSettings(Profile& profile) {
  CEF_REQUIRE_UIT();
  const auto* mode = sr::RequestContextPolicy::Get(profile);
  if (!mode || mode->storage_mode() == sr::StorageMode::kStateless) return;
  sr::EmbeddedFirstPartyPolicy::Predicate predicate;
  if (mode->storage_mode() == sr::StorageMode::kEncrypted) {
    const auto* input = sr::NativeProfileConfiguration::Get(profile);
    auto settings = input ? sr::GetSiteProfileSettings(*input) : nullptr;
    if (!settings) return;
    predicate = base::BindRepeating(&sr::SitePrefStore::IsConsideredFirstParty, settings);
  } else {
    predicate = base::BindRepeating([](sr::RecordCapability original, PrefService* prefs,
                                     const GURL& outer, const GURL& embedded) {
      if (!original.active()) return false;
      base::Value value(prefs->GetDict(sr::embed_list::kPreference).Clone());
      return sr::embed_list::Contains(&value, outer, embedded);
    }, mode->StorageCapability(sr::StorePurpose::kSiteSettings), profile.GetPrefs());
  }
  CHECK(content::ConfigureAlloyEmbeddedFirstPartyPolicy(
      profile, sr::EmbeddedFirstPartyPolicy::Bind(std::move(predicate))));
}

void alloy::PrepareNativeProfileConfiguration(
    CefRefPtr<AlloyProfile> profile, NativeProfileConfigurationCallback callback) {
  CEF_REQUIRE_UIT(); CHECK(profile); CHECK(callback);
  static_cast<AlloyProfileImpl*>(profile.get())->PrepareNativeConfiguration(std::move(callback));
}

CefRefPtr<AlloyProfile> AlloyCreateProfile(const CefString& path,
                                           const CefString& password) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto source = PasswordSource(password);
  if (!source) return nullptr;
  std::unique_ptr<sr::EncryptedProfile> profile;
  return sr::EncryptedProfile::Create(ProfilePath(path), *source, &profile) == sr::FileStatus::kOk
      ? CefRefPtr<AlloyProfile>(new AlloyProfileImpl(std::move(profile))) : nullptr;
}

CefRefPtr<AlloyProfile> AlloyCreateProfileWithKeySource(
    const CefString& path, CefRefPtr<AlloyKeySource> source) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  ExternalKeySource bridge(std::move(source));
  std::unique_ptr<sr::EncryptedProfile> profile;
  return sr::EncryptedProfile::Create(ProfilePath(path), bridge, &profile) == sr::FileStatus::kOk
      ? CefRefPtr<AlloyProfile>(new AlloyProfileImpl(std::move(profile))) : nullptr;
}

CefRefPtr<AlloyProfile> AlloyOpenProfile(const CefString& path) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  std::unique_ptr<sr::EncryptedProfile> profile;
  return sr::EncryptedProfile::Open(ProfilePath(path), &profile) == sr::FileStatus::kOk
      ? CefRefPtr<AlloyProfile>(new AlloyProfileImpl(std::move(profile))) : nullptr;
}

CefRefPtr<AlloyProfile> AlloyCreateProfileWithKeyring(
    const CefString& path, int& result) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  result = ALLOY_KEYRING_FAILED;
  const auto file_path = ProfilePath(path);
  // Refuse normal duplicate creation before provisioning an unreachable key.
  // The file layer still enforces exclusive ownership at publication time.
  if (base::PathExists(file_path) || base::IsLink(file_path)) return nullptr;
  sr::SecretServiceKeySource source;
  std::unique_ptr<sr::EncryptedProfile> profile;
  const auto status = sr::EncryptedProfile::Create(file_path, source, &profile);
  result = KeyringResult(status, source);
  return status == sr::FileStatus::kOk
      ? CefRefPtr<AlloyProfile>(new AlloyProfileImpl(std::move(profile))) : nullptr;
}
