// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "cef/libcef/browser/alloy/alloy_guard_impl.h"

#include <utility>

#include "base/functional/bind.h"
#include "cef/libcef/browser/browser_context.h"
#include "cef/libcef/browser/context.h"
#include "cef/libcef/browser/request_context_impl.h"
#include "cef/libcef/browser/thread_util.h"
#include "cef/libcef/common/api_version_util.h"
#include "chrome/browser/net/alloy_traffic_prefs.h"
#include "chrome/browser/net/profile_network_context_service.h"
#include "chrome/browser/net/profile_network_context_service_factory.h"
#include "chrome/browser/profiles/profile.h"
#include "net/base/alloy_guard_policy.h"
#include "net/base/alloy_traffic_class.h"

namespace {

class TrafficSettingStateImpl final : public AlloyTrafficSettingState {
 public:
  explicit TrafficSettingStateImpl(alloy::TrafficSettingState state)
      : state_(state) {}
  bool IsEnabled() override { return state_.enabled; }
  bool IsManaged() override { return state_.managed; }
  bool IsUserModifiable() override { return state_.user_modifiable; }

 private:
  const alloy::TrafficSettingState state_;
  IMPLEMENT_REFCOUNTING(TrafficSettingStateImpl);
};

class TrafficSettings final : public AlloyTrafficSettings {
 public:
  explicit TrafficSettings(alloy::guard::TrafficStates states)
      : states_(std::move(states)) {}
  CefRefPtr<AlloyTrafficSettingState> Get(alloy_traffic_setting_t setting) override {
    const auto index = static_cast<size_t>(setting);
    return index < states_.size() ? states_[index] : nullptr;
  }

 private:
  const alloy::guard::TrafficStates states_;
  IMPLEMENT_REFCOUNTING(TrafficSettings);
};

class BlockEvent final : public AlloyBlockEvent {
 public:
  BlockEvent(alloy_traffic_class_t traffic_class,
             alloy_block_reason_t reason,
             CefString url_or_host,
             CefString entry_point,
             uint32_t dropped_before,
             uint64_t view_id,
             uint64_t document_id)
      : traffic_class_(traffic_class),
        reason_(reason),
        url_or_host_(std::move(url_or_host)),
        entry_point_(std::move(entry_point)),
        dropped_before_(dropped_before),
        view_id_(view_id),
        document_id_(document_id) {}
  alloy_traffic_class_t GetTrafficClass() override { return traffic_class_; }
  alloy_block_reason_t GetReason() override { return reason_; }
  CefString GetUrlOrHost() override { return url_or_host_; }
  CefString GetEntryPoint() override { return entry_point_; }
  uint32_t GetDroppedBefore() override { return dropped_before_; }
  uint64_t GetViewId() override { return view_id_; }
  uint64_t GetDocumentId() override { return document_id_; }

 private:
  const alloy_traffic_class_t traffic_class_;
  const alloy_block_reason_t reason_;
  const CefString url_or_host_;
  const CefString entry_point_;
  const uint32_t dropped_before_;
  const uint64_t view_id_;
  const uint64_t document_id_;
  IMPLEMENT_REFCOUNTING(BlockEvent);
};

class ParentalPolicy final : public AlloyParentalPolicy {
 public:
  ParentalPolicy(uint32_t denied_classes, const std::vector<std::string>& hosts)
      : denied_classes_(denied_classes), hosts_(hosts.begin(), hosts.end()) {}
  uint32_t GetDeniedClasses() override { return denied_classes_; }
  void GetDeniedHosts(std::vector<CefString>& hosts) override { hosts = hosts_; }

