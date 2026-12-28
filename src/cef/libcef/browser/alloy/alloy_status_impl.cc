// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/libcef/browser/alloy/alloy_status_impl.h"

#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "build/build_config.h"
#if BUILDFLAG(IS_LINUX)
#include "base/command_line.h"
#include "brave/alloy/gpu/gpu_types.h"
#include "content/browser/gpu/gpu_data_manager_impl.h"
#endif
#include "brave/alloy/site_records/embedded_state.h"
#include "brave/alloy/site_records/native_profile_configuration.h"
#include "brave/alloy/status/capabilities.h"
#include "brave/alloy/status/effective_protection.h"
#include "brave/browser/brave_shields/profile_adblock_service_factory.h"
#include "brave/components/brave_shields/content/browser/ad_block_service.h"
#include "cef/libcef/browser/browser_context.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/frame_host_impl.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "chrome/browser/profiles/profile.h"
#include "components/spellcheck/spellcheck_buildflags.h"
#include "content/public/browser/render_frame_host.h"
#include "url/gurl.h"
#include "url/origin.h"

#if BUILDFLAG(ENABLE_SPELLCHECK) && BUILDFLAG(USE_RENDERER_SPELLCHECKER)
#include "chrome/browser/spellchecker/spellcheck_factory.h"
#include "chrome/browser/spellchecker/spellcheck_service.h"
#endif

namespace alloy::status {
namespace {

class ProviderStatus final : public AlloyDataProviderStatus {
 public:
  explicit ProviderStatus(ProviderReadiness data) : data_(std::move(data)) {}
  alloy_data_readiness_state_t GetState() override {
    return static_cast<alloy_data_readiness_state_t>(data_.state);
  }
  uint64_t GetGeneration() override { return data_.generation; }
  CefString GetVersion() override { return data_.version.value_or(""); }

 private:
  const ProviderReadiness data_;
  IMPLEMENT_REFCOUNTING(ProviderStatus);
};

class Readiness final : public AlloyDataReadiness {
 public:
  explicit Readiness(DataReadinessSnapshot data) : data_(std::move(data)) {}
  CefRefPtr<AlloyDataProviderStatus> Get(alloy_data_provider_t provider) override {
    const size_t index = static_cast<size_t>(provider);
    if (index >= data_.providers.size())
      return nullptr;
    return new ProviderStatus(data_.providers[index]);
  }
  void GetDictionaryLanguages(std::vector<CefString>& languages) override {
    languages.clear();
    for (const auto& entry : data_.dictionaries)
      languages.emplace_back(entry.first);
  }
  CefRefPtr<AlloyDataProviderStatus> GetDictionary(
      const CefString& language) override {
    auto entry = data_.dictionaries.find(language.ToString());
    if (entry == data_.dictionaries.end())
      return nullptr;
    return new ProviderStatus(entry->second);
  }

 private:
  const DataReadinessSnapshot data_;
  IMPLEMENT_REFCOUNTING(Readiness);
};

class CapabilityResult final : public AlloyCapabilityStatus {
 public:
  explicit CapabilityResult(CapabilityStatus data) : data_(data) {}
  alloy_capability_state_t GetState() override {
    return static_cast<alloy_capability_state_t>(data_.state);
  }
  CefString GetReason() override { return data_.reason; }

 private:
  const CapabilityStatus data_;
  IMPLEMENT_REFCOUNTING(CapabilityResult);
};

class Protection final : public AlloyEffectiveProtection {
 public:
  explicit Protection(ProtectionSnapshot data) : data_(data) {}
  bool IsShieldsEnabled() override { return data_.shields_enabled; }
  alloy_adblock_mode_t GetAdblockMode() override { return data_.adblock_mode; }
  alloy_fingerprint_mode_t GetFingerprintMode() override {
    return data_.fingerprint_mode;
  }
  bool IsNoscriptEnabled() override { return data_.noscript_enabled; }
  alloy_cookie_blocking_t GetCookieBlocking() override {
    return data_.cookie_blocking;
  }
  bool IsAdblockDataReady() override { return data_.adblock_data_ready; }
  bool HasActiveCustomFilters() override { return data_.custom_filters_active; }
  alloy_status_embedded_scope_t GetEmbeddedStateScope() override {
    return data_.embedded_state_scope;
  }

