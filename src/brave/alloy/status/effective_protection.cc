// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/effective_protection.h"

#include "brave/components/brave_shields/core/browser/brave_shields_settings_service.h"
#include "components/content_settings/core/browser/cookie_settings.h"
#include "net/base/isolation_info.h"
#include "url/origin.h"

namespace alloy::status {

// Report native access to unpartitioned cookies. Temporary/partitioned jars
// can remain usable under a third-party cookie block.
CookieBlocking ReadCookieBlocking(
    const content_settings::CookieSettings& cookies,
    const url::Origin& origin,
    const net::IsolationInfo* document_isolation,
    net::CookieSettingOverrides document_overrides) {
  const GURL url = origin.GetURL();
  if (document_isolation &&
      cookies.IsFullCookieAccessAllowed(
          url, document_isolation->site_for_cookies(),
          document_isolation->top_frame_origin(), document_overrides,
          std::nullopt)) {
    return CookieBlocking::kAllow;
  }
  const auto first_party = net::SiteForCookies::FromOrigin(origin);
  if (!cookies.IsFullCookieAccessAllowed(url, first_party, origin, {},
                                        std::nullopt)) {
    return CookieBlocking::kBlock;
  }
  if (document_isolation || cookies.ShouldBlockThirdPartyCookies()) {
    return CookieBlocking::kThirdParty;
  }
  return CookieBlocking::kAllow;
}

EffectiveProtection ReadProtectionSettings(
    brave_shields::BraveShieldsSettingsService& shields,
    const GURL& origin,
    CookieBlocking cookies,
    const DataReadinessSnapshot& data,
    bool custom_filters_active,
    std::optional<site_records::EmbeddedStateScope> scope) {
  EffectiveProtection result;
  result.cookie_blocking = cookies;
  result.embedded_state_scope = scope;
  result.adblock_data_ready = HasBundledAdblockData(data);
  result.shields_enabled = shields.IsBraveShieldsEnabled(origin);
  if (result.shields_enabled) {
    result.adblock_mode = shields.GetAdBlockMode(origin);
    result.fingerprint_mode = shields.GetFingerprintMode(origin);
    result.noscript_enabled = shields.IsNoScriptEnabled(origin);
    result.custom_filters_active =
        custom_filters_active &&
        result.adblock_mode != brave_shields::mojom::AdBlockMode::ALLOW;
  }
  return result;
}

}  // namespace alloy::status