 private:
  const uint32_t denied_classes_;
  const std::vector<CefString> hosts_;
  IMPLEMENT_REFCOUNTING(ParentalPolicy);
};

std::vector<std::string> ToNativeHosts(const std::vector<CefString>& hosts) {
  std::vector<std::string> result;
  result.reserve(hosts.size());
  for (const auto& host : hosts)
    result.push_back(host.ToString());
  return result;
}

Profile* GetProfile(const CefRefPtr<CefRequestContext>& context) {
  if (!CONTEXT_STATE_VALID() || !CEF_CURRENTLY_ON_UIT() || !context)
    return nullptr;
  auto* impl = static_cast<CefRequestContextImpl*>(context.get());
  if (!impl->VerifyBrowserContext())
    return nullptr;
  auto* cef_context = impl->GetBrowserContext();
  return cef_context ? cef_context->AsProfile() : nullptr;
}

ProfileNetworkContextService* GetNetworkOwner(
    const CefRefPtr<CefRequestContext>& context) {
  auto* profile = GetProfile(context);
  return profile ? ProfileNetworkContextServiceFactory::GetForContext(profile)
                 : nullptr;
}

// Check the public and native bit positions together, since these positions
// are also used for deny-only policy masks.
static_assert(static_cast<int>(net::AlloyTrafficClass::kPageLoad) ==
              ALLOY_TRAFFIC_CLASS_PAGE_LOAD);
static_assert(static_cast<int>(net::AlloyTrafficClass::kPageDownload) ==
              ALLOY_TRAFFIC_CLASS_PAGE_DOWNLOAD);
static_assert(static_cast<int>(net::AlloyTrafficClass::kServiceWorker) ==
              ALLOY_TRAFFIC_CLASS_SERVICE_WORKER);
static_assert(static_cast<int>(net::AlloyTrafficClass::kWebSocket) ==
              ALLOY_TRAFFIC_CLASS_WEB_SOCKET);
static_assert(static_cast<int>(net::AlloyTrafficClass::kWebTransport) ==
              ALLOY_TRAFFIC_CLASS_WEB_TRANSPORT);
static_assert(static_cast<int>(net::AlloyTrafficClass::kWebRtc) ==
              ALLOY_TRAFFIC_CLASS_WEB_RTC);
static_assert(static_cast<int>(net::AlloyTrafficClass::kOnBehalfOfPage) ==
              ALLOY_TRAFFIC_CLASS_ON_BEHALF_OF_PAGE);
static_assert(static_cast<int>(net::AlloyTrafficClass::kBrowserService) ==
              ALLOY_TRAFFIC_CLASS_BROWSER_SERVICE);
static_assert(static_cast<int>(net::AlloyTrafficClass::kUnannotated) ==
              ALLOY_TRAFFIC_CLASS_UNANNOTATED);

static_assert(static_cast<int>(alloy::TrafficSetting::kFavicons) ==
              ALLOY_TRAFFIC_SETTING_FAVICONS);
static_assert(static_cast<int>(alloy::TrafficSetting::kOpenSearch) ==
              ALLOY_TRAFFIC_SETTING_OPEN_SEARCH);
static_assert(static_cast<int>(alloy::TrafficSetting::kDnsPrefetch) ==
              ALLOY_TRAFFIC_SETTING_DNS_PREFETCH);
static_assert(static_cast<int>(alloy::TrafficSetting::kPreconnect) ==
              ALLOY_TRAFFIC_SETTING_PRECONNECT);

constexpr uint32_t kDenyClassMask = (1u << ALLOY_TRAFFIC_CLASS_UNKNOWN) - 1;

}  // namespace

namespace alloy::guard {

CefRefPtr<AlloyTrafficSettingState> MakeTrafficSettingState(
    bool enabled, bool managed, bool user_modifiable) {
  return new TrafficSettingStateImpl({enabled, managed, user_modifiable});
}

CefRefPtr<AlloyTrafficSettings> MakeTrafficSettings(TrafficStates states) {
  return new TrafficSettings(std::move(states));
}

CefRefPtr<AlloyBlockEvent> MakeBlockEvent(
    alloy_traffic_class_t traffic_class,
    alloy_block_reason_t reason,
    CefString url_or_host,
    CefString entry_point,
    uint32_t dropped_before,
    uint64_t view_id,
    uint64_t document_id) {
  return new BlockEvent(traffic_class, reason, std::move(url_or_host),
                        std::move(entry_point), dropped_before, view_id,
                        document_id);
}

bool ObserveBlockEvents(CefRefPtr<CefRequestContext> context,
                        BlockEventDelivery observer) {
  auto* owner = GetNetworkOwner(context);
  if (!owner)
    return false;
  if (!observer)
    return owner->ObserveAlloyBlockEvents({});
  return owner->ObserveAlloyBlockEvents(base::BindRepeating(
      [](const BlockEventDelivery& notify,
         network::mojom::AlloyGuardBlockEventPtr event, base::OnceClosure done) {
        const auto traffic_class =
            event->traffic_class <= ALLOY_TRAFFIC_CLASS_UNANNOTATED
                ? static_cast<alloy_traffic_class_t>(event->traffic_class)
                : ALLOY_TRAFFIC_CLASS_UNKNOWN;
        const auto reason = event->reason <= ALLOY_BLOCK_REASON_OTHER
                                ? static_cast<alloy_block_reason_t>(event->reason)
                                : ALLOY_BLOCK_REASON_OTHER;
        notify.Run(MakeBlockEvent(traffic_class, reason, event->url_or_host,
                                  event->entry_point, event->dropped_before,
                                  /*view_id=*/0, /*document_id=*/0),
                   std::move(done));
      },
      std::move(observer)));
}

}  // namespace alloy::guard