 private:
  const ProtectionSnapshot data_;
  IMPLEMENT_REFCOUNTING(Protection);
};

bool IsAdmitted(content::BrowserContext& context) {
  const auto* config = site_records::NativeProfileConfiguration::Get(context);
  return !context.ShutdownStarted() && (!config || config->admitted());
}

Profile* ResolveProfile(const CefRefPtr<CefRequestContext>& context) {
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !context)
    return nullptr;
  auto* impl = static_cast<CefRequestContextImpl*>(context.get());
  if (!impl->VerifyBrowserContext())
    return nullptr;
  auto* cef_context = impl->GetBrowserContext();
  auto* profile = cef_context ? cef_context->AsProfile() : nullptr;
  return profile && IsAdmitted(*profile) ? profile : nullptr;
}

DataReadiness* DictionaryOwner(Profile& profile, bool create) {
#if BUILDFLAG(ENABLE_SPELLCHECK) && BUILDFLAG(USE_RENDERER_SPELLCHECKER)
  auto* service = create
      ? SpellcheckServiceFactory::GetForContext(&profile)
      : SpellcheckServiceFactory::GetIfExists(&profile);
  return service ? &service->alloy_dictionary_readiness() : nullptr;
#else
  return nullptr;
#endif
}

DataReadinessSnapshot ReadProfile(Profile& profile) {
  auto data = ReadAdblockReadiness(profile);
  constexpr auto provider = DataProvider::kSpellcheckDictionary;
  auto& entry = data.providers[static_cast<size_t>(provider)];
  if (auto* owner = DictionaryOwner(profile, false)) {
    auto spellcheck = owner->GetSnapshot();
    entry = spellcheck.Get(provider);
    data.dictionaries = std::move(spellcheck.dictionaries);
  } else if (entry.state != DataState::kDirectoryInvalid) {
    entry = {};
  }
  return data;
}

content::RenderFrameHost* ResolveDocument(CefRefPtr<CefBrowser> browser,
                                           CefRefPtr<CefFrame> frame) {
  if (browser && !browser->IsValid())
    return nullptr;
  if (!frame && browser)
    frame = browser->GetMainFrame();
  if (!frame || !frame->IsValid())
    return nullptr;
  auto frame_browser = frame->GetBrowser();
  if (!frame_browser || (browser && !browser->IsSame(frame_browser)))
    return nullptr;
  return static_cast<CefFrameHostImpl*>(frame.get())->GetRenderFrameHost();
}

alloy_status_embedded_scope_t PublicScope(
    std::optional<site_records::EmbeddedStateScope> scope) {
  if (!scope)
    return ALLOY_EMBEDDED_SCOPE_NONE;
  return *scope == site_records::EmbeddedStateScope::kPerTab
      ? ALLOY_EMBEDDED_SCOPE_PER_TAB
      : ALLOY_EMBEDDED_SCOPE_PER_OUTER_SITE;
}

// Keep the shared native and public value orders explicit at their boundary.
static_assert(DataProvider::kAdblockDefaultResources ==
              static_cast<DataProvider>(ALLOY_DATA_PROVIDER_ADBLOCK_DEFAULT_RESOURCES));
static_assert(DataProvider::kAdblockFilterCatalog ==
              static_cast<DataProvider>(ALLOY_DATA_PROVIDER_ADBLOCK_FILTER_CATALOG));
static_assert(DataProvider::kAdblockFilters ==
              static_cast<DataProvider>(ALLOY_DATA_PROVIDER_ADBLOCK_FILTERS));
static_assert(DataProvider::kLocalDataFiles ==
              static_cast<DataProvider>(ALLOY_DATA_PROVIDER_LOCAL_DATA_FILES));
static_assert(DataProvider::kSpellcheckDictionary ==
              static_cast<DataProvider>(ALLOY_DATA_PROVIDER_SPELLCHECK_DICTIONARY));
static_assert(DataState::kNotConfigured == static_cast<DataState>(ALLOY_DATA_NOT_CONFIGURED));
static_assert(DataState::kDirectoryInvalid == static_cast<DataState>(ALLOY_DATA_DIRECTORY_INVALID));
static_assert(DataState::kLoading == static_cast<DataState>(ALLOY_DATA_LOADING));
static_assert(DataState::kReady == static_cast<DataState>(ALLOY_DATA_READY));
static_assert(DataState::kFailed == static_cast<DataState>(ALLOY_DATA_FAILED));
static_assert(Capability::kGuestMode == static_cast<Capability>(ALLOY_CAPABILITY_GUEST_MODE));
static_assert(Capability::kGuestGpuFrames == static_cast<Capability>(ALLOY_CAPABILITY_GUEST_GPU_FRAMES));
static_assert(Capability::kCaptureProviders == static_cast<Capability>(ALLOY_CAPABILITY_CAPTURE_PROVIDERS));
static_assert(Capability::kEncryptedProfiles == static_cast<Capability>(ALLOY_CAPABILITY_ENCRYPTED_PROFILES));
static_assert(Capability::kAdblockShield == static_cast<Capability>(ALLOY_CAPABILITY_ADBLOCK_SHIELD));
static_assert(Capability::kSpellcheck == static_cast<Capability>(ALLOY_CAPABILITY_SPELLCHECK));
static_assert(Capability::kDevToolsProtocol == static_cast<Capability>(ALLOY_CAPABILITY_DEVTOOLS_PROTOCOL));
static_assert(Capability::kRegularGpuFrames == static_cast<Capability>(ALLOY_CAPABILITY_REGULAR_GPU_FRAMES));
static_assert(Capability::kGuestDevTools == static_cast<Capability>(ALLOY_CAPABILITY_GUEST_DEVTOOLS));
static_assert(Capability::kGuestCertificates == static_cast<Capability>(ALLOY_CAPABILITY_GUEST_CERTIFICATES));
static_assert(CapabilityState::kAvailable == static_cast<CapabilityState>(ALLOY_CAPABILITY_AVAILABLE));
static_assert(CapabilityState::kCompiledOut == static_cast<CapabilityState>(ALLOY_CAPABILITY_COMPILED_OUT));
static_assert(CapabilityState::kUnsupportedComposition == static_cast<CapabilityState>(ALLOY_CAPABILITY_UNSUPPORTED_COMPOSITION));
static_assert(CapabilityState::kUnavailableEnvironment == static_cast<CapabilityState>(ALLOY_CAPABILITY_UNAVAILABLE_ENVIRONMENT));
static_assert(CapabilityState::kDataNotReady == static_cast<CapabilityState>(ALLOY_CAPABILITY_DATA_NOT_READY));
static_assert(brave_shields::mojom::AdBlockMode::AGGRESSIVE ==
              static_cast<brave_shields::mojom::AdBlockMode>(ALLOY_ADBLOCK_AGGRESSIVE));
static_assert(brave_shields::mojom::AdBlockMode::STANDARD ==
              static_cast<brave_shields::mojom::AdBlockMode>(ALLOY_ADBLOCK_STANDARD));
static_assert(brave_shields::mojom::AdBlockMode::ALLOW ==
              static_cast<brave_shields::mojom::AdBlockMode>(ALLOY_ADBLOCK_ALLOW));
static_assert(brave_shields::mojom::FingerprintMode::STRICT_MODE ==
              static_cast<brave_shields::mojom::FingerprintMode>(ALLOY_FINGERPRINT_STRICT));
static_assert(brave_shields::mojom::FingerprintMode::STANDARD_MODE ==
              static_cast<brave_shields::mojom::FingerprintMode>(ALLOY_FINGERPRINT_STANDARD));
static_assert(brave_shields::mojom::FingerprintMode::ALLOW_MODE ==
              static_cast<brave_shields::mojom::FingerprintMode>(ALLOY_FINGERPRINT_ALLOW));
static_assert(CookieBlocking::kAllow == static_cast<CookieBlocking>(ALLOY_COOKIE_ALLOW));
static_assert(CookieBlocking::kThirdParty == static_cast<CookieBlocking>(ALLOY_COOKIE_BLOCK_THIRD_PARTY));
static_assert(CookieBlocking::kBlock == static_cast<CookieBlocking>(ALLOY_COOKIE_BLOCK));

}  // namespace

