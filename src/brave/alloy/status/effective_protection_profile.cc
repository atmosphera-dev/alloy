// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/effective_protection.h"

#include "brave/alloy/site_records/native_profile_configuration.h"
#include "brave/alloy/site_records/request_context_policy.h"
#include "brave/browser/brave_shields/brave_shields_settings_service_factory.h"
#include "brave/browser/brave_shields/profile_adblock_service_factory.h"
#include "brave/components/brave_shields/content/browser/ad_block_service.h"
#include "chrome/browser/content_settings/cookie_settings_factory.h"
#include "chrome/browser/profiles/profile.h"
#include "components/content_settings/core/browser/cookie_settings.h"
#include "content/public/browser/alloy_document_state.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/browser_thread.h"
#include "content/public/browser/render_frame_host.h"
#include "net/base/isolation_info.h"
#include "net/cookies/alloy_cookie_settings.h"
#include "url/origin.h"

namespace alloy::status {
namespace {

// Report native access to unpartitioned cookies. Temporary/partitioned jars
// can remain usable under a third-party cookie block.
CookieBlocking ReadCookieBlocking(
    const content_settings::CookieSettings& cookies,
    const url::Origin& origin,
    content::RenderFrameHost* document) {
  const GURL url = origin.GetURL();
  const auto first_party = net::SiteForCookies::FromOrigin(origin);
  if (!cookies.IsFullCookieAccessAllowed(url, first_party, origin, {},
                                        std::nullopt)) {
    return CookieBlocking::kBlock;
  }
  if (!document) {
    return cookies.ShouldBlockThirdPartyCookies() ? CookieBlocking::kThirdParty
                                                  : CookieBlocking::kAllow;
  }

  auto overrides = document->GetCookieSettingOverrides();
  net::ApplyAlloyCookieOrigin(
      content::AlloyConsideredFirstPartyCookieOrigin(
          content::AlloyDocumentStateOwner(document),
          document->GetBrowserContext()),
      url, overrides);
  const auto& isolation = document->GetIsolationInfoForSubresources();
  if (!cookies.IsFullCookieAccessAllowed(url, isolation.site_for_cookies(),
                                        isolation.top_frame_origin(),
                                        overrides, std::nullopt)) {
    return CookieBlocking::kThirdParty;
  }
  return CookieBlocking::kAllow;
}

}  // namespace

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

  auto* adblock = brave_shields::ExistingAdBlockServiceForContext(context);
  return ReadProtectionSettings(
      *shields, shields_origin.GetURL(),
      ReadCookieBlocking(*cookies, principal, document),
      ReadAdblockReadiness(context),
      adblock && adblock->HasActiveCustomFilters(),
      content::GetAttachedAlloyEmbeddedStateScope(context));
}

}  // namespace alloy::status