CefRefPtr<AlloyParentalPolicy> AlloyCreateParentalPolicy(
    uint32_t denied_classes, const std::vector<CefString>& denied_hosts) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto hosts = ToNativeHosts(denied_hosts);
  if ((denied_classes & ~kDenyClassMask) ||
      !net::CanonicalizeAlloyGuardHosts(hosts)) {
    return nullptr;
  }
  return new ParentalPolicy(denied_classes, hosts);
}

CefRefPtr<AlloyTrafficSettingState> AlloyGetTrafficSetting(
    CefRefPtr<CefRequestContext> context, alloy_traffic_setting_t setting) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto* profile = GetProfile(context);
  if (!profile)
    return nullptr;
  const auto state = alloy::GetTrafficSetting(
      *profile->GetPrefs(), static_cast<alloy::TrafficSetting>(setting));
  return state ? alloy::guard::MakeTrafficSettingState(
                     state->enabled, state->managed, state->user_modifiable)
               : nullptr;
}

bool AlloySetTrafficSetting(CefRefPtr<CefRequestContext> context,
                            alloy_traffic_setting_t setting,
                            bool enabled) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto* profile = GetProfile(context);
  return profile && alloy::SetTrafficSetting(
                        *profile->GetPrefs(),
                        static_cast<alloy::TrafficSetting>(setting), enabled);
}

bool AlloyObserveTrafficSettings(
    CefRefPtr<CefRequestContext> context,
    CefRefPtr<AlloyTrafficSettingsObserver> observer) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto* owner = GetNetworkOwner(context);
  if (!owner)
    return false;
  if (!observer)
    return owner->ObserveAlloyTrafficSettings({});
  return owner->ObserveAlloyTrafficSettings(base::BindRepeating(
      [](const CefRefPtr<AlloyTrafficSettingsObserver>& notify,
         alloy::TrafficSetting changed, alloy::TrafficSettingState state) {
        notify->OnTrafficSettingChanged(
            static_cast<alloy_traffic_setting_t>(changed),
            alloy::guard::MakeTrafficSettingState(
                state.enabled, state.managed, state.user_modifiable));
      },
      std::move(observer)));
}

bool AlloySetBlockEventObserver(CefRefPtr<CefRequestContext> context,
                                CefRefPtr<AlloyBlockEventObserver> observer) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  if (!observer)
    return alloy::guard::ObserveBlockEvents(std::move(context), {});
  return alloy::guard::ObserveBlockEvents(
      std::move(context),
      base::BindRepeating(
          [](const CefRefPtr<AlloyBlockEventObserver>& notify,
             CefRefPtr<AlloyBlockEvent> event, base::OnceClosure done) {
            notify->OnBlockEvent(std::move(event));
            std::move(done).Run();
          },
          std::move(observer)));
}

bool AlloySetParentalPolicy(CefRefPtr<CefRequestContext> context,
                            CefRefPtr<AlloyParentalPolicy> policy) {
  CEF_API_REQUIRE_ADDED(CEF_EXPERIMENTAL);
  auto* owner = GetNetworkOwner(context);
  if (!owner)
    return false;
  if (!policy)
    return owner->SetAlloyParentalPolicy(0, {});
  std::vector<CefString> hosts;
  policy->GetDeniedHosts(hosts);
  return owner->SetAlloyParentalPolicy(policy->GetDeniedClasses(),
                                       ToNativeHosts(hosts));
}