ReadinessObservation::ReadinessObservation(Profile& profile,
                                           ReadinessDelivery delivery)
    : profile_(profile.GetWeakPtr()), delivery_(std::move(delivery)) {
  process_ = ProcessDataReadiness().Subscribe(this);
  if (HasExplicitAdblockOwner(profile)) {
    // Start the admitted native owner if the embedder subscribed before
    // creating its first view. Stateless contexts cannot create this owner.
    if (auto* service = brave_shields::AdBlockServiceForContext(profile))
      adblock_ = service->BundledFiltersReadiness().Subscribe(this);
  }
  if (auto* owner = DictionaryOwner(profile, true))
    dictionary_ = owner->Subscribe(this);
  last_ = ReadProfile(profile);
}

void ReadinessObservation::OnDataReadinessChanged(DataProvider,
                                                   ProviderReadiness) {
  if (!profile_ || !IsAdmitted(*profile_))
    return;
  auto current = ReadProfile(*profile_);
  if (last_.providers == current.providers &&
      last_.dictionaries == current.dictionaries)
    return;
  last_ = current;
  // The callback may replace or remove this registration synchronously.
  auto notify = delivery_;
  notify.Run(std::move(current));
}

CefRefPtr<AlloyDataReadiness> MakeReadiness(DataReadinessSnapshot data) {
  return new Readiness(std::move(data));
}

