// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "chrome/browser/net/alloy_profile_parental_policy.h"

#include <utility>

#include "base/barrier_closure.h"
#include "base/check.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "brave/alloy/site_records/native_profile_configuration.h"
#include "content/public/browser/browser_context.h"
#include "content/public/browser/storage_partition.h"
#include "mojo/public/cpp/bindings/callback_helpers.h"
#include "net/base/alloy_guard_policy.h"
#include "services/network/public/mojom/network_context.mojom.h"

namespace alloy {

namespace {

std::vector<std::string> SitesRefusedByProfile(
    content::BrowserContext* context) {
  const auto* configuration =
      context ? site_records::NativeProfileConfiguration::Get(*context)
              : nullptr;
  return configuration ? configuration->refused_sites()
                       : std::vector<std::string>();
}

}  // namespace

AlloyProfileParentalPolicy::AlloyProfileParentalPolicy()
    : AlloyProfileParentalPolicy(base::BindRepeating(&SitesRefusedByProfile)) {}
AlloyProfileParentalPolicy::AlloyProfileParentalPolicy(
    RefusedSites refused_sites)
    : refused_sites_(std::move(refused_sites)) {}
AlloyProfileParentalPolicy::~AlloyProfileParentalPolicy() = default;

bool AlloyProfileParentalPolicy::Update(
    content::BrowserContext& context,
    uint32_t denied_classes,
    std::vector<std::string> denied_hosts) {
  if (!net::CanonicalizeAlloyGuardHosts(denied_hosts))
    return false;
  policy_ = network::mojom::AlloyParentalPolicy::New(denied_classes,
                                                   std::move(denied_hosts));
  Refresh(context, base::DoNothing());
  return true;
}

void AlloyProfileParentalPolicy::Configure(
    content::BrowserContext* context,
    network::mojom::NetworkContextParams& params) const {
  params.alloy_parental_policy = Effective(context);
}

void AlloyProfileParentalPolicy::Refresh(content::BrowserContext& context,
                                         base::OnceClosure done) const {
  auto policy = Effective(&context);
  if (!policy)
    policy = network::mojom::AlloyParentalPolicy::New();
  std::vector<network::mojom::NetworkContext*> networks;
  context.ForEachLoadedStoragePartition([&](content::StoragePartition* partition) {
    partition->ForEachNetworkContext(
        [&](network::mojom::NetworkContext* network_context,
            cert_verifier::mojom::CertVerifierServiceUpdater*) {
          networks.push_back(network_context);
        });
  });
  // One that ends without an answer sends nothing more, and its successor is
  // configured with the new list.
  auto applied = base::BarrierClosure(networks.size(), std::move(done));
  for (auto* network : networks) {
    network->SetAlloyParentalPolicy(
        policy.Clone(), mojo::WrapCallbackWithDefaultInvokeIfNotRun(
                            base::OnceClosure(applied)));
  }
}

network::mojom::AlloyParentalPolicyPtr AlloyProfileParentalPolicy::Effective(
    content::BrowserContext* context) const {
  auto refused = refused_sites_.Run(context);
  auto policy = policy_.Clone();
  if (refused.empty())
    return policy;
  if (!policy)
    policy = network::mojom::AlloyParentalPolicy::New();
  // A record's domain is a host or a registrable domain, as the guard has them.
  CHECK(net::CanonicalizeAlloyGuardHosts(refused));
  policy->denied_hosts.insert(policy->denied_hosts.end(), refused.begin(),
                              refused.end());
  return policy;
}

}  // namespace alloy
