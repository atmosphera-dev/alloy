// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "chrome/browser/net/alloy_profile_parental_policy.h"

#include <utility>

#include "content/public/browser/browser_context.h"
#include "content/public/browser/storage_partition.h"
#include "net/base/alloy_guard_policy.h"
#include "services/network/public/mojom/network_context.mojom.h"

namespace alloy {

AlloyProfileParentalPolicy::AlloyProfileParentalPolicy() = default;
AlloyProfileParentalPolicy::~AlloyProfileParentalPolicy() = default;

bool AlloyProfileParentalPolicy::Update(
    content::BrowserContext& context,
    uint32_t denied_classes,
    std::vector<std::string> denied_hosts) {
  if (!net::CanonicalizeAlloyGuardHosts(denied_hosts))
    return false;
  policy_ = network::mojom::AlloyParentalPolicy::New(denied_classes,
                                                   std::move(denied_hosts));
  context.ForEachLoadedStoragePartition([&](content::StoragePartition* partition) {
    partition->ForEachNetworkContext(
        [&](network::mojom::NetworkContext* network_context,
            cert_verifier::mojom::CertVerifierServiceUpdater*) {
          network_context->SetAlloyParentalPolicy(policy_.Clone());
        });
  });
  return true;
}

void AlloyProfileParentalPolicy::Configure(
    network::mojom::NetworkContextParams& params) const {
  params.alloy_parental_policy = policy_.Clone();
}

}  // namespace alloy
