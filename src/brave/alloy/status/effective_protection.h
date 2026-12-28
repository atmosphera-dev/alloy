// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef BRAVE_ALLOY_STATUS_EFFECTIVE_PROTECTION_H_
#define BRAVE_ALLOY_STATUS_EFFECTIVE_PROTECTION_H_

#include <optional>

#include "brave/alloy/status/data_readiness.h"
#include "brave/components/brave_shields/core/common/shields_settings.mojom-shared.h"
#include "net/cookies/cookie_setting_override.h"

class GURL;

namespace brave_shields {
class BraveShieldsSettingsService;
}  // namespace brave_shields
namespace content {
class BrowserContext;
class RenderFrameHost;
}  // namespace content
namespace content_settings {
class CookieSettings;
}  // namespace content_settings
namespace net {
class IsolationInfo;
}  // namespace net
namespace url {
class Origin;
}  // namespace url
namespace alloy::site_records {
enum class EmbeddedStateScope;
}  // namespace alloy::site_records

namespace alloy::status {

enum class CookieBlocking { kAllow, kThirdParty, kBlock };

struct EffectiveProtection {
  bool shields_enabled = false;
  brave_shields::mojom::AdBlockMode adblock_mode =
      brave_shields::mojom::AdBlockMode::ALLOW;
  brave_shields::mojom::FingerprintMode fingerprint_mode =
      brave_shields::mojom::FingerprintMode::ALLOW_MODE;
  bool noscript_enabled = false;
  CookieBlocking cookie_blocking = CookieBlocking::kAllow;
  bool adblock_data_ready = false;
  bool custom_filters_active = false;
  std::optional<site_records::EmbeddedStateScope> embedded_state_scope;
};

// Read the process registry and replace its filter result for explicit
// contexts with evidence from their own existing AdBlock service.
DataReadinessSnapshot ReadAdblockReadiness(content::BrowserContext& context);

bool HasExplicitAdblockOwner(content::BrowserContext& context);

CookieBlocking ReadCookieBlocking(
    const content_settings::CookieSettings& cookies,
    const url::Origin& origin,
    const net::IsolationInfo* document_isolation,
    net::CookieSettingOverrides document_overrides);

EffectiveProtection ReadProtectionSettings(
    brave_shields::BraveShieldsSettingsService& shields,
    const GURL& origin,
    CookieBlocking cookies,
    const DataReadinessSnapshot& data,
    bool custom_filters_active,
    std::optional<site_records::EmbeddedStateScope> scope);

// UI sequence. A supplied document must be live, admitted and match the
// queried context and origin. Its captured embed exception is authoritative.
// Sets the ad blocking mode of all sites that have none of their own. False for
// a context that is ending.
bool SetDefaultAdblockMode(content::BrowserContext& context,
                           brave_shields::mojom::AdBlockMode mode);

std::optional<EffectiveProtection> QueryEffectiveProtection(
    content::BrowserContext& context,
    const GURL& origin,
    content::RenderFrameHost* document = nullptr);

}  // namespace alloy::status

#endif  // BRAVE_ALLOY_STATUS_EFFECTIVE_PROTECTION_H_
