// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_
#define CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_

#include <cstdint>
#include <string>
#include <vector>

#include "base/functional/callback.h"
#include "mojo/public/cpp/bindings/struct_ptr.h"
#include "services/network/public/mojom/network_context.mojom-forward.h"

namespace content {
class BrowserContext;
}

namespace alloy {

// In-memory policy shared by initial configuration and live fanout. Owned on
// the UI sequence by ProfileNetworkContextService. Every NetworkContext gets the
// app's policy together with the sites that the profile itself refuses, so the app
// can neither see those in its policy nor admit them by changing it.
class AlloyProfileParentalPolicy {
 public:
  // The profile's own list for this context, which can be null in tests.
  using RefusedSites =
      base::RepeatingCallback<std::vector<std::string>(content::BrowserContext*)>;
  AlloyProfileParentalPolicy();
  explicit AlloyProfileParentalPolicy(RefusedSites refused_sites);
  ~AlloyProfileParentalPolicy();

  bool Update(content::BrowserContext& context,
              uint32_t denied_classes,
              std::vector<std::string> denied_hosts);
  void Configure(content::BrowserContext* context,
                 network::mojom::NetworkContextParams& params) const;
  // After the refused sites have changed. `done` runs once every loaded
  // NetworkContext goes by the new list.
  void Refresh(content::BrowserContext& context, base::OnceClosure done) const;

 private:
  network::mojom::AlloyParentalPolicyPtr Effective(
      content::BrowserContext* context) const;

  const RefusedSites refused_sites_;
  // Of the app. Null until it sets one.
  network::mojom::AlloyParentalPolicyPtr policy_;
};

}  // namespace alloy

#endif  // CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_
