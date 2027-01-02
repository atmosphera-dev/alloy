// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef SERVICES_NETWORK_PUBLIC_CPP_ALLOY_RETIREMENT_TARGET_H_
#define SERVICES_NETWORK_PUBLIC_CPP_ALLOY_RETIREMENT_TARGET_H_

#include <optional>
#include <string>

#include "net/base/alloy_network_record_target.h"
#include "services/network/public/mojom/network_context.mojom.h"

namespace network {

inline mojom::AlloyRetirementTargetPtr ToAlloyRetirementTarget(
    const net::AlloyNetworkRecordTarget& target) {
  return target.Match(
      [](const std::string& domain) { return mojom::AlloyRetirementTarget::NewSite(domain); },
      [] { return mojom::AlloyRetirementTarget::NewEverySite(mojom::AlloyEverySite::New()); });
}

// Nothing for an address that is no site. It never becomes the other kind.
inline std::optional<net::AlloyNetworkRecordTarget> FromAlloyRetirementTarget(
    const mojom::AlloyRetirementTarget& target) {
  switch (target.which()) {
    case mojom::AlloyRetirementTarget::Tag::kSite:
      return net::AlloyNetworkRecordTarget::FromCanonicalDomain(target.get_site());
    case mojom::AlloyRetirementTarget::Tag::kEverySite:
      return net::AlloyNetworkRecordTarget::EverySite();
  }
}

}  // namespace network
#endif