CefRefPtr<AlloyEffectiveProtection> MakeProtection(ProtectionSnapshot data) {
  return new Protection(data);
}

std::optional<DataReadinessSnapshot> ReadReadiness(
    const CefRefPtr<CefRequestContext>& context) {
  auto* profile = ResolveProfile(context);
  return profile ? std::make_optional(ReadProfile(*profile)) : std::nullopt;
}

bool ObserveReadiness(CefRefPtr<CefRequestContext> context,
                      ReadinessDelivery delivery) {
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !context)
    return false;
  auto* impl = static_cast<CefRequestContextImpl*>(context.get());
  // An observer can be removed after its profile has ended.
  if (!delivery) {
    impl->SetAlloyReadinessObservation(nullptr);
    return true;
  }
  auto* profile = ResolveProfile(context);
  if (!profile)
    return false;
  impl->SetAlloyReadinessObservation(
      std::make_unique<ReadinessObservation>(*profile, std::move(delivery)));
  return true;
}

}  // namespace alloy::status

CefRefPtr<AlloyDataReadiness> AlloyGetDataReadiness(
    CefRefPtr<CefRequestContext> context) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto data = alloy::status::ReadReadiness(context);
  return data ? alloy::status::MakeReadiness(std::move(*data)) : nullptr;
}

