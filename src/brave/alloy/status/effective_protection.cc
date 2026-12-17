// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/status/effective_protection.h"

#include "brave/components/brave_shields/core/browser/brave_shields_settings_service.h"

namespace alloy::status {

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
