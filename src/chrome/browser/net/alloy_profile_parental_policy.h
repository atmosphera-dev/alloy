// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_
#define CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_

#include <cstdint>
#include <string>
#include <vector>

#include "mojo/public/cpp/bindings/struct_ptr.h"
#include "services/network/public/mojom/network_context.mojom-forward.h"

namespace content {
class BrowserContext;
}

namespace alloy {

// In-memory policy shared by initial configuration and live fanout. Owned on
// the UI sequence by ProfileNetworkContextService.
class AlloyProfileParentalPolicy {
 public:
  AlloyProfileParentalPolicy();
  ~AlloyProfileParentalPolicy();

  bool Update(content::BrowserContext& context,
              uint32_t denied_classes,
              std::vector<std::string> denied_hosts);
  void Configure(network::mojom::NetworkContextParams& params) const;

 private:
  network::mojom::AlloyParentalPolicyPtr policy_;
};

}  // namespace alloy

#endif  // CHROME_BROWSER_NET_ALLOY_PROFILE_PARENTAL_POLICY_H_
