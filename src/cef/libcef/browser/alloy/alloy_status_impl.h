// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CEF_LIBCEF_BROWSER_ALLOY_ALLOY_STATUS_IMPL_H_
#define CEF_LIBCEF_BROWSER_ALLOY_ALLOY_STATUS_IMPL_H_

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "brave/alloy/status/data_readiness.h"
#include "cef/include/alloy/alloy_status.h"

class Profile;

namespace alloy::status {

// Copied values used by both library-side CEF and the guest client adapter.
struct ProtectionSnapshot {
  bool shields_enabled;
  alloy_adblock_mode_t adblock_mode;
  alloy_fingerprint_mode_t fingerprint_mode;
  bool noscript_enabled;
  alloy_cookie_blocking_t cookie_blocking;
  bool adblock_data_ready;
  bool custom_filters_active;
  alloy_status_embedded_scope_t embedded_state_scope;
};

CefRefPtr<AlloyDataReadiness> MakeReadiness(DataReadinessSnapshot data);
CefRefPtr<AlloyEffectiveProtection> MakeProtection(ProtectionSnapshot data);

using ReadinessDelivery = base::RepeatingCallback<void(DataReadinessSnapshot)>;

// Subscriptions live on the UI sequence for the request context wrapper that
// registered them. An encrypted profile ends when it is locked, although the
// wrapper is still there; its registration is then silent.
class ReadinessObservation final : public DataReadiness::Observer {
 public:
  ReadinessObservation(Profile& profile, ReadinessDelivery delivery);
  void OnDataReadinessChanged(DataProvider, ProviderReadiness) override;

 private:
  const base::WeakPtr<Profile> profile_;
  const ReadinessDelivery delivery_;
  DataReadinessSnapshot last_;
  base::ScopedClosureRunner process_;
  base::ScopedClosureRunner adblock_;
  base::ScopedClosureRunner dictionary_;
};

bool ObserveReadiness(CefRefPtr<CefRequestContext> context,
                      ReadinessDelivery delivery);
std::optional<DataReadinessSnapshot> ReadReadiness(
    const CefRefPtr<CefRequestContext>& context);

}  // namespace alloy::status

#endif  // CEF_LIBCEF_BROWSER_ALLOY_ALLOY_STATUS_IMPL_H_