bool AlloyObserveDataReadiness(
    CefRefPtr<CefRequestContext> context,
    CefRefPtr<AlloyDataReadinessObserver> observer) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  alloy::status::ReadinessDelivery delivery;
  if (observer) {
    delivery = base::BindRepeating(
        [](const CefRefPtr<AlloyDataReadinessObserver>& target,
           alloy::status::DataReadinessSnapshot data) {
          target->OnDataReadinessChanged(
              alloy::status::MakeReadiness(std::move(data)));
        },
        std::move(observer));
  }
  return alloy::status::ObserveReadiness(std::move(context), std::move(delivery));
}

CefRefPtr<AlloyCapabilityStatus> AlloyQueryCapability(
    alloy_capability_t capability) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  using namespace alloy::status;
  if (static_cast<unsigned>(capability) > ALLOY_CAPABILITY_GUEST_CERTIFICATES)
    return nullptr;
  auto data = ProcessDataReadiness().GetSnapshot();
  bool engine_ready = false;
  if (CONTEXT_STATE_VALID()) {
    if (!CEF_CURRENTLY_ON_UIT())
      return nullptr;
    engine_ready = true;
    if (auto* profile = ResolveProfile(CefRequestContext::GetGlobalContext()))
      data = ReadProfile(*profile);
  }
  RegularGpuEvidence regular_gpu;
#if BUILDFLAG(IS_LINUX)
  if (capability == ALLOY_CAPABILITY_REGULAR_GPU_FRAMES) {
    regular_gpu.engine_initialized = engine_ready;
    if (const auto* command = base::CommandLine::ForCurrentProcess()) {
      regular_gpu.headless_ozone =
          command->GetSwitchValueASCII("ozone-platform") == "headless";
      regular_gpu.render_node =
          command->GetSwitchValueASCII("alloy-headless-render-node");
    }
    if (engine_ready && regular_gpu.headless_ozone &&
        alloy::gpu::GpuAdapterPath(regular_gpu.render_node)) {
      auto* gpu_data = content::GpuDataManagerImpl::GetInstance();
      regular_gpu.gpu_compositing_active =
          gpu_data && !gpu_data->IsGpuCompositingDisabled();
      if (regular_gpu.gpu_compositing_active) {
        regular_gpu.copier_ready =
            alloy::gpu::ProbeNativeGpuCopier(regular_gpu.render_node);
      }
    }
  }
#else
  (void)engine_ready;
#endif
  return new CapabilityResult(
      QueryCapability(static_cast<Capability>(capability), data, regular_gpu));
}

bool AlloySetAdblockMode(CefRefPtr<CefRequestContext> context,
                         alloy_adblock_mode_t mode) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  const auto native = static_cast<brave_shields::mojom::AdBlockMode>(mode);
  auto* profile = alloy::status::ResolveProfile(context);
  return profile && brave_shields::mojom::IsKnownEnumValue(native) &&
         alloy::status::SetDefaultAdblockMode(*profile, native);
}

CefRefPtr<AlloyEffectiveProtection> AlloyGetEffectiveProtection(
    CefRefPtr<CefRequestContext> context,
    const CefString& origin,
    CefRefPtr<CefBrowser> browser,
    CefRefPtr<CefFrame> frame) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  using namespace alloy::status;
  auto* profile = ResolveProfile(context);
  if (!profile)
    return nullptr;
  const bool document_requested = browser || frame;
  auto* document = document_requested
      ? ResolveDocument(std::move(browser), std::move(frame))
      : nullptr;
  if (document_requested && !document)
    return nullptr;
  auto data = QueryEffectiveProtection(*profile, GURL(origin.ToString()), document);
  if (!data)
    return nullptr;
  return MakeProtection({
      data->shields_enabled,
      static_cast<alloy_adblock_mode_t>(data->adblock_mode),
      static_cast<alloy_fingerprint_mode_t>(data->fingerprint_mode),
      data->noscript_enabled,
      static_cast<alloy_cookie_blocking_t>(data->cookie_blocking),
      data->adblock_data_ready,
      data->custom_filters_active,
      PublicScope(data->embedded_state_scope),
  });
}
