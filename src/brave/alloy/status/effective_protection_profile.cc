// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/effective_protection.h"

#include "brave/alloy/site_records/native_profile_configuration.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "brave/browser/brave_shields/brave_shields_settings_service_factory.h"
#include "brave/browser/brave_shields/profile_adblock_service_factory.h"
#include "brave/components/brave_shields/content/browser/ad_block_service.h"
#include "brave/components/brave_shields/core/browser/brave_shields_settings_service.h"
#include "chrome/browser/content_settings/cookie_settings_factory.h"
#include "chrome/browser/profiles/profile.h"
#include "components/content_settings/core/browser/cookie_settings.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/render_frame_host.h"
#include "net/cookies/alloy_cookie_settings.h"
#include "url/origin.h"

namespace alloy::status {

bool HasExplicitAdblockOwner(content::BrowserContext& context) {
  return site_records::RequestContextPolicy::Get(context) ||
         site_records::NativeProfileConfiguration::Get(context);
}

DataReadinessSnapshot ReadAdblockReadiness(content::BrowserContext& context) {
  auto data = ProcessDataReadiness().GetSnapshot();
  if (HasExplicitAdblockOwner(context)) {
    constexpr auto filters = DataProvider::kAdblockFilters;
    auto* adblock = brave_shields::ExistingAdBlockServiceForContext(context);
    auto& entry = data.providers[static_cast<std::size_t>(filters)];
    // Unavailable owners have no accepted filter generation. Preserve
    // directory failures, which apply to every owner in this process.
    if (adblock) {
      entry = adblock->BundledFiltersReadiness().GetSnapshot().Get(filters);
    } else if (entry.state != DataState::kDirectoryInvalid) {
      entry = {};
    }
  }
  return data;
}

bool SetDefaultAdblockMode(content::BrowserContext& context,
                           brave_shields::mojom::AdBlockMode mode) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const auto* configuration =
      site_records::NativeProfileConfiguration::Get(context);
  if (context.ShutdownStarted() ||
      (configuration && !configuration->admitted())) {
    return false;
  }
  auto* shields = BraveShieldsSettingsServiceFactory::GetForProfile(
      Profile::FromBrowserContext(&context));
  if (!shields) {
    return false;
  }
  shields->SetDefaultAdBlockMode(mode);
  return true;
}

std::optional<EffectiveProtection> QueryEffectiveProtection(
    content::BrowserContext& context,
    const GURL& origin,
    content::RenderFrameHost* document) {
  DCHECK_CURRENTLY_ON(content::BrowserThread::UI);
  const auto principal = url::Origin::Create(origin);
  const auto* configuration =
      site_records::NativeProfileConfiguration::Get(context);
  if (context.ShutdownStarted() || principal.opaque() ||
      !principal.GetURL().SchemeIsHTTPOrHTTPS() ||
      (configuration && !configuration->admitted())) {
    return std::nullopt;
  }
  auto shields_origin = principal;
  if (document) {
    if (!document->IsActive() || document->GetBrowserContext() != &context ||
        document->GetLastCommittedOrigin() != principal ||
        !content::AlloyDocumentStateAdmitted(document)) {
      return std::nullopt;
    }
    auto* outer = document->GetOutermostMainFrame();
    shields_origin = outer->GetLastCommittedOrigin();
    if (!outer->IsActive() || !content::AlloyDocumentStateAdmitted(outer) ||
        shields_origin.opaque()) {
      return std::nullopt;
    }
  }

  auto* profile = Profile::FromBrowserContext(&context);
  auto* shields = BraveShieldsSettingsServiceFactory::GetForProfile(profile);
  auto cookies = CookieSettingsFactory::GetForProfile(profile);
  if (!shields || !cookies) {
    return std::nullopt;
  }

  const net::IsolationInfo* isolation = nullptr;
  net::CookieSettingOverrides overrides;
  if (document) {
    isolation = &document->GetIsolationInfoForSubresources();
    overrides = document->GetCookieSettingOverrides();
    net::ApplyAlloyCookieOrigin(
        content::AlloyConsideredFirstPartyCookieOrigin(
            content::AlloyDocumentStateOwner(document), &context),
        principal.GetURL(), overrides);
  }
  auto* adblock = brave_shields::ExistingAdBlockServiceForContext(context);
  return ReadProtectionSettings(
      *shields, shields_origin.GetURL(),
      ReadCookieBlocking(*cookies, principal, isolation, overrides),
      ReadAdblockReadiness(context),
      adblock && adblock->HasActiveCustomFilters(),
      content::GetAttachedAlloyEmbeddedStateScope(context));
}

}  // namespace alloy::status
